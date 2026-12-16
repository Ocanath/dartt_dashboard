#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include "cobs.h"
#include "PPP.h"
#include "dartt.h"
#include "dartt_sync.h"
#include "serial.h"
#include "tinycsocket.h"

#define DARTT_LINK_BUF_SIZE 512

#define NUM_BYTES_COBS_OVERHEAD	2	//we have to tell dartt our serial buffers are smaller than they are, so the COBS layer has room to operate. This allows for functional multiple message handling with write_multi and read_multi for large configs



// Byte-stuffing layer used on the wire. Both ends of the link must agree.
enum class FramingMode : int
{
	COBS = 0,	// 0x00 delimited
	HDLC = 1	// PPP/HDLC, 0x7E delimited
};

class DarttLink
{
public:


	DarttLink(dartt_mem_t & ctl, dartt_mem_t & periph, serial_message_type_t msgtype=TYPE_SERIAL_MESSAGE);
	~DarttLink();

	void init_serial(int baudrate);

	// Bring up/tear down the network transports. Each parses the UI-supplied
	// target address and port and (re)builds the underlying socket. Safe to call
	// while the read/write threads are running — send_raw/read_bytes gate on the
	// per-transport connected flag.
	bool init_tcp(const std::string & target_ip, uint16_t port);
	bool init_udp(const std::string & target_ip, uint16_t port);
	void disconnect_tcp();
	void disconnect_udp();

	// Publishes the connected() status of the currently selected transport.
	// Replaces the read loop's direct serial.connected() probe so the bus-idle
	// logic is transport agnostic.
	bool connected();

	// Select the byte-stuffing layer. Safe to call while running; rebuilds the cached
	// read requests so they are re-encoded in the new mode.
	void set_framing_mode(FramingMode mode);
	FramingMode get_framing_mode() const { return framing_mode_.load(); }

    void start();   // spawn read + write threads
    void stop();    // signal both + join


	//function to dispatch write frames into the write queue based on a slice. Emulates write_multi dispatcher
	int enqueue_writes(dartt_mem_t & ctl_slice);
	void enqueue_write_frame(std::vector<uint8_t> & frame);

    // Subscribe a memory region for automatic read polling by the write thread.
    // Coalescing is the caller's responsibility — DarttLink has no field knowledge.
    void subscribe_region(dartt_mem_t region);
	void build_read_requests();
    void clear_subscriptions();

    // Half-duplex (default): bus_mutex_ arbitrates read vs write threads.
    // Full-duplex: both threads skip bus_mutex_ entirely.
    bool is_full_duplex = false;

    // When true, no read requests are dispatched — device pushes data unprompted.
    // Subscribed fields remain available for display and plotting.
    bool streaming_mode = false;


    // Binary frame logger — off by default. Appends raw COBS-delimited
    // read-reply frames verbatim from the wire, no timestamp prefix.
    bool bin_logging_enabled = false;
    void open_bin_log(const std::string& path);
    void close_bin_log();

    // Called from the read thread once per decoded read-reply, after periph_base_
    // has been updated. Fired under periph_buf_mutex — do not re-acquire it.
    // Sentinel: nullptr (default) — no callback.
    typedef void (*read_reply_cb_t)(const dartt_mem_t* periph, void* user_ctx);
    void set_read_reply_callback(read_reply_cb_t cb, void* ctx);

    // Callers must hold this when reading periph_buf or DarttField values
    // written by the read thread.
    std::mutex periph_buf_mutex;

	//dartt sync things
	unsigned char address;	 // Target peripheral address
	dartt_mem_t ctl_base;			// Bounding region of controller control structure
	dartt_mem_t periph_base;		 // Bounding region of shadow copy structure
	uint16_t base_offset;			//offset into the true peripheral blob. Applied when the dartt_sync_t is indexing into a larger blob, with unknown surrounding structure. Should be set to 0 in most situations
	serial_message_type_t msg_type;


