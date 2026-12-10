#include "feed.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace babo {

namespace {

constexpr int64_t kSecond = 1'000'000'000;
constexpr int64_t kPingAfter = 30 * kSecond;  // Hyperliquid drops connections idle for 60s
constexpr int64_t kStaleAfter = 60 * kSecond;
constexpr int64_t kConnectTimeout = 10 * kSecond;
constexpr int64_t kHandshakeTimeout = 15 * kSecond;
constexpr int64_t kMinBackoff = kSecond;
constexpr int64_t kMaxBackoff = 30 * kSecond;

}  // namespace

Feed::Feed(Reactor& reactor, Resolver& resolver, EventAppender& log, SSL_CTX* ctx, ConnIds& ids, Options opts)
    : reactor_(reactor),
      resolver_(resolver),
      log_(log),
      ctx_(ctx),
      ids_(ids),
      opts_(std::move(opts)),
      backoff_ns_(kMinBackoff) {}

Feed::~Feed() { shutdown("shutdown"); }

void Feed::start() { connect_now(); }

void Feed::shutdown(std::string_view reason) {
    if (stopped_) return;
    stopped_ = true;
    if (conn_) {
        conn_->close(reason);
        conn_.reset();
    }
}

void Feed::connect_now() {
    reconnect_at_ = 0;
    if (stopped_) return;

    conn_ = std::make_unique<Connection>(ids_.take(), opts_.cfg, ctx_, log_);
    conn_->on_socket_opened = [this](int fd) {
        reactor_.watch(fd, this, /*want_write=*/true);  // connecting: wait for writable
        watched_fd_ = fd;
        watched_write_ = true;
    };
    conn_->on_socket_closing = [this](int fd) {
        reactor_.unwatch(fd);
        watched_fd_ = -1;
    };
    conn_->on_open = [this](Connection& c) {
        backoff_ns_ = kMinBackoff;
        std::fprintf(stderr, "connected (conn %u)\n", unsigned(c.id()));
        if (!ever_opened_ && opts_.debug_disconnect_after_ns > 0) {
            debug_at_ = mono_ns() + opts_.debug_disconnect_after_ns;
        }
        ever_opened_ = true;
        if (opts_.on_open) opts_.on_open(c);
    };

    conn_->begin();
    const uint64_t attempt = ++attempt_;
    resolver_.resolve(opts_.cfg.host, opts_.cfg.port,
                      [this, attempt](Resolver::Result r) { on_resolved(attempt, std::move(r)); });
}

void Feed::on_resolved(uint64_t attempt, Resolver::Result r) {
    if (attempt != attempt_ || !conn_ || stopped_) return;  // answer for a connection that is gone
    if (!r.addrs.empty()) {
        last_good_addrs_ = r.addrs;
        conn_->connect(std::move(r.addrs), "dns");
    } else if (!last_good_addrs_.empty()) {
        // DNS is down but we know where the venue was: try that.
        conn_->connect(last_good_addrs_, "cache");
    } else {
        conn_->resolve_failed(r.error);
    }
    after_conn_call();
}

void Feed::on_io(bool readable, bool writable, bool error) {
    if (!conn_) return;
    if (writable) conn_->on_writable();
    if ((readable || error) && conn_ && conn_->state() != Connection::State::Closed) conn_->on_readable();
    after_conn_call();
}

// Called once a second by the shared 1 s tick. Everything here compares
// monotonic times already in memory; the network is touched only when
// something is actually due (a ping, a reconnect, a timeout).
void Feed::tick() {
    if (stopped_) return;
    const int64_t now = mono_ns();
    if (!conn_) {
        if (reconnect_at_ != 0 && now >= reconnect_at_) connect_now();  // backoff elapsed
        return;
    }
    if (debug_at_ != 0 && now >= debug_at_) {  // test hook: drop the connection once
        debug_at_ = 0;
        conn_->close("debug: forced disconnect");
        after_conn_call();
        return;
    }
    const int64_t in_state = now - conn_->state_since_mono();
    switch (conn_->state()) {
    case Connection::State::Resolving:
        break;  // the resolver always answers eventually
    case Connection::State::Connecting:
        if (in_state > kConnectTimeout) conn_->connect_timed_out();
        break;
    case Connection::State::TlsHandshake:
    case Connection::State::WsHandshake:
        if (in_state > kHandshakeTimeout) conn_->close("handshake timeout");
        break;
    case Connection::State::Open:
        if (now - conn_->last_in_mono() > kStaleAfter) {
            conn_->close("no incoming data for 60s");
        } else if (now - conn_->last_out_mono() > kPingAfter) {
            conn_->send_text(R"({"method":"ping"})");
        }
        break;
    case Connection::State::Closed:
        break;
    }
    after_conn_call();
}

void Feed::after_conn_call() {
    if (!conn_) return;
    if (conn_->state() == Connection::State::Closed) {
        on_closed();
        return;
    }
    if (watched_fd_ >= 0) {
        const bool want = conn_->wants_write();
        if (want != watched_write_) {
            reactor_.set_write(watched_fd_, want);
            watched_write_ = want;
        }
    }
}

void Feed::on_closed() {
    conn_.reset();  // its socket was already unregistered (on_socket_closing)
    if (stopped_) return;
    std::fprintf(stderr, "disconnected, reconnecting in %llds\n", (long long)(backoff_ns_ / kSecond));
    reconnect_at_ = mono_ns() + backoff_ns_;  // the next tick at or after this reconnects
    backoff_ns_ = std::min(backoff_ns_ * 2, kMaxBackoff);
}

}  // namespace babo
