#include "connection.h"

#include "rx_timestamp.h"

#include <fcntl.h>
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
// the rest of the loop. The reactor is level-triggered, so leftover data is
// reported again on the next pass.
constexpr int kMaxReadsPerWake = 8;

std::string errno_str(const char* what, int err) { return std::string(what) + ": " + std::strerror(err); }

}  // namespace

Connection::Connection(uint16_t id, Config cfg, SSL_CTX* ctx, EventAppender& log)
    : id_(id), cfg_(std::move(cfg)), tls_(ctx, cfg_.host), log_(log) {
    // Reused buffers, reserved up front: reading and sending don't allocate
    // once they hold the largest message seen.
    plain_.reserve(256 * 1024);
    out_.reserve(256 * 1024);
    frame_.reserve(16 * 1024);
}

Connection::~Connection() { release_socket(); }

int64_t Connection::log(EventType type, std::string_view payload, WsOp op) {
    return log_.append(type, id_, payload, uint8_t(op));
}

// Incoming events carry the kernel receive time of the read that completed them.
int64_t Connection::log_in(EventType type, std::string_view payload, WsOp op) {
    return log_.append(type, id_, payload, uint8_t(op), rx_kt_);
}

void Connection::begin() {
    log(EventType::TcpConnecting,
        "venue=" + cfg_.venue + " host=" + cfg_.host + " port=" + std::to_string(cfg_.port));
    set_state(State::Resolving);
}

void Connection::resolve_failed(std::string_view reason) { close("dns: " + std::string(reason)); }

void Connection::connect(std::vector<Address> addrs, std::string_view source) {
    if (state_ != State::Resolving) return;
    addrs_ = std::move(addrs);
    next_addr_ = 0;
    std::string list;
    for (const auto& a : addrs_) list += (list.empty() ? "" : ",") + a.text;
    log(EventType::DnsResolved, "source=" + std::string(source) + " addrs=" + list);
    try_next_address("no addresses");
}

// Tries the remaining addresses in order until a connect() is under way.
void Connection::try_next_address(std::string last_error) {
    while (next_addr_ < addrs_.size()) {
        const Address& a = addrs_[next_addr_++];
        int fd = ::socket(a.sa.ss_family, SOCK_STREAM, 0);
        if (fd < 0) {
            last_error = errno_str("socket", errno);
            log(EventType::TcpAttemptFailed, "addr=" + a.text + " reason=" + last_error);
            continue;
        }
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        const bool rx_ts = enable_rx_timestamps(fd);
#ifdef SO_NOSIGPIPE
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        fd_ = fd;
        current_addr_ = a.text;
        if (on_socket_opened) on_socket_opened(fd_);

        log(EventType::TcpConnect, "addr=" + a.text + (rx_ts ? " rx_ts=kernel" : " rx_ts=none"));
        set_state(State::Connecting);
        int rc = ::connect(fd_, reinterpret_cast<const sockaddr*>(&a.sa), a.len);
        if (rc == 0) {
            on_tcp_connected();
            return;
        }
        if (errno == EINPROGRESS) return;  // completes when the socket becomes writable
        last_error = errno_str("connect", errno);
        abandon_attempt(last_error);
    }
    close(last_error);  // no socket left: logged as connect_failed
}

void Connection::abandon_attempt(const std::string& reason) {
    log(EventType::TcpAttemptFailed, "addr=" + current_addr_ + " reason=" + reason);
    release_socket();
}

void Connection::connect_timed_out() {
    if (state_ != State::Connecting) return;
    abandon_attempt("connect timeout");
    try_next_address("connect timeout");
}

void Connection::release_socket() {
    if (fd_ < 0) return;
    if (on_socket_closing) on_socket_closing(fd_);  // unregister before the number can be reused
    ::close(fd_);
    fd_ = -1;
}

void Connection::set_state(State s) {
    state_ = s;
    state_since_mono_ = mono_ns();
}

void Connection::on_writable() {
    if (state_ == State::Closed) return;
    if (state_ == State::Connecting) {
        int err = 0;
        socklen_t len = sizeof err;
        getsockopt(fd_, SOL_SOCKET, SO_ERROR, &err, &len);
        if (err != 0) {
            std::string reason = errno_str("connect", err);
            abandon_attempt(reason);
            try_next_address(reason);
            return;
        }
        on_tcp_connected();
        return;
    }
    flush();
}

void Connection::on_tcp_connected() {
    log(EventType::TcpOpen);
    set_state(State::TlsHandshake);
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
    log_in(EventType::TlsOpen, "version=" + tls_.version() + " cipher=" + tls_.cipher());

    set_state(State::WsHandshake);
    std::string req = ws_.make_handshake(cfg_.host, cfg_.path);
    log(EventType::HttpRequest, req);  // log before sending
    last_out_mono_ = mono_ns();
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
    if (fd_ < 0) return;

    // Each read is decrypted and parsed right away, before the next read.
    // Every event that completes while processing a read was therefore
    // completed by the bytes of THAT read, and gets its kernel timestamp
    // (step 8). On Linux that is the arrival time of the last packet in the
    // read: exact when the read ends with the event's last packet, otherwise
    // an upper bound. (TLS records hide which ciphertext bytes produced which
    // plaintext, so this is as precise as it gets without smaller reads.)
    char buf[kReadChunk];
    for (int i = 0; i < kMaxReadsPerWake; ++i) {
        int64_t kt = 0;
        ssize_t n = recv_with_timestamp(fd_, buf, sizeof buf, kt);
        if (n > 0) {
            rx_kt_ = kt;
            tls_.feed(buf, size_t(n));
            process_tls();
            rx_kt_ = 0;
            if (state_ == State::Closed) return;
            if (size_t(n) < sizeof buf) break;  // socket drained
            continue;
        }
        if (n == 0) {
            close("peer closed connection");
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        close(errno_str("recv", errno));
        return;
    }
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
            if (!head.empty()) log_in(EventType::HttpResponse, head);
            close("websocket handshake: " + err);
            return;
        case WsClient::Hs::Done:
            break;
        }
        log_in(EventType::HttpResponse, head);
        last_in_mono_ = mono_ns();
        set_state(State::Open);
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
    log_in(EventType::WsIn, payload, op);
    last_in_mono_ = mono_ns();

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
    log(EventType::WsOut, payload, op);  // outgoing: logged BEFORE sending
    last_out_mono_ = mono_ns();

    WsClient::encode(op, payload, frame_);  // into a reused buffer
    if (!tls_.write(frame_)) {
        close("tls write: " + tls_.error_string());
        return;
    }
    queue_ciphertext();
}

void Connection::queue_ciphertext() {
    tls_.drain_into(out_);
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
    release_socket();
    set_state(State::Closed);
}

}  // namespace babo
