#pragma once

// One secure WebSocket connection: non-blocking TCP + sans-io TLS + sans-io
// WebSocket. It never waits and never resolves DNS itself; the owner (Feed)
// hands it addresses and tells it when its socket is readable or writable.
// It appends every meaningful event to the event queue.
//
// State flow:
//   (begin) Resolving -> (connect) Connecting -> TlsHandshake -> WsHandshake -> Open -> Closed
// A failed TCP connect moves on to the next address (tcp_attempt_failed);
// when none are left, or on any other error, it goes to Closed with a reason.

#include "event_queue.h"
#include "resolver.h"
#include "tls.h"
#include "ws.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace babo {

class Connection {
public:
    enum class State { Resolving, Connecting, TlsHandshake, WsHandshake, Open, Closed };

    struct Config {
        std::string venue;  // logged on tcp_connecting so the decoder knows which parser to use
        std::string host;
        uint16_t port = 443;
        std::string path = "/";
    };

    Connection(uint16_t id, Config cfg, SSL_CTX* ctx, EventAppender& log);
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    // Hooks for the owner.
    std::function<void(Connection&)> on_open;    // WebSocket open (e.g. send subscriptions)
    std::function<void(int fd)> on_socket_opened;   // register with the reactor
    std::function<void(int fd)> on_socket_closing;  // unregister, BEFORE the fd is closed

    void begin();                                                // logs tcp_connecting
    void connect(std::vector<Address> addrs, std::string_view source);  // after DNS
    void resolve_failed(std::string_view reason);
    void connect_timed_out();  // the current TCP attempt took too long: try the next address

    void on_readable();
    void on_writable();

    // Logs a ws_out record, then encrypts and sends the frame.
    void send(WsOp op, std::string_view payload);
    void send_text(std::string_view payload) { send(WsOp::Text, payload); }

    void close(std::string_view reason);

    uint16_t id() const { return id_; }
    int fd() const { return fd_; }
    State state() const { return state_; }
    bool wants_write() const { return state_ == State::Connecting || out_off_ < out_.size(); }

    // Monotonic times (mono_ns) for timeouts: never jump with the wall clock.
    int64_t state_since_mono() const { return state_since_mono_; }
    int64_t last_in_mono() const { return last_in_mono_; }
    int64_t last_out_mono() const { return last_out_mono_; }

private:
    int64_t log(EventType type, std::string_view payload = {}, WsOp op = WsOp::Continuation);
    int64_t log_in(EventType type, std::string_view payload = {}, WsOp op = WsOp::Continuation);
    void set_state(State s);
    void try_next_address(std::string last_error);
    void abandon_attempt(const std::string& reason);
    void release_socket();
    void on_tcp_connected();
    void drive_tls_handshake();
    void process_tls();
    void process_plaintext();
    bool handle(WsOp op, std::string_view payload);
    void queue_ciphertext();
    void flush();

    uint16_t id_;
    Config cfg_;  // must stay declared before tls_ (tls_ uses cfg_.host)
    TlsClient tls_;
    WsClient ws_;
    EventAppender& log_;

    std::vector<Address> addrs_;
    size_t next_addr_ = 0;
    std::string current_addr_;

    int fd_ = -1;
    State state_ = State::Resolving;
    std::string plain_;  // decrypted bytes not yet parsed
    std::string out_;    // ciphertext waiting for the socket
    std::string frame_;  // outgoing WebSocket frame being built (reused)
    size_t out_off_ = 0;
    int64_t state_since_mono_ = 0;
    int64_t last_in_mono_ = 0;
    int64_t last_out_mono_ = 0;
    int64_t rx_kt_ = 0;  // kernel receive time of the read being processed (0 = none)
};

}  // namespace babo
