#include "connection.h"

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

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

Connection::Connection(uint16_t id, Config cfg, SSL_CTX* ctx, EventLog& log)
    : id_(id), cfg_(std::move(cfg)), tls_(ctx, cfg_.host), log_(log) {}

Connection::~Connection() {
    if (fd_ >= 0) ::close(fd_);
}

int64_t Connection::log(EventType type, std::string_view payload, WsOp op) {
    return log_.append(type, id_, payload, uint8_t(op));
}

void Connection::start() {
    const std::string port = std::to_string(cfg_.port);
    log(EventType::TcpConnecting, "venue=" + cfg_.venue + " host=" + cfg_.host + " port=" + port);

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    // Blocking DNS lookup: only on (re)connect, acceptable for now.
    // TODO(step 7): resolve outside the hot loop.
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

    log(EventType::TcpConnect, std::string("addr=") + addr);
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
    log(EventType::TcpOpen);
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
    log(EventType::TlsOpen, "version=" + tls_.version() + " cipher=" + tls_.cipher());

    state_ = State::WsHandshake;
    std::string req = ws_.make_handshake(cfg_.host, cfg_.path);
    last_out_ns_ = log(EventType::HttpRequest, req);  // log before sending
    if (!tls_.write(req)) {
        close("tls write: " + tls_.error_string());
        return;
    }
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

    bool ok = tls_.read(plain_);  // the one unavoidable copy: decryption
    process_plaintext();          // log everything decrypted, even if the session ended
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
            if (!head.empty()) log(EventType::HttpResponse, head);
            close("websocket handshake: " + err);
            return;
        case WsClient::Hs::Done:
            break;
        }
        last_in_ns_ = log(EventType::HttpResponse, head);
        state_ = State::Open;
        log(EventType::WsOpen);
        if (on_open) on_open(*this);
        if (state_ != State::Open) return;
    }
    if (state_ != State::Open) return;

    std::string err;
    bool ok = ws_.feed(
        plain_, [this](WsOp op, std::string_view payload) { return handle(op, payload); }, err);
    if (!ok && state_ != State::Closed) close("websocket: " + err);
}

bool Connection::handle(WsOp op, std::string_view payload) {
    // Incoming: logged as soon as it's decoded, straight from the decode buffer.
    last_in_ns_ = log(EventType::WsIn, payload, op);

    switch (op) {
    case WsOp::Ping:
        send(WsOp::Pong, payload);
        break;
    case WsOp::Close: {
        int code = payload.size() >= 2 ? (uint8_t(payload[0]) << 8) | uint8_t(payload[1]) : -1;
        // Echo the close code back, then drop the TCP connection.
        send(WsOp::Close, payload.substr(0, 2));
        close("websocket close from peer, code " + std::to_string(code));
        break;
    }
    default:
        break;
    }
    return state_ != State::Closed;
}

void Connection::send(WsOp op, std::string_view payload) {
    if (state_ != State::Open) return;
    last_out_ns_ = log(EventType::WsOut, payload, op);  // outgoing: logged BEFORE sending

    if (!tls_.write(WsClient::encode(op, payload))) {
        close("tls write: " + tls_.error_string());
        return;
    }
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
    log(had_socket ? EventType::TcpClose : EventType::ConnectFailed,
        "reason=" + std::string(reason));  // logged before closing
    if (had_socket) {
        ::close(fd_);
        fd_ = -1;
    }
    state_ = State::Closed;
}

}  // namespace babo
