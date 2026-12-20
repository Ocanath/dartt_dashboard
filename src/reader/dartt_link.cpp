#include "dartt_link.h"

#include <cstring>

// Platform socket headers for the one thing tinycsocket v0.3 does not expose:
// flipping a socket into non-blocking mode so read_bytes drains without ever
// stalling the read thread (mirrors the serial port's zero-timeout reads).
#ifdef _WIN32
#include <winsock2.h>
#else
#include <fcntl.h>
#endif

static void set_socket_nonblocking(TcsSocket sock)
{
#ifdef _WIN32
	u_long mode = 1;
	ioctlsocket(sock, FIONBIO, &mode);
#else
	int flags = fcntl(sock, F_GETFL, 0);
	if (flags >= 0)
	{
		fcntl(sock, F_SETFL, flags | O_NONBLOCK);
	}
#endif
}


DarttLink::DarttLink(dartt_mem_t & ctl, dartt_mem_t & periph, serial_message_type_t msgtype)
{
	ctl_base = ctl;	//shallow copies, alias these
	periph_base = periph;
	cobs_enc_ = { enc_mem_, sizeof(enc_mem_), 0, COBS_ENCODED };
    cobs_dec_ = { dec_mem_, sizeof(dec_mem_), 0, COBS_DECODED };
	ppp_enc_ = { ppp_enc_mem_, sizeof(ppp_enc_mem_), 0 };
	ppp_dec_ = { dec_mem_, sizeof(dec_mem_), 0 };
	msg_type = msgtype;
	address = 0;
	base_offset = 0;
	pld = {};
	transport_iface = transport_iface_t::SERIAL;
	tcs_lib_init();	// ref-counted WSAStartup on Windows, no-op elsewhere
}

DarttLink::~DarttLink()
{
	disconnect_tcp();
	disconnect_udp();
	tcs_lib_free();
}

void DarttLink::init_serial(int baudrate)
{
	serial.autoconnect(baudrate);
}

// ---------------------------------------------------------------------------
// Network transports
// One interface is active at a time (selected via transport_iface). The sockets
// are made non-blocking so read_bytes behaves exactly like the serial port:
// drain whatever has arrived, return 0 immediately when the kernel buffer is dry.
// ---------------------------------------------------------------------------

bool DarttLink::init_tcp(const std::string & target_ip, uint16_t port)
{
	disconnect_tcp();

	if (tcs_create(&tcp_sock_, TCS_TYPE_TCP_IP4) != TCS_SUCCESS)
	{
		tcp_sock_ = TCS_NULLSOCKET;
		return false;
	}

	if (tcs_connect(tcp_sock_, target_ip.c_str(), port) != TCS_SUCCESS)
	{
		printf("TCP connect to %s:%u failed\n", target_ip.c_str(), port);
		tcs_destroy(&tcp_sock_);
		tcp_sock_ = TCS_NULLSOCKET;
		return false;
	}

	// Disable Nagle. In tinycsocket v0.3 TCP_NODELAY is only exposed as the IP-level
	// option TCS_SO_IP_NODELAY; to actually reach the TCP level we pass the protocol
	// constant TCS_IPPROTO_TCP (== IPPROTO_TCP == SOL_TCP) as the option *level*.
	int one = 1;
	TcsReturnCode nd = tcs_set_option(tcp_sock_, TCS_IPPROTO_TCP, TCS_SO_IP_NODELAY, &one, sizeof(one));
	if (nd != TCS_SUCCESS)
	{
		printf("Warning: failed to set TCP_NODELAY (rc=%d), Nagle may be active\n", (int)nd);
	}

	set_socket_nonblocking(tcp_sock_);
	tcp_connected_ = true;
	printf("TCP connected to %s:%u\n", target_ip.c_str(), port);
	return true;
}

