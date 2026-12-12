// babobot - steps 1 to 4 and 7.
//
// Live mode (default):
//   Thread 1 (main): networking + logging on a reactor (kqueue on macOS,
//     epoll on Linux). One thread, no async, never blocks: sockets, timers,
//     DNS answers and the action queue are all events. Every event (TCP
//     open/close, TLS, HTTP upgrade, every WebSocket message in and out, a
//     1-second timer tick) is appended to a binary log with a local timestamp.
//   Thread 2: follows the log file as it grows and feeds every record to the
//     state machine, which prints the timestamp and mid price and may decide
//     actions (place / cancel).
//   Actions go thread 2 -> thread 1 through a lock-free SPSC queue. Thread 1
//   stays the only writer of the file: it logs each action as an action_out
//   record BEFORE sending it, and the state machine reads that record back.
//   Thread 3 (resolver) only runs getaddrinfo() and hands answers back.
//
// Replay mode (--replay DIR): only thread 2's code, on a finished recording,
//   with no network. Its stdout must be byte-for-byte identical to the live
//   run's stdout (scripts/check_replay.sh checks this).
//
// Usage:
//   babobot [--log DIR] [--policy none|dry-once|paper-mm] [--spin] [--pin-net CPU] [--pin-sm CPU]
//           [--mm-coin COIN] [--spread-bps N] [--max-inv QTY] [--size QTY] [--requote-bps N]
//           [--debug-disconnect-after SECONDS] [COIN ...]
//   --spin     busy-spin both threads (never sleep): lowest latency, one full
//              core each. Meant for a server with pinned, isolated cores.
//   --pin-*    pin the networking / state machine thread to a CPU (Linux only)
//   paper-mm   step 10 market making without an exchange account: quotes are
//              decided and logged but not sent; acks and fills are simulated
//              from the public trades (optimistic: ignores queue position).
//              --mm-coin (default: first COIN), --spread-bps (2), --max-inv
//              (0.01), --size (0.002), --requote-bps (1)
//   babobot --replay DIR      (or a legacy .blog file)
// State machine output goes to stdout; status messages go to stderr.
// Read a recording as text with: babodump DIR

#include "action.h"
#include "action_queue.h"
#include "event_queue.h"
#include "fixed_point.h"
#include "feed.h"
#include "reactor.h"
#include "resolver.h"
#include "state_machine.h"
#include "thread_util.h"
#include "tls.h"

#ifdef BABO_COUNT_ALLOCS
#include "alloc_counter.h"
#endif

#include <pthread.h>
#include <sys/stat.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace babo;

namespace {

constexpr int64_t kSecond = 1'000'000'000;

volatile std::sig_atomic_t g_stop = 0;

// Steady-state heap allocation counts (babobot_allocs only): each thread
// takes a baseline once 10 timer ticks (~10 s) have gone by, and reports the
// difference at exit.
struct AllocWindow {
    uint64_t base = 0, end = 0, records = 0;
    bool started = false;
};
[[maybe_unused]] AllocWindow g_net_allocs, g_sm_allocs;
[[maybe_unused]] constexpr int kAllocWarmupTicks = 10;
void on_signal(int) { g_stop = 1; }

struct ReadStats {
    uint64_t records = 0;
    uint64_t bytes = 0;
    size_t incomplete_tail = 0;  // bytes of a half-written last record
    bool ok = false;
};

// Thread 2 (and the whole of replay mode): take events from the queue and
// feed the state machine until the queue is closed and fully read. In replay
// `actions` is null: decisions are made (and printed) but never sent.
ReadStats run_state_machine(EventTailer& events, ActionQueue* actions) {
    ReadStats stats;
    try {
        StateMachine sm(stdout);
        Record rec;
        [[maybe_unused]] int timer_records = 0;
        while (events.next(rec)) {
            for (const Action& a : sm.update(rec)) {
                if (actions) actions->append(a);
            }
#ifdef BABO_COUNT_ALLOCS
            if (rec.type == EventType::Timer && ++timer_records == kAllocWarmupTicks) {
                g_sm_allocs.base = thread_allocations();
                g_sm_allocs.started = true;
                if (std::getenv("BABO_ALLOC_TRACE")) trace_next_allocations(std::atoi(std::getenv("BABO_ALLOC_TRACE")));
            }
            if (g_sm_allocs.started) ++g_sm_allocs.records;
#endif
        }
#ifdef BABO_COUNT_ALLOCS
        g_sm_allocs.end = thread_allocations();
#endif
        std::fflush(stdout);
        stats.records = events.records_read();
        stats.bytes = events.bytes_read();
        stats.incomplete_tail = events.incomplete_tail();
        stats.ok = true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "state machine: %s\n", e.what());
        g_stop = 1;
    }
    return stats;
}

