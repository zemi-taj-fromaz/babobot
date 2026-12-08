// babobot - step 1: connect to Hyperliquid and log everything.
//
// One thread, no async: a hand-written poll() loop drives the connection.
// Every event (TCP open/close, TLS, HTTP upgrade, every WebSocket message in
// and out) is appended to a binary log with a local timestamp.
// Read it with: babodump FILE
//
// Usage: babobot [--log PATH] [COIN ...]      (default coin: BTC)

#include "connection.h"
#include "event_log.h"
#include "tls.h"

#include <poll.h>
#include <sys/stat.h>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

using namespace babo;

namespace {

constexpr int64_t kSecond = 1'000'000'000;
constexpr int64_t kPingInterval = 30 * kSecond;  // HL drops connections idle for 60s
constexpr int64_t kStaleTimeout = 60 * kSecond;  // no incoming data -> reconnect
constexpr int64_t kMaxBackoff = 30 * kSecond;
constexpr int kPollTimeoutMs = 100;

volatile std::sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

std::string default_log_path() {
    ::mkdir("logs", 0755);
    std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    char buf[64];
    std::strftime(buf, sizeof buf, "logs/hl-%Y%m%d-%H%M%S.blog", &local);
    return buf;
}

void subscribe(Connection& c, const std::vector<std::string>& coins) {
    for (const auto& coin : coins) {
        c.send_text(R"({"method":"subscribe","subscription":{"type":"l2Book","coin":")" + coin + R"("}})");
        c.send_text(R"({"method":"subscribe","subscription":{"type":"trades","coin":")" + coin + R"("}})");
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::string log_path;
    std::vector<std::string> coins;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--log" && i + 1 < argc) {
            log_path = argv[++i];
        } else if (a == "-h" || a == "--help") {
            std::printf("usage: %s [--log PATH] [COIN ...]\n", argv[0]);
            return 0;
        } else {
            coins.push_back(a);
        }
    }
    if (coins.empty()) coins.push_back("BTC");
    if (log_path.empty()) log_path = default_log_path();

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGPIPE, SIG_IGN);

    SSL_CTX* ctx = TlsClient::make_ctx();
    EventLog log(log_path);
    std::fprintf(stderr, "recording to %s (Ctrl+C to stop)\n", log_path.c_str());

    std::string coin_list;
    for (const auto& c : coins) coin_list += (coin_list.empty() ? "" : ",") + c;
    log.append(EventType::SessionStart, 0, "venue=hyperliquid coins=" + coin_list);

    const Connection::Config cfg{"api.hyperliquid.xyz", 443, "/ws"};
    uint16_t next_conn_id = 1;
    std::unique_ptr<Connection> conn;
    int64_t reconnect_at = 0;
    int64_t backoff = kSecond;

    while (!g_stop) {
        // The loop itself may read the clock: it is the non-deterministic edge.
        const int64_t now = wall_ns();

        if (conn && conn->state() == Connection::State::Closed) {
            conn.reset();
            reconnect_at = now + backoff;
            std::fprintf(stderr, "disconnected, reconnecting in %llds\n", (long long)(backoff / kSecond));
            backoff = std::min(backoff * 2, kMaxBackoff);
        }
        if (!conn && now >= reconnect_at) {
            conn = std::make_unique<Connection>(next_conn_id++, cfg, ctx, log);
            conn->on_open = [&](Connection& c) {
                backoff = kSecond;
                std::fprintf(stderr, "connected (conn %u)\n", unsigned(c.id()));
                subscribe(c, coins);
            };
            conn->start();
            continue;  // start() may have failed immediately; re-check state
        }

        if (conn && conn->state() == Connection::State::Open) {
            if (now - conn->last_in_ns() > kStaleTimeout) {
                conn->close("no incoming data for 60s");
                continue;
            }
            if (now - conn->last_out_ns() > kPingInterval) {
                conn->send_text(R"({"method":"ping"})");
            }
        }

        pollfd pfd{-1, 0, 0};
        if (conn) {
            pfd.fd = conn->fd();
            pfd.events = short(POLLIN | (conn->wants_write() ? POLLOUT : 0));
        }
        int n = ::poll(&pfd, 1, kPollTimeoutMs);
        if (n <= 0 || !conn) continue;  // timeout, EINTR (Ctrl+C) or nothing to do

        if (pfd.revents & POLLOUT) conn->on_writable();
        if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) conn->on_readable();
    }

    if (conn) conn->close("shutdown");
    log.append(EventType::SessionEnd, 0);
    SSL_CTX_free(ctx);
    std::fprintf(stderr, "stopped, log: %s\n", log_path.c_str());
    return 0;
}
