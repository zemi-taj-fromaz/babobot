#pragma once

// One secure WebSocket connection: non-blocking TCP + sans-io TLS + sans-io
// WebSocket. The event loop (main.cpp) tells it when the socket is readable
// or writable; it logs every meaningful event to the EventLog.
//
// State flow:
//   Connecting -> TlsHandshake -> WsHandshake -> Open -> Closed
// Any error goes straight to Closed (logged with a reason).

#include "event_log.h"
#include "tls.h"
#include "ws.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace babo {

class Connection {
public:
    enum class State { Connecting, TlsHandshake, WsHandshake, Open, Closed };

    struct Config {
        std::string venue;  // logged on tcp_connecting so the decoder knows which parser to use
        std::string host;
        uint16_t port = 443;
        std::string path = "/";
    };

    Connection(uint16_t id, Config cfg, SSL_CTX* ctx, EventLog& log);
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    // Called once the WebSocket is open (e.g. to send subscriptions).
    std::function<void(Connection&)> on_open;

    void start();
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
    int64_t last_in_ns() const { return last_in_ns_; }
    int64_t last_out_ns() const { return last_out_ns_; }

private:
    int64_t log(EventType type, std::string_view payload = {}, WsOp op = WsOp::Continuation);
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
    EventLog& log_;

    int fd_ = -1;
    State state_ = State::Connecting;
    std::string plain_;  // decrypted bytes not yet parsed
    std::string out_;    // ciphertext waiting for the socket
    size_t out_off_ = 0;
    int64_t last_in_ns_ = 0;
    int64_t last_out_ns_ = 0;
};

}  // namespace babo
