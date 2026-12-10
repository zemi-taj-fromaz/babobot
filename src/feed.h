#pragma once

// Feed: one logical connection to a venue, kept alive on the reactor.
//
// Owns the current Connection and everything around it that used to live in
// the main loop:
//   - DNS through the Resolver (never blocks), with the last good addresses
//     as a fallback when DNS fails
//   - reconnect with exponential backoff (1s, 2s, 4s ... 30s)
//   - housekeeping in tick(), which the owner calls from one shared 1-second
//     timer (Feed has no timers of its own; everything below is a deadline on
//     the monotonic clock, checked once a second):
//       ping when nothing was sent for 30s (Hyperliquid drops idle connections)
//       reconnect when nothing was received for 60s
//       give up a TCP attempt after 10s, a TLS/WebSocket handshake after 15s
//       reconnect once the backoff has elapsed (so to the next second)
//   - registering the socket with the reactor, and write interest only while
//     there is data waiting to be sent
// Several Feeds can run side by side on one reactor (second venue, redundant
// feeds) without the loop knowing anything about them.

#include "connection.h"
#include "event_queue.h"
#include "reactor.h"
#include "resolver.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

namespace babo {

// Connection ids are shared by all feeds and never reused within a session.
class ConnIds {
public:
    uint16_t take() {
        uint16_t id = next_;
        if (++next_ == 0) next_ = 1;  // 0 means "no connection"
        return id;
    }

private:
    uint16_t next_ = 1;
};

class Feed : private Reactor::Handler {
public:
    struct Options {
        Connection::Config cfg;
        std::function<void(Connection&)> on_open;  // e.g. send subscriptions
        int64_t debug_disconnect_after_ns = 0;     // test hook: drop the first connection once (0 = off)
    };

    Feed(Reactor& reactor, Resolver& resolver, EventAppender& log, SSL_CTX* ctx, ConnIds& ids, Options opts);
    ~Feed() override;
    Feed(const Feed&) = delete;
    Feed& operator=(const Feed&) = delete;

    void start();
    void tick();  // once a second, from the owner's shared 1 s timer
    void shutdown(std::string_view reason);  // closes the connection, stops reconnecting

private:
    void on_io(bool readable, bool writable, bool error) override;
    void connect_now();
    void on_resolved(uint64_t attempt, Resolver::Result r);
    void after_conn_call();  // react to what the connection did: closed? write interest?
    void on_closed();

    Reactor& reactor_;
    Resolver& resolver_;
    EventAppender& log_;
    SSL_CTX* ctx_;
    ConnIds& ids_;
    Options opts_;

    std::unique_ptr<Connection> conn_;
    int watched_fd_ = -1;
    bool watched_write_ = false;

    uint64_t attempt_ = 0;  // ignores DNS answers for an older connection
    std::vector<Address> last_good_addrs_;
    int64_t backoff_ns_;
    int64_t reconnect_at_ = 0;  // mono_ns deadline for the next connection, 0 = none pending
    int64_t debug_at_ = 0;      // mono_ns deadline for the test disconnect, 0 = none
    bool ever_opened_ = false;
    bool stopped_ = false;
};

}  // namespace babo