void warn_incomplete_tail(const ReadStats& s) {
    if (s.incomplete_tail > 0) {
        std::fprintf(stderr,
                     "warning: log ends with %zu bytes of an incomplete record "
                     "(recorder killed mid-write?); it was ignored\n",
                     s.incomplete_tail);
    }
}

int replay(const std::string& path) {
    const auto start = std::chrono::steady_clock::now();  // only for the speed report
    ReadStats s;
    try {
        EventTailer events(path, EventTailer::Mode::Finished);  // a recording: stop at its end
        s = run_state_machine(events, nullptr);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "replay: %s\n", e.what());
        return 1;
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (!s.ok) return 1;
    std::fprintf(stderr, "replay: %llu records, %.1f MB in %.3f s (%.0f records/s)\n",
                 (unsigned long long)s.records, double(s.bytes) / 1e6, secs,
                 secs > 0 ? double(s.records) / secs : 0.0);
    warn_incomplete_tail(s);
    return 0;
}

std::string default_log_path() {
    ::mkdir("logs", 0755);
    std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    char buf[64];
    std::strftime(buf, sizeof buf, "logs/hl-%Y%m%d-%H%M%S.q", &local);  // a queue directory
    return buf;
}

void subscribe(Connection& c, const std::vector<std::string>& coins) {
    for (const auto& coin : coins) {
        // "l2": one book snapshot, then incremental diffs (~2 per second).
        c.send_text(R"({"method":"subscribe","subscription":{"type":"l2","c":")" + coin + R"("}})");
        // "bbo": best bid/ask, sent on each block in which it changed.
        c.send_text(R"({"method":"subscribe","subscription":{"type":"bbo","coin":")" + coin + R"("}})");
        c.send_text(R"({"method":"subscribe","subscription":{"type":"trades","coin":")" + coin + R"("}})");
    }
}

void usage(const char* argv0) {
    std::printf(
        "usage: %s [--log DIR] [--policy none|dry-once|paper-mm] [--spin] [--pin-net CPU] [--pin-sm CPU]\n"
        "          [--mm-coin COIN] [--spread-bps N] [--max-inv QTY] [--size QTY] [--requote-bps N]\n"
        "          [--debug-disconnect-after SECONDS] [COIN ...]\n"
        "       %s --replay DIR\n",
        argv0, argv0);
}

// Ctrl+C / SIGTERM set g_stop. No SA_RESTART, so a blocking kevent/epoll_wait
// returns EINTR at once and the loop sees the flag.
void install_signal_handlers() {
    struct sigaction sa {};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    std::signal(SIGPIPE, SIG_IGN);
}

// Helper threads must not receive SIGINT/SIGTERM (the networking thread could
// then sleep through it): block them while creating threads, which inherit
// the mask, then unblock them on the main thread again.
class BlockStopSignals {
public:
    BlockStopSignals() {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGINT);
        sigaddset(&set, SIGTERM);
        pthread_sigmask(SIG_BLOCK, &set, &old_);
    }
    ~BlockStopSignals() { pthread_sigmask(SIG_SETMASK, &old_, nullptr); }

private:
    sigset_t old_;
};

}  // namespace