bool DarttLink::init_udp(const std::string & target_ip, uint16_t port)
{
	disconnect_udp();

	if (tcs_create(&udp_sock_, TCS_TYPE_UDP_IP4) != TCS_SUCCESS)
	{
		udp_sock_ = TCS_NULLSOCKET;
		return false;
	}

	// Bind 0.0.0.0:port so replies from the target land here.
	if (tcs_bind(udp_sock_, port) != TCS_SUCCESS)
	{
		printf("UDP bind to port %u failed\n", port);
		tcs_destroy(&udp_sock_);
		udp_sock_ = TCS_NULLSOCKET;
		return false;
	}

	// Resolve the send-to destination: target_ip:port.
	std::string ipport = target_ip + ":" + std::to_string(port);
	if (tcs_util_string_to_address(ipport.c_str(), &udp_target_) != TCS_SUCCESS)
	{
		printf("UDP target parse failed for %s\n", ipport.c_str());
		tcs_destroy(&udp_sock_);
		udp_sock_ = TCS_NULLSOCKET;
		return false;
	}

	set_socket_nonblocking(udp_sock_);
	udp_connected_ = true;
	printf("UDP bound to 0.0.0.0:%u, target %s:%u\n", port, target_ip.c_str(), port);
	return true;
}

void DarttLink::disconnect_tcp()
{
	tcp_connected_ = false;
	if (tcp_sock_ != TCS_NULLSOCKET)
	{
		tcs_destroy(&tcp_sock_);
		tcp_sock_ = TCS_NULLSOCKET;
	}
}

void DarttLink::disconnect_udp()
{
	udp_connected_ = false;
	if (udp_sock_ != TCS_NULLSOCKET)
	{
		tcs_destroy(&udp_sock_);
		udp_sock_ = TCS_NULLSOCKET;
	}
}

bool DarttLink::connected()
{
	switch (transport_iface)
	{
		case transport_iface_t::SERIAL:
		{
			return serial.connected();
		}
		case transport_iface_t::TCP:
		{
			return tcp_connected_.load();
		}
		case transport_iface_t::UDP:
		{
			return udp_connected_.load();
		}
		default:
		{
			return false;
		}
	}
}

void DarttLink::set_framing_mode(FramingMode mode)
{
	framing_mode_ = mode;	// read thread notices the change and resets its decoder state
	build_read_requests();
}

void DarttLink::start()
{
    running_      = true;
    read_thread_  = std::thread(&DarttLink::read_loop,  this);
    write_thread_ = std::thread(&DarttLink::write_loop, this);
}

void DarttLink::stop()
{
    running_ = false;
    tx_cv_.notify_all();   // wake write thread so it can exit
    if (read_thread_.joinable())  read_thread_.join();
    if (write_thread_.joinable()) write_thread_.join();
    close_bin_log();
}

void DarttLink::enqueue_write_frame(std::vector<uint8_t> & frame)
{
	write_pending_.fetch_add(1, std::memory_order_relaxed);
	std::lock_guard<std::mutex> lock(tx_queue_mutex_);
	tx_queue_.push(std::move(frame));
}

/*
This is dartt_write_multi except that it enqueues stuffed frames
*/
int DarttLink::enqueue_writes(dartt_mem_t & ctl_slice)
{
	size_t nbytes_writemsg_overhead = 0;
    if(msg_type == TYPE_SERIAL_MESSAGE)
    {
		nbytes_writemsg_overhead = (NUM_BYTES_ADDRESS + NUM_BYTES_INDEX + NUM_BYTES_CHECKSUM);	//serial message writes have the maximum overhead, 5 bytes
    }
    else if(msg_type == TYPE_ADDR_MESSAGE)
    {
		nbytes_writemsg_overhead = (NUM_BYTES_INDEX + NUM_BYTES_CHECKSUM);	//if inherently addressed, 4 bytes
    }
    else if(msg_type == TYPE_ADDR_CRC_MESSAGE)
    {
		nbytes_writemsg_overhead = NUM_BYTES_INDEX;	//if inherently addressed and error checked, only two bytes
    }
    else
    {
		return DARTT_ERROR_INVALID_ARGUMENT;
    }

	//add cobs overhead. This is an insertion not present in write_multi
	nbytes_writemsg_overhead += NUM_BYTES_COBS_OVERHEAD;

	if(target_serbuf_rx_size < nbytes_writemsg_overhead + sizeof(int32_t)) 	//for completeness, due to DARTT indexing every 4 bytes, you must at minimum be able to write out one full 4 byte word for complete write access
	{
		return DARTT_ERROR_MEMORY_OVERRUN;
	}


	size_t wsize = target_serbuf_rx_size - nbytes_writemsg_overhead;
	wsize -= wsize % sizeof(int32_t);	//must make sure every chunkified write is 32bit aligned due to dartt indexing

	int num_undersized_writes = (int)(ctl_slice.size / wsize);
	int i = 0;
	for(i = 0; i < num_undersized_writes; i++)
	{
		dartt_mem_t ctl_chunk =
        {
            .buf = ctl_slice.buf + wsize * i,
            .size = wsize,
        };
		// int rc = dartt_ctl_write(&ctl_chunk, psync);
		std::vector<uint8_t> frame;
		int rc = create_write_frame(ctl_chunk, frame);
		if(rc != DARTT_PROTOCOL_SUCCESS)
		{
			return rc;
		}
		enqueue_write_frame(frame);
	}


	size_t last_write_pld_size = ctl_slice.size % wsize;
	if(last_write_pld_size != 0)			//last write
	{
		dartt_mem_t ctl_last_chunk =
		{
			.buf = ctl_slice.buf + wsize * i,
			.size = last_write_pld_size,
		};
		std::vector<uint8_t> frame;
		int rc = create_write_frame(ctl_last_chunk, frame);
		if(rc != DARTT_PROTOCOL_SUCCESS)
		{
			return rc;
		}
		enqueue_write_frame(frame);
	}


    tx_cv_.notify_one();
	return DARTT_PROTOCOL_SUCCESS;
}

