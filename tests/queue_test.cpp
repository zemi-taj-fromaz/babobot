// Event queue test + benchmark.
//
// 1. Correctness: one thread appends N messages of varying size into a queue
//    with small segments (so it rolls over many times) while another thread
//    tails it live; every message must arrive complete, in order, unchanged.
//    Then a Finished-mode tailer reads the closed queue again from the start.
// 2. Latency: messages appended at a steady pace; the reader measures how
//    long each took from append to arrival. The mmap queue against the old
//    approach (write() into a file + a reader polling it with read()).
// 3. Writer stalls: how long append() itself takes on the writing thread
//    (where page faults and segment roll-overs land), with the default 64 MB
//    segments and with 1 MB segments (dozens of roll-overs).
//
// Usage: queue_test [SCRATCH_DIR]   (default: /tmp)

#include "event_log.h"
#include "event_queue.h"
#include "log_reader.h"

#include <unistd.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace babo;

namespace {

int g_failures = 0;
#define CHECK(cond, ...)                         \
    do {                                         \
        if (!(cond)) {                           \
            std::printf("FAIL: " __VA_ARGS__);   \
            std::printf("\n");                   \
            ++g_failures;                        \
        }                                        \
    } while (0)

// Deterministic payload for message i: length 0..999, bytes derived from i.
std::string payload_for(uint64_t i) {
    std::string s(size_t((i * 7919) % 1000), '\0');
    for (size_t k = 0; k < s.size(); ++k) s[k] = char((i + k * 31) & 0xff);
    return s;
}

// macOS can't pin threads; the closest thing is asking for the highest QoS
// class, which makes the scheduler prefer the performance cores.
void prefer_fast_core() {
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}

std::string fresh(const std::string& base, const char* name) {
    std::string p = base + "/babobot_queue_test_" + std::to_string(::getpid()) + "_" + name;
    std::system(("rm -rf '" + p + "'").c_str());
    return p;
}

void test_correctness(const std::string& base) {
    const uint64_t n = 2'000'000;
    const std::string dir = fresh(base, "correct");
    const size_t segment = size_t(1) << 20;  // 1 MB: hundreds of roll-overs

    EventAppender app(dir, segment);
    std::atomic<uint64_t> seen{0};
    std::thread reader([&] {
        EventTailer t(dir, EventTailer::Mode::Follow, EventTailer::Wait::Spin);
        Record r;
        uint64_t i = 0;
        while (t.next(r)) {
            const std::string want = payload_for(i);
            if (r.conn != uint16_t(i) || r.op != uint8_t(i % 7) || r.kt != int64_t(i) || r.payload != want) {
                std::printf("FAIL: message %llu differs\n", (unsigned long long)i);
                ++g_failures;
                break;
            }
            ++i;
        }
        seen = i;
    });

    const auto start = std::chrono::steady_clock::now();
    uint64_t bytes = 0;
    for (uint64_t i = 0; i < n; ++i) {
        const std::string p = payload_for(i);
        app.append(EventType::WsIn, uint16_t(i), p, uint8_t(i % 7), int64_t(i));
        bytes += p.size();
    }
    app.close();
    reader.join();
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    CHECK(seen == n, "live tailer saw %llu of %llu messages", (unsigned long long)seen.load(), (unsigned long long)n);

    EventTailer again(dir, EventTailer::Mode::Finished);
    Record r;
    uint64_t count = 0;
    while (again.next(r)) ++count;
    CHECK(count == n, "finished tailer read %llu of %llu", (unsigned long long)count, (unsigned long long)n);
    CHECK(again.incomplete_tail() == 0, "closed queue reports an incomplete tail");

    std::printf("correctness: %llu messages (%.0f MB payload, 1 MB segments) through a live tailer: %s\n",
                (unsigned long long)n, double(bytes) / 1e6, g_failures ? "FAILED" : "ok");
    std::printf("             %.2f s, %.1f M msg/s, %.0f MB/s\n", secs, double(n) / secs / 1e6, double(bytes) / secs / 1e6);
    std::system(("rm -rf '" + dir + "'").c_str());
}

struct Latency {
    double p50, p99, p999, max;
};

Latency summarize(std::vector<int64_t>& v) {
    std::sort(v.begin(), v.end());
    auto at = [&](double q) { return double(v[size_t(q * double(v.size() - 1))]); };
    return {at(0.5), at(0.99), at(0.999), double(v.back())};
}

// Writer appends a 200-byte message every 20 us; the reader (spinning) records
// arrival time minus send time. Both come from steady_clock, carried in the
// first 8 bytes of the payload: the log's own `t` is CLOCK_REALTIME, which
// on macOS only has microsecond resolution.
int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
int64_t sent_at(std::string_view payload) {
    int64_t t;
    std::memcpy(&t, payload.data(), 8);
    return t;
}
template <typename Append, typename Reader>
Latency measure(Append append, Reader make_reader_loop, uint64_t n) {
    std::vector<int64_t> lat;
    lat.reserve(n);
    std::atomic<bool> ready{false};
    std::thread reader([&] { make_reader_loop(lat, ready); });
    while (!ready) std::this_thread::yield();
    std::string payload(200, 'x');
    for (uint64_t i = 0; i < n; ++i) {
        const int64_t until = mono_ns() + 20'000;
        const int64_t t = now_ns();
        std::memcpy(payload.data(), &t, 8);
        append(payload);
        while (mono_ns() < until) {
        }
    }
    reader.join();
    return summarize(lat);
}

void bench_latency(const std::string& base) {
    const uint64_t n = 200'000;

    // mmap queue
    const std::string dir = fresh(base, "lat_mmap");
    EventAppender app(dir);
    uint64_t sent = 0;
    Latency q = measure(
        [&](const std::string& p) {
            app.append(EventType::WsIn, 1, p);
            if (++sent == n) app.close();
        },
        [&](std::vector<int64_t>& lat, std::atomic<bool>& ready) {
            EventTailer t(dir, EventTailer::Mode::Follow, EventTailer::Wait::Spin);
            ready = true;
            Record r;
            while (t.next(r)) lat.push_back(now_ns() - sent_at(r.payload));
        },
        n);
    std::system(("rm -rf '" + dir + "'").c_str());

    // the old way: write() into one file, read() polling it
    const std::string file = fresh(base, "lat_file") + ".blog";
    EventLog log(file);
    Latency f = measure(
        [&](const std::string& p) { log.append(EventType::WsIn, 1, p); },
        [&](std::vector<int64_t>& lat, std::atomic<bool>& ready) {
            LogReader reader(file);
            ready = true;
            Record r;
            while (lat.size() < n) {
                if (reader.next(r)) lat.push_back(now_ns() - sent_at(r.payload));
            }
        },
        n);
    std::system(("rm -f '" + file + "'").c_str());

    std::printf("latency, append -> reader (200 B messages every 20 us, reader spinning), microseconds:\n");
    std::printf("  %-28s p50 %6.2f  p99 %6.2f  p99.9 %7.2f  max %8.1f\n", "mmap queue (new)", q.p50 / 1e3,
                q.p99 / 1e3, q.p999 / 1e3, q.max / 1e3);
    std::printf("  %-28s p50 %6.2f  p99 %6.2f  p99.9 %7.2f  max %8.1f\n", "write()+read() file (old)",
                f.p50 / 1e3, f.p99 / 1e3, f.p999 / 1e3, f.max / 1e3);
}

// Writer-side cost: time spent inside append() (page faults and segment
// roll-overs show up here), plus append -> reader latency, at a steady pace.
void bench_writer(const std::string& base, size_t segment, const char* label) {
    const uint64_t n = 200'000;
    const std::string dir = fresh(base, "writer");
    EventAppender app(dir, segment);
    std::vector<int64_t> lat, cost;
    lat.reserve(n);
    cost.reserve(n);
    std::atomic<bool> ready{false};
    std::thread reader([&] {
        prefer_fast_core();
        EventTailer t(dir, EventTailer::Mode::Follow, EventTailer::Wait::Spin);
        ready = true;
        Record r;
        while (t.next(r)) lat.push_back(now_ns() - sent_at(r.payload));
    });
    while (!ready) std::this_thread::yield();
    prefer_fast_core();

    std::string payload(200, 'x');
    for (uint64_t i = 0; i < n; ++i) {
        const int64_t until = mono_ns() + 20'000;
        const int64_t t0 = now_ns();
        std::memcpy(payload.data(), &t0, 8);
        app.append(EventType::WsIn, 1, payload);
        cost.push_back(now_ns() - t0);
        while (mono_ns() < until) {
        }
    }
    app.close();
    reader.join();
    std::system(("rm -rf '" + dir + "'").c_str());

    const Latency c = summarize(cost), l = summarize(lat);
    std::printf("  %-22s append()  p50 %6.2f  p99 %6.2f  p99.9 %7.2f  max %8.1f\n", label, c.p50 / 1e3, c.p99 / 1e3,
                c.p999 / 1e3, c.max / 1e3);
    std::printf("  %-22s -> reader p50 %6.2f  p99 %6.2f  p99.9 %7.2f  max %8.1f\n", "", l.p50 / 1e3, l.p99 / 1e3,
                l.p999 / 1e3, l.max / 1e3);
}

}  // namespace

int main(int argc, char** argv) {
    const std::string base = argc > 1 ? argv[1] : "/tmp";
    test_correctness(base);
    bench_latency(base);
    std::printf("writer stalls (200 B every 20 us, ~45 MB written), microseconds:\n");
    bench_writer(base, kDefaultSegmentSize, "64 MB segments");
    bench_writer(base, size_t(1) << 20, "1 MB segments (~45 rolls)");
    std::printf(g_failures ? "\nFAILED (%d)\n" : "\nall checks passed\n", g_failures);
    return g_failures ? 1 : 0;
}