int main(int argc, char** argv) {
#ifdef BABO_COUNT_ALLOCS
    count_openssl_allocations();  // before OpenSSL allocates anything
#endif
    std::string log_path;
    std::string replay_path;
    std::string policy = "none";
    std::string mm_coin;
    std::string spread_bps = "2", requote_bps = "1", max_inv = "0.01", mm_size = "0.002";
    int64_t debug_disconnect_after = 0;  // 0 = off
    bool spin = false;
    int pin_net = -1;  // -1 = don't pin
    int pin_sm = -1;
    std::vector<std::string> coins;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--log" && i + 1 < argc) {
            log_path = argv[++i];
        } else if (a == "--replay" && i + 1 < argc) {
            replay_path = argv[++i];
        } else if (a == "--policy" && i + 1 < argc) {
            policy = argv[++i];
            if (policy != "none" && policy != "dry-once" && policy != "paper-mm") {
                std::fprintf(stderr, "unknown policy %s\n", policy.c_str());
                return 2;
            }
        } else if (a == "--mm-coin" && i + 1 < argc) {
            mm_coin = argv[++i];
        } else if (a == "--spread-bps" && i + 1 < argc) {
            spread_bps = argv[++i];
        } else if (a == "--requote-bps" && i + 1 < argc) {
            requote_bps = argv[++i];
        } else if (a == "--max-inv" && i + 1 < argc) {
            max_inv = argv[++i];
        } else if (a == "--size" && i + 1 < argc) {
            mm_size = argv[++i];
        } else if (a == "--spin") {
            spin = true;
        } else if (a == "--pin-net" && i + 1 < argc) {
            pin_net = std::atoi(argv[++i]);
        } else if (a == "--pin-sm" && i + 1 < argc) {
            pin_sm = std::atoi(argv[++i]);
        } else if (a == "--debug-disconnect-after" && i + 1 < argc) {
            debug_disconnect_after = std::atoll(argv[++i]) * kSecond;
        } else if (a == "-h" || a == "--help") {
            usage(argv[0]);
            return 0;
        } else if (!a.empty() && a[0] == '-') {
            std::fprintf(stderr, "unknown option %s\n", a.c_str());
            usage(argv[0]);
            return 2;
        } else {
            coins.push_back(a);
        }
    }

    if (!replay_path.empty()) return replay(replay_path);

    if (coins.empty()) coins.push_back("BTC");
    if (mm_coin.empty()) mm_coin = coins.front();
    {
        int64_t check;
        if (!parse_fixed(max_inv, check) || check <= 0 || !parse_fixed(mm_size, check) || check <= 0 ||
            std::atoll(spread_bps.c_str()) < 0 || std::atoll(requote_bps.c_str()) < 0) {
            std::fprintf(stderr, "bad market making parameters\n");
            return 2;
        }
    }
    if (log_path.empty()) log_path = default_log_path();
    install_signal_handlers();

    SSL_CTX* ctx = TlsClient::make_ctx();
    EventAppender log(log_path);  // creates the queue before thread 2 starts tailing it
    std::fprintf(stderr, "recording to %s (Ctrl+C to stop)\n", log_path.c_str());

    // Session settings go into the log, so the state machine (live and in
    // replay) reads them from there instead of from the command line.
    std::string coin_list;
    for (const auto& c : coins) coin_list += (coin_list.empty() ? "" : ",") + c;
    std::string session = "venue=hyperliquid coins=" + coin_list + " policy=" + policy;
    if (policy == "paper-mm") {
        session += " mm_coin=" + mm_coin + " spread_bps=" + spread_bps + " max_inv=" + max_inv + " size=" + mm_size +
                   " requote_bps=" + requote_bps;
    }
    log.append(EventType::SessionStart, 0, session);

    auto pin = [](const char* what, int cpu) {
        if (cpu < 0) return;
        std::string err = pin_current_thread(cpu);
        if (err.empty()) {
            std::fprintf(stderr, "%s thread pinned to cpu %d\n", what, cpu);
        } else {
            std::fprintf(stderr, "warning: can't pin %s thread to cpu %d: %s\n", what, cpu, err.c_str());
        }
    };
    pin("networking", pin_net);
    if (spin) std::fprintf(stderr, "busy-spin on: networking and state machine threads each use a full core\n");

    Reactor reactor;
    ActionQueue actions(spin ? std::function<void()>{} : [&reactor] { reactor.wakeup(); });
    ReadStats sm_stats;
    std::unique_ptr<Resolver> resolver;
    std::thread sm_thread;
    {
        BlockStopSignals block;  // helper threads inherit the blocked mask
        resolver = std::make_unique<Resolver>(reactor);
        sm_thread = std::thread([&] {
            pin("state machine", pin_sm);
            try {
                EventTailer events(log.path(), EventTailer::Mode::Follow,
                                   spin ? EventTailer::Wait::Spin : EventTailer::Wait::SpinThenSleep);
                sm_stats = run_state_machine(events, &actions);
            } catch (const std::exception& e) {
                std::fprintf(stderr, "state machine: %s\n", e.what());
                g_stop = 1;
            }
        });
    }

    // Action queue: drained after every pass. A new action wakes the reactor
    // (unless spinning), so it is logged and sent within microseconds.
    reactor.on_each_pass([&] {
        Action a;
        while (actions.next(a)) {
            ActionText text;  // on the stack: no heap allocation per action
            format_action(a, text);
            log.append(EventType::ActionOut, 0, text.view());  // logged BEFORE sending
            // TODO(step 5): sign the order and send it to the exchange.
        }
    });

    // Every venue connection. Adding a venue (e.g. Polymarket) means adding
    // an entry here; the tick and the shutdown below go through all of them.
    ConnIds conn_ids;
    std::vector<std::unique_ptr<Feed>> feeds;
    feeds.push_back(std::make_unique<Feed>(reactor, *resolver, log, ctx, conn_ids,
                                           Feed::Options{{"hyperliquid", "api.hyperliquid.xyz", 443, "/ws"},
                                                         [&coins](Connection& c) { subscribe(c, coins); },
                                                         debug_disconnect_after}));
    for (auto& f : feeds) f->start();

    // The one 1-second tick for everything:
    //   - a logged timer record, so the state machine can act when the market
    //     is quiet (timeouts, stale orders) without ever reading the clock
    //   - each feed's housekeeping: ping, stale data, timeouts, reconnect
    [[maybe_unused]] int ticks = 0;
    reactor.add_timer(kSecond, /*repeat=*/true, [&] {
        log.append(EventType::Timer, 0);
#ifdef BABO_COUNT_ALLOCS
        if (++ticks == kAllocWarmupTicks) {
            g_net_allocs.base = thread_allocations();
            g_net_allocs.started = true;
            if (std::getenv("BABO_ALLOC_TRACE")) trace_next_allocations(std::atoi(std::getenv("BABO_ALLOC_TRACE")));
        }
#endif
        for (auto& f : feeds) f->tick();
    });

    // The whole networking loop.
    while (!g_stop) reactor.run_once(spin ? 0 : -1);

#ifdef BABO_COUNT_ALLOCS
    g_net_allocs.end = thread_allocations();  // before shutdown: only steady-state running counts
#endif
    for (auto& f : feeds) f->shutdown("shutdown");
    log.append(EventType::SessionEnd, 0);
    log.close();  // after the last append: the state machine finishes reading, then stops
    sm_thread.join();
    resolver.reset();  // joins the resolver thread
    SSL_CTX_free(ctx);
    warn_incomplete_tail(sm_stats);
#ifdef BABO_COUNT_ALLOCS
    if (g_net_allocs.started) {
        std::fprintf(stderr, "heap allocations after %d s warm-up: networking thread %llu, state machine thread %llu (over %llu records)\n",
                     kAllocWarmupTicks, (unsigned long long)(g_net_allocs.end - g_net_allocs.base),
                     (unsigned long long)(g_sm_allocs.end - g_sm_allocs.base), (unsigned long long)g_sm_allocs.records);
    }
#endif
    std::fprintf(stderr, "stopped, log: %s\n", log_path.c_str());
    return 0;
}