void DarttLink::subscribe_region(dartt_mem_t region)
{
    subscribed_regions_.push_back(region);
}

void DarttLink::clear_subscriptions()
{
    subscribed_regions_.clear();
}

void DarttLink::set_read_reply_callback(read_reply_cb_t cb, void* ctx)
{
    on_read_reply_cb_  = cb;
    on_read_reply_ctx_ = ctx;
}

void DarttLink::open_bin_log(const std::string& path)
{
    close_bin_log();
    bin_log_file_ = std::fopen(path.c_str(), "ab");
}

void DarttLink::close_bin_log()
{
    if (bin_log_file_) {
        std::fclose(bin_log_file_);
        bin_log_file_ = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Read thread
// ---------------------------------------------------------------------------

void DarttLink::read_loop()
{
    std::unique_lock<std::mutex> bus_lock(bus_mutex_, std::defer_lock);
    // Sized to hold a full datagram — UDP/TCP deliver complete frames, unlike the
    // byte-trickle of serial where 64 bytes sufficed.
    uint8_t chunk[DARTT_LINK_BUF_SIZE];
    FramingMode active_mode = framing_mode_.load();
    int last_read_err = 0;

    while (running_)
    {
        FramingMode mode = framing_mode_.load();
        if (mode != active_mode)
        {
            // Mode switched mid-stream: drop any partially accumulated frame
            active_mode = mode;
            cobs_enc_.length = 0;
            ppp_enc_.length  = 0;
        }

        int n = read_bytes(chunk, sizeof(chunk));
        if (n < 0 && n != last_read_err)
        {
            printf("Serial read error rc=%d\n", n);	// DEBUG: only printed when the code changes, to avoid flooding
        }
        last_read_err = (n < 0) ? n : 0;
        if (n <= 0)
        {

			std::chrono::steady_clock::time_point cur_time = std::chrono::steady_clock::now();
			// Serial keeps the aggressive 10ms timeout; network transports relax it.
			int reply_timeout_ms = (transport_iface == transport_iface_t::SERIAL)
			                       ? read_request_timeout_ms
			                       : net_read_reply_timeout_ms_;
            bool timed_out = awaiting_reply_ &&
                (cur_time - last_request_time_) >
                std::chrono::milliseconds(reply_timeout_ms);
			if(timed_out && connected())
			{
				std::chrono::milliseconds ms = std::chrono::duration_cast<std::chrono::milliseconds>(cur_time.time_since_epoch());
				printf("Timeout %lld\n", (long long)ms.count() );
			}
			if (!awaiting_reply_ || timed_out)
			{
				// Kernel buffer drained — bus is idle, release so TX can send
				if (bus_lock.owns_lock())
				{
					bus_lock.unlock();
				}
				dispatch_read_requests(bus_lock);
			}
        }

        for (int i = 0; i < n; i++)
        {
            uint8_t b = chunk[i];

            if (!bus_lock.owns_lock())
				bus_lock.lock();

            int ret = COBS_STREAMING_IN_PROGRESS;
            if (mode == FramingMode::HDLC)
            {
                size_t len_before = ppp_enc_.length;
                size_t n_payload = parse_PPP_stream(b, &ppp_dec_, &ppp_enc_);
                if (n_payload == 0 && len_before >= ppp_enc_.size)
                {
                    printf("HDLC error: stuffed buffer overrun, byte dropped\n");
                }
                else if (n_payload == 0 && b == FRAME_CHAR && len_before > 0)
                {
                    // delimiter seen with data buffered, but unstuffing yielded nothing (dangling escape or overrun)
                    printf("HDLC error: bad frame, %zu bytes discarded\n", len_before + 1);
                }
                if (n_payload > 0)
                {
                    cobs_dec_.length = n_payload;	// decoded payload shares dec_mem_
                    ret = COBS_SUCCESS;
                }
                else if (ppp_enc_.length >= ppp_enc_.size)
                {
                    ret = COBS_ERROR_SERIAL_OVERRUN;
                }
            }
            else
            {
                ret = cobs_stream(b, &cobs_enc_, &cobs_dec_);
            }

            if (ret == COBS_SUCCESS)
            {
    			int frame_rc = process_frame();
				if (frame_rc != DARTT_PROTOCOL_SUCCESS)
				{
					printf("Frame error rc=%d\n", frame_rc);	// DEBUG: -3 is checksum mismatch
				}
                cobs_enc_.length = 0;
				if (awaiting_reply_ == false)
				{
					if (bus_lock.owns_lock())
					{
						bus_lock.unlock();
					}
					dispatch_read_requests(bus_lock);
				}
            }
            else if (ret == COBS_ERROR_SERIAL_OVERRUN)
            {
                printf("Framing error: serial overrun (no delimiter within buffer size)\n");
                cobs_enc_.length = 0;
                ppp_enc_.length  = 0;
            }
            else if (ret != COBS_STREAMING_IN_PROGRESS)
            {
                printf("COBS decode error rc=%d\n", ret);
            }
            // Hold the lock for the rest of the chunk regardless — more frames may follow
        }
    }
}

/** @brief Returns a cobs encoded frame
 *
 */
int DarttLink::create_write_frame(dartt_mem_t & ctl, std::vector<uint8_t> & frame)
{
	assert(ctl.buf != NULL && ctl_base.buf != NULL);


    // Runtime checks for buffer bounds - these could be caused by developer error in ctl configuration
    if (ctl.buf < ctl_base.buf || ctl.buf >= (ctl_base.buf + ctl_base.size)) {
        return DARTT_ERROR_INVALID_ARGUMENT;
    }
    if (ctl.buf + ctl.size > ctl_base.buf + ctl_base.size)
	{
        return DARTT_ERROR_MEMORY_OVERRUN;
    }

    int field_index = index_of_field( (void*)(&ctl.buf[0]), (void*)(&ctl_base.buf[0]), ctl_base.size );
    if(field_index < 0)
    {
        return field_index; //negative values are error codes, return if you get negative value
    }

	size_t framesize = 0;
	framesize+=NUM_BYTES_ADDRESS;
	framesize+=NUM_BYTES_INDEX;
	framesize+=ctl.size;
	framesize+=NUM_BYTES_CHECKSUM;
	framesize+=NUM_BYTES_COBS_OVERHEAD;
	frame.resize(framesize);

    unsigned char misc_address = dartt_get_complementary_address(address);
    //write then read the word in question
    misc_write_message_t write_msg =
    {
            .address = misc_address,
            .index = (uint16_t)(field_index + base_offset),
            .payload = {
                    .buf = ctl.buf,
                    .size = ctl.size,
                    .len = ctl.size
            }
    };

	dartt_buffer_t tx_buf = {
		.buf = frame.data(),
		.size = frame.size(),
		.len = 0
	};
    int rc = dartt_create_write_frame(&write_msg, msg_type, &tx_buf);
    if(rc != DARTT_PROTOCOL_SUCCESS)
    {
        return rc;	//return empty vector if fail
    }
	return encode_frame(frame, tx_buf.len);
}

int DarttLink::encode_frame(std::vector<uint8_t> & frame, size_t len)
{
	if(framing_mode_.load() == FramingMode::HDLC)
	{
		std::vector<uint8_t> stuffed(len * 2 + 1);	// HDLC worst case
		ppp_buffer_t in = { frame.data(), frame.size(), len };
		ppp_buffer_t out = { stuffed.data(), stuffed.size(), 0 };
		size_t n = PPP_stuff(&in, &out);
		if(n == 0)
		{
			return DARTT_ERROR_MEMORY_OVERRUN;
		}
		stuffed.resize(n);
		frame = std::move(stuffed);
		return DARTT_PROTOCOL_SUCCESS;
	}

	cobs_buf_t cobs_tx = {
		.buf = frame.data(),
		.size = frame.size(),
		.length = len,
		.encoded_state = COBS_DECODED
	};
	int rc = cobs_encode_single_buffer(&cobs_tx);
	if(rc != COBS_SUCCESS)
	{
		return rc;
	}
	frame.resize(cobs_tx.length);
	return DARTT_PROTOCOL_SUCCESS;
}

int DarttLink::create_read_request_frame(dartt_mem_t & ctl, std::vector<uint8_t> & frame)
{
	assert(ctl_base.size == periph_base.size);
    assert(ctl.buf != NULL && ctl_base.buf != NULL);
	assert(periph_base.buf != NULL);

    if(ctl.size == 0)
    {
        return DARTT_ERROR_INVALID_ARGUMENT;
    }
    if (ctl.buf < ctl_base.buf || ctl.buf >= (ctl_base.buf + ctl_base.size))
    {
        return DARTT_ERROR_MEMORY_OVERRUN;
    }
    if (ctl.buf + ctl.size > ctl_base.buf + ctl_base.size)
    {
        return DARTT_ERROR_MEMORY_OVERRUN;
    }
    size_t nb_overhead_read_reply = NUM_BYTES_READ_REPLY_OVERHEAD_PLD;
    if(msg_type == TYPE_SERIAL_MESSAGE)
    {
		nb_overhead_read_reply += NUM_BYTES_ADDRESS + NUM_BYTES_CHECKSUM;
    }
    else if(msg_type == TYPE_ADDR_MESSAGE)
    {
		nb_overhead_read_reply += NUM_BYTES_CHECKSUM;
    }
	if(ctl.size + nb_overhead_read_reply > target_serbuf_tx_size)
	{
		return DARTT_ERROR_MEMORY_OVERRUN;
	}

    unsigned char misc_address = dartt_get_complementary_address(address);

    int field_index = index_of_field( (void*)(&ctl.buf[0]), (void*)(&ctl_base.buf[0]), ctl_base.size );
    if(field_index < 0)
    {
        return field_index;
    }
    misc_read_message_t read_msg =
    {
            .address = misc_address,
            .index = (uint16_t)(field_index + base_offset),
            .num_bytes = (uint16_t)ctl.size
    };

	size_t framesize = NUM_BYTES_ADDRESS + NUM_BYTES_INDEX + NUM_BYTES_NUMWORDS_READREQUEST + NUM_BYTES_CHECKSUM + NUM_BYTES_COBS_OVERHEAD;
	frame.resize(framesize);

	dartt_buffer_t tx_buf = {
		.buf = frame.data(),
		.size = frame.size(),
		.len = 0
	};
    int rc = dartt_create_read_frame(&read_msg, msg_type, &tx_buf);
    if(rc != DARTT_PROTOCOL_SUCCESS)
    {
        return rc;
    }
	return encode_frame(frame, tx_buf.len);
}


int DarttLink::enqueue_read_requests(dartt_mem_t & ctl)
{
	assert(ctl_base.buf != NULL && periph_base.buf != NULL);
	assert(ctl_base.buf != periph_base.buf);	//basic sanity check - the master and shadow copy can't point to the same memory

	if(ctl_base.size != periph_base.size)
	{
		return DARTT_ERROR_MEMORY_OVERRUN;
	}
    if(!(ctl.buf >= ctl_base.buf && ctl.buf < ctl_base.buf + ctl_base.size))
    {
        return DARTT_ERROR_MEMORY_OVERRUN;
    }
    size_t nbytes_read_overhead = NUM_BYTES_READ_REPLY_OVERHEAD_PLD;  //
    if(msg_type == TYPE_SERIAL_MESSAGE)
    {
		nbytes_read_overhead += (NUM_BYTES_ADDRESS + NUM_BYTES_CHECKSUM);
    }
    else if(msg_type == TYPE_ADDR_MESSAGE)
    {
        nbytes_read_overhead += NUM_BYTES_CHECKSUM;
    }
    else if(msg_type != TYPE_ADDR_CRC_MESSAGE)
    {
        return DARTT_ERROR_INVALID_ARGUMENT;
    }

	if(target_serbuf_tx_size < nbytes_read_overhead + sizeof(int32_t))
	{
		return DARTT_ERROR_MEMORY_OVERRUN;
	}
	size_t rsize = target_serbuf_tx_size - nbytes_read_overhead;
    rsize -= rsize % sizeof(uint32_t); //after making sure the dartt framing bytes are removed, you must ensure that the read size is 32 bit aligned for index_of_field

    int num_full_reads_required = (int)(ctl.size/rsize); 
    int i = 0;
    for(i = 0; i < num_full_reads_required; i++)
    {
        dartt_mem_t ctl_chunk = 
        {
            .buf = ctl.buf + rsize * i,
            .size = rsize,
        };
        // int rc = dartt_ctl_read(&ctl_chunk, psync);
		std::vector<uint8_t> frame;
		int rc = create_read_request_frame(ctl_chunk, frame);
        if(rc != DARTT_PROTOCOL_SUCCESS)
        {
            return rc;
        }
		read_request_list_.push_back(std::move(frame));
    }
	size_t last_read_size = ctl.size % rsize;
	if(last_read_size != 0)
	{
		dartt_mem_t ctl_last_chunk = 
		{
			.buf = ctl.buf + rsize * i,
			.size = last_read_size,
		};
		std::vector<uint8_t> frame;
		int rc = create_read_request_frame(ctl_last_chunk, frame);
        if(rc != DARTT_PROTOCOL_SUCCESS)
        {
            return rc;
        }
		read_request_list_.push_back(std::move(frame));
	}
	return DARTT_PROTOCOL_SUCCESS;
}



void DarttLink::build_read_requests()
{
	std::lock_guard<std::mutex> lock(read_request_mutex_);
	read_request_list_.clear();
	read_request_index_ = 0;	//must clear this to avoid an out of bounds access if the list size shrinks
	for(dartt_mem_t region : subscribed_regions_)
	{
		enqueue_read_requests(region);
	}
}

// ---------------------------------------------------------------------------
// Write thread
// ---------------------------------------------------------------------------

void DarttLink::write_loop()
{
    while (running_)
    {
        std::vector<uint8_t> frame;
        {
            std::unique_lock<std::mutex> q_lock(tx_queue_mutex_);
            tx_cv_.wait(q_lock, [this]{ return !tx_queue_.empty() || !running_; });
            if (!running_) break;
            frame = std::move(tx_queue_.front());
            tx_queue_.pop();
        }

        if (is_full_duplex)
        {
            send_raw(frame.data(), frame.size());
        }
        else
        {
            // In half-duplex, block until the read thread releases the bus.
            // In gapless streaming mode this will starve — intentional, since
            // the peripheral owns the bus and any TX would cause a collision.
            std::lock_guard<std::mutex> bus(bus_mutex_);
            send_raw(frame.data(), frame.size());
        }
        write_pending_.fetch_sub(1, std::memory_order_relaxed);
    }
}

// ---------------------------------------------------------------------------
// Frame processing (read thread)
// ---------------------------------------------------------------------------

int DarttLink::process_frame()
{
    dartt_buffer_t frame = {
        cobs_dec_.buf,
        cobs_dec_.size,
        cobs_dec_.length
    };

    pld = {};
    uint8_t pld_buf[DARTT_LINK_BUF_SIZE];
    dartt_buffer_t pld_msg_buf = { pld_buf, sizeof(pld_buf), 0 };
    pld.msg = pld_msg_buf;

	int rc = dartt_frame_to_payload(&frame, msg_type, PAYLOAD_COPY, &pld);
    if (rc != DARTT_PROTOCOL_SUCCESS)
	{
		return rc;
	}

    if (pld.msg.len < NUM_BYTES_READ_REPLY_OVERHEAD_PLD)
	{
        return DARTT_ERROR_MALFORMED_MESSAGE;
	}

    if (pld.rw_bit != 0)	//must be receiving a write message
	{
		return DARTT_ERROR_MALFORMED_MESSAGE;
	}

    if (bin_logging_enabled && bin_log_file_ && cobs_enc_.length > 0)
    {
		std::fwrite(cobs_enc_.buf, 1, cobs_enc_.length, bin_log_file_);
	}

    // Synthesise original_msg from reply length to satisfy dartt_parse_read_reply's
    // length check without needing the original outgoing request on hand.
    misc_read_message_t synthetic_req{};
    synthetic_req.address   = pld.address;
    synthetic_req.index     = pld.index_arg;
    synthetic_req.num_bytes = pld.msg.len;

    {
        std::lock_guard<std::mutex> lock(periph_buf_mutex);
        rc = dartt_parse_read_reply(&pld, &synthetic_req, &periph_base);
		if(rc != DARTT_PROTOCOL_SUCCESS)
		{
			return rc;
		}

    }

    awaiting_reply_ = false;

    if (on_read_reply_cb_ != NULL)
	{
		on_read_reply_cb_(&periph_base, on_read_reply_ctx_);
	}
	return DARTT_PROTOCOL_SUCCESS;
}

void DarttLink::dispatch_read_requests(std::unique_lock<std::mutex>& bus_lock)
{

    if (write_pending_.load(std::memory_order_relaxed) > 0)
        return;

    std::lock_guard<std::mutex> rr_lock(read_request_mutex_);
    if (read_request_list_.empty())
        return;

    const std::vector<uint8_t>& frame = read_request_list_[read_request_index_];
    read_request_index_ = (read_request_index_ + 1) % read_request_list_.size();

	bus_lock.lock();   // re-acquire — held until reply arrives, blocking write thread
	send_raw(frame.data(), frame.size());
	// intentionally do NOT unlock — bus stays reserved for the incoming reply

    awaiting_reply_    = true;
    last_request_time_ = std::chrono::steady_clock::now();
}

// ---------------------------------------------------------------------------
// Transport
// The transport layer is where we can (theoretically) switch between UDP/TCP and serial
// ---------------------------------------------------------------------------

void DarttLink::send_raw(const uint8_t* data, size_t len)
{
    switch (transport_iface)
    {
        case transport_iface_t::SERIAL:
        {
            serial.write(const_cast<uint8_t*>(data), (int)len);
            break;
        }
        case transport_iface_t::TCP:
        {
            if (tcp_connected_.load())
            {
                size_t sent = 0;
                tcs_send(tcp_sock_, data, len, TCS_NO_FLAGS, &sent);
            }
            break;
        }
        case transport_iface_t::UDP:
        {
            if (udp_connected_.load())
            {
                size_t sent = 0;
                tcs_send_to(udp_sock_, data, len, TCS_NO_FLAGS, &udp_target_, &sent);
            }
            break;
        }
        default:
        {
            break;
        }
    }
}

int DarttLink::read_bytes(uint8_t* buf, int max)
{
    switch (transport_iface)
    {
        case transport_iface_t::SERIAL:
        {
            return serial.read(buf, max);
        }
        case transport_iface_t::TCP:
        {
            if (!tcp_connected_.load())
            {
                return 0;
            }
            size_t received = 0;
            TcsReturnCode rc = tcs_receive(tcp_sock_, buf, (size_t)max, TCS_NO_FLAGS, &received);
            if (rc == TCS_SUCCESS)
            {
                return (int)received;
            }
            if (rc == TCS_ERROR_SOCKET_CLOSED || rc == TCS_ERROR_NOT_CONNECTED)
            {
                disconnect_tcp();
            }
            return 0;	// WOULD_BLOCK / TIMED_OUT: kernel buffer drained
        }
        case transport_iface_t::UDP:
        {
            if (!udp_connected_.load())
            {
                return 0;
            }
            size_t received = 0;
            struct TcsAddress src{};
            // Datagrams arrive whole, so one recv yields a full frame.
            TcsReturnCode rc = tcs_receive_from(udp_sock_, buf, (size_t)max, TCS_NO_FLAGS, &src, &received);
            if (rc == TCS_SUCCESS)
            {
                return (int)received;
            }
            return 0;	// WOULD_BLOCK / TIMED_OUT: no datagram waiting
        }
        default:
        {
            return 0;
        }
    }
}
