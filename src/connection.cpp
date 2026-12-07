#include "connection.h"

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <vector>

namespace babo {

namespace {

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;  // Linux
#else
constexpr int kSendFlags = 0;  // macOS: SO_NOSIGPIPE is set on the socket instead
#endif

constexpr size_t kReadChunk = 64 * 1024;
// Fairness: bounded work per wake-up, so one busy connection can't starve
// the rest of the loop. Leftover data is picked up on the next poll().
constexpr int kMaxReadsPerWake = 8;

std::string errno_str(const char* what, int err) { return std::string(what) + ": " + std::strerror(err); }

}  // namespace

Connection::Connection(uint64_t id, Config cfg, SSL_CTX* ctx, EventLog& log)
    : id_(id), cfg_(std::move(cfg)), tls_(ctx, cfg_.host), log_(log) {}

Connection::~Connection() {
    if (fd_ >= 0) ::close(fd_);
}

LogLine Connection::event(std::string_view type) const {
    LogLine l = babo::event(type);
    l.field("conn", int64_t(id_));
    return l;
}

void Connection::start() {
    log_.append(event("tcp_connecting").field("host", cfg_.host).field("port", cfg_.port).finish());

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    // Blocking DNS lookup: only on (re)connect, acceptable for now.
    // TODO(step 7): resolve outside the hot loop.
    const std::string port = std::to_string(cfg_.port);
    if (int rc = getaddrinfo(cfg_.host.c_str(), port.c_str(), &hints, &res); rc != 0) {
        close(std::string("dns: ") + gai_strerror(rc));
        return;
    }

    // TODO: on failure, fall back to the next address in `res`.
    addrinfo* ai = res;
    char addr[NI_MAXHOST] = "?";
    getnameinfo(ai->ai_addr, ai->ai_addrlen, addr, sizeof addr, nullptr, 0, NI_NUMERICHOST);

    fd_ = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd_ < 0) {
        int err = errno;
        freeaddrinfo(res);
        close(errno_str("socket", err));
        return;
    }
    fcntl(fd_, F_SETFL, fcntl(fd_, F_GETFL) | O_NONBLOCK);
    fcntl(fd_, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif

    log_.append(event("tcp_connect").field("addr", addr).finish());
    int rc = ::connect(fd_, ai->ai_addr, ai->ai_addrlen);
    int err = errno;
    freeaddrinfo(res);

    if (rc == 0) {
        on_tcp_connected();
    } else if (err == EINPROGRESS) {
        state_ = State::Connecting;  // completes when the socket becomes writable
    } else {
        close(errno_str("connect", err));
    }
}

void Connection::on_writable() {
    if (state_ == State::Closed) return;
    if (state_ == State::Connecting) {
        int err = 0;
        socklen_t len = sizeof err;
        getsockopt(fd_, SOL_SOCKET, SO_ERROR, &err, &len);
        if (err != 0) {
            close(errno_str("connect", err));
            return;
        }
        on_tcp_connected();
        return;
    }
    flush();
}

void Connection::on_tcp_connected() {
    log_.append(event("tcp_open").finish());
    state_ = State::TlsHandshake;
    drive_tls_handshake();
}

void Connection::drive_tls_handshake() {
    switch (tls_.handshake()) {
    case TlsClient::Hs::InProgress:
        queue_ciphertext();
        return;
    case TlsClient::Hs::Failed:
        close("tls handshake: " + tls_.error_string());
        return;
    case TlsClient::Hs::Done:
        break;
    }
    log_.append(event("tls_open").field("version", tls_.version()).field("cipher", tls_.cipher()).finish());

    state_ = State::WsHandshake;
    std::string req = ws_.make_handshake(cfg_.host, cfg_.path);
    log_.append(event("http_request").field("data", req).finish());  // log before sending
    if (!tls_.write(req)) {
        close("tls write: " + tls_.error_string());
        return;
    }
    last_out_ns_ = wall_ns();
    queue_ciphertext();
}

void Connection::on_readable() {
    if (state_ == State::Closed) return;
    if (state_ == State::Connecting) {  // error/hup while connecting
        on_writable();
        return;
    }

    char buf[kReadChunk];
    for (int i = 0; i < kMaxReadsPerWake; ++i) {
        ssize_t n = ::recv(fd_, buf, sizeof buf, 0);
        if (n > 0) {
            tls_.feed(buf, size_t(n));
            if (size_t(n) < sizeof buf) break;  // socket drained
            continue;
        }
        if (n == 0) {
            process_tls();  // log whatever arrived before the FIN
            close("peer closed connection");
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        close(errno_str("recv", errno));
        return;
    }
    process_tls();
}

void Connection::process_tls() {
    if (state_ == State::TlsHandshake) {
        drive_tls_handshake();
        if (state_ != State::WsHandshake) return;
    }
    if (state_ != State::WsHandshake && state_ != State::Open) return;

    bool ok = tls_.read(plain_);
    process_plaintext();  // log everything decrypted, even if the session ended
    if (!ok) {
        close("tls: " + tls_.error_string());
        return;
    }
    queue_ciphertext();
}

void Connection::process_plaintext() {
    if (state_ == State::WsHandshake) {
        std::string head, err;
        switch (ws_.parse_handshake(plain_, head, err)) {
        case WsClient::Hs::Incomplete:
            return;
        case WsClient::Hs::Failed:
            if (!head.empty()) log_.append(event("http_response").field("data", head).finish());
            close("websocket handshake: " + err);
            return;
        case WsClient::Hs::Done:
            break;
        }
        last_in_ns_ = wall_ns();
        log_.append(event("http_response").field("data", head).finish());
        state_ = State::Open;
        log_.append(event("ws_open").finish());
        if (on_open) on_open(*this);
        if (state_ != State::Open) return;
    }
    if (state_ != State::Open) return;

    std::vector<WsMessage> msgs;
    std::string err;
    bool ok = ws_.feed(plain_, msgs, err);
    for (auto& m : msgs) {
        handle(m);
        if (state_ == State::Closed) return;
    }
    if (!ok) close("websocket: " + err);
}

void Connection::handle(WsMessage& m) {
    last_in_ns_ = wall_ns();
    LogLine l = event("ws_in");
    l.field("op", ws_op_name(m.op));
    if (m.op == WsOp::Text) {
        l.field("data", m.payload);
    } else {
        l.field("data_b64", base64_encode(m.payload));
    }
    int64_t close_code = -1;
    if (m.op == WsOp::Close && m.payload.size() >= 2) {
        close_code = (int64_t(uint8_t(m.payload[0])) << 8) | uint8_t(m.payload[1]);
        l.field("code", close_code);
    }
    log_.append(l.finish());  // incoming: logged as soon as it's decoded

    switch (m.op) {
    case WsOp::Ping:
        send(WsOp::Pong, m.payload);
        break;
    case WsOp::Close:
        // Echo the close code back, then drop the TCP connection.
        send(WsOp::Close, m.payload.substr(0, 2));
        close("websocket close from peer, code " + std::to_string(close_code));
        break;
    default:
        break;
    }
}

void Connection::send(WsOp op, std::string_view payload) {
    if (state_ != State::Open) return;
    LogLine l = event("ws_out");
    l.field("op", ws_op_name(op));
    if (op == WsOp::Text) {
        l.field("data", payload);
    } else {
        l.field("data_b64", base64_encode(payload));
    }
    log_.append(l.finish());  // outgoing: logged BEFORE sending

    if (!tls_.write(WsClient::encode(op, payload))) {
        close("tls write: " + tls_.error_string());
        return;
    }
    last_out_ns_ = wall_ns();
    queue_ciphertext();
}

void Connection::queue_ciphertext() {
    out_ += tls_.drain_out();
    flush();
}

void Connection::flush() {
    if (state_ == State::Closed) return;
    while (out_off_ < out_.size()) {
        ssize_t n = ::send(fd_, out_.data() + out_off_, out_.size() - out_off_, kSendFlags);
        if (n > 0) {
            out_off_ += size_t(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;  // wait for POLLOUT
        close(errno_str("send", errno));
        return;
    }
    out_.clear();
    out_off_ = 0;
}

void Connection::close(std::string_view reason) {
    if (state_ == State::Closed) return;
    const bool had_socket = fd_ >= 0;
    log_.append(event(had_socket ? "tcp_close" : "connect_failed").field("reason", reason).finish());
    if (had_socket) {
        ::close(fd_);
        fd_ = -1;
    }
    state_ = State::Closed;
}

}  // namespace babo