	enum class transport_iface_t : int {
		SERIAL = 1,
		UDP = 2,
		TCP = 3
	};	
	transport_iface_t transport_iface;

	// Network target, edited in the UI and persisted in the config JSON.
	// Shared by both TCP and UDP (one interface is active at a time).
	std::string net_target_ip = "127.0.0.1";
	uint16_t    net_port       = 5000;

	//hardware interfaces
    Serial       serial;

	payload_layer_msg_t pld;

private:


    void read_loop();
    void write_loop();
    int process_frame();
    void dispatch_read_requests(std::unique_lock<std::mutex>& bus_lock);
    void send_raw(const uint8_t* data, size_t len);
    int  read_bytes(uint8_t* buf, int max);

	// Network transport state. Sockets are TCS_NULLSOCKET when torn down.
	TcsSocket          tcp_sock_ = TCS_NULLSOCKET;
	TcsSocket          udp_sock_ = TCS_NULLSOCKET;
	struct TcsAddress  udp_target_{};	// resolved destination for tcs_send_to
	std::atomic<bool>  tcp_connected_{false};
	std::atomic<bool>  udp_connected_{false};

	// Byte-stuff the first `len` bytes of `frame` (which must have COBS headroom) per the active mode, and resize frame to the wire length
	int encode_frame(std::vector<uint8_t> & frame, size_t len);

	int create_read_request_frame(dartt_mem_t & ctl, std::vector<uint8_t> & frame);
	int create_write_frame(dartt_mem_t & ctl, std::vector<uint8_t> & frame);

	int enqueue_read_requests(dartt_mem_t & ctl_region);

	size_t target_serbuf_rx_size = 64;	//TODO: make a setter/getter for this? or set on init
	size_t target_serbuf_tx_size = 64;	//TODO: make a setter/getter for this? or set on init

	std::thread        read_thread_;
    std::thread        write_thread_;
    std::atomic<bool>  running_{false};

    // Half-duplex bus arbitration. Read thread holds this for the duration of
    // each incoming frame; write thread acquires before send_raw().
    // Intentional starvation in half-duplex streaming mode — correct behaviour.
    // Ignored entirely when is_full_duplex == true.
    std::mutex         bus_mutex_;

    // TX queue — write thread blocks here when idle (zero CPU).
    std::queue<std::vector<uint8_t>> tx_queue_;
    std::mutex                       tx_queue_mutex_;
    std::condition_variable          tx_cv_;
    std::atomic<int>                 write_pending_{0};

	std::vector<std::vector<uint8_t>> read_request_list_;
    std::mutex                        read_request_mutex_;
    size_t                            read_request_index_    = 0;
    // Serial half-duplex reply timeout. The 10ms value is deliberately aggressive
    // for serial; TCP/UDP relax it to net_read_reply_timeout_ms_ (see read_loop).
    int                               read_request_timeout_ms = 10;
    int                               net_read_reply_timeout_ms_ = 1000;
    bool                              awaiting_reply_        = false;
    std::chrono::steady_clock::time_point last_request_time_;

    std::vector<dartt_mem_t> subscribed_regions_;

    // COBS accumulation (read thread only — no sharing, no lock needed)
    uint8_t    enc_mem_[DARTT_LINK_BUF_SIZE];
    uint8_t    dec_mem_[DARTT_LINK_BUF_SIZE];
    cobs_buf_t cobs_enc_{};
    cobs_buf_t cobs_dec_{};

    // HDLC accumulation (read thread only). Decoded payload lands directly in dec_mem_.
    uint8_t      ppp_enc_mem_[DARTT_LINK_BUF_SIZE];
    ppp_buffer_t ppp_enc_{};
    ppp_buffer_t ppp_dec_{};

    std::atomic<FramingMode> framing_mode_{FramingMode::COBS};

    read_reply_cb_t on_read_reply_cb_  = nullptr;
    void*           on_read_reply_ctx_ = nullptr;

    std::FILE*    bin_log_file_ = nullptr;
};
