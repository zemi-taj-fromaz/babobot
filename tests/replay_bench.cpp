// State machine benchmark: replays a recording many times and times every
// StateMachine::update() call. Same input every pass, no network, so two
// builds can be compared fairly (e.g. virtual vs static event dispatch).
//
// Usage: replay_bench RECORDING [PASSES] [--decode-only]   (default 30 passes)
//   default        times StateMachine::update() (decode + tracker + strategy +
//                  order manager); output goes to /dev/null, so the printing
//                  cost is included, as in the bot
//   --decode-only  times only Decoder::decode() into a sink that does nothing:
//                  the cost of turning raw messages into events
// It also counts heap allocations per record (after the first pass, which
// warms up every reused buffer), by record type.

#include "alloc_counter.h"
#include "decoder.h"
#include "event_queue.h"
#include "state_machine.h"

#ifdef __APPLE__
#include <pthread/qos.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

using namespace babo;

namespace {

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void report(const char* label, std::vector<int64_t>& v) {
    if (v.empty()) return;
    std::sort(v.begin(), v.end());
    auto at = [&](double q) { return double(v[size_t(q * double(v.size() - 1))]); };
    double sum = 0;
    for (int64_t x : v) sum += double(x);
    std::printf("  %-12s n=%-7zu mean %7.0f  p50 %7.0f  p90 %7.0f  p99 %7.0f  p99.9 %8.0f  max %8.0f ns\n", label,
                v.size(), sum / double(v.size()), at(0.5), at(0.9), at(0.99), at(0.999), double(v.back()));
}

// Receives events and does nothing with them.
struct NullSink {
    void on_conn(const ConnEvent&) {}
    void on_book(const BookSnapshot&) {}
    void on_book_delta(const BookDelta&) {}
    void on_book_invalid(const BookInvalid&) {}
    void on_trade(const Trade&) {}
    void on_decode_error(const DecodeError&) {}
    void on_schema_notice(const SchemaNotice&) {}
    void on_bbo(const BookTop&) {}
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s RECORDING [PASSES]\n", argv[0]);
        return 2;
    }
    const int passes = argc > 2 ? std::atoi(argv[2]) : 30;
    const bool decode_only = argc > 3 && std::strcmp(argv[3], "--decode-only") == 0;
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);  // prefer performance cores
#endif
    std::FILE* devnull = std::fopen("/dev/null", "w");

    std::vector<int64_t> ws_in, other, pass_ns;
    std::map<int, std::pair<uint64_t, uint64_t>> allocs;  // record type -> (records, allocations), passes 2+
    for (int p = 0; p < passes; ++p) {
        EventTailer events(argv[1], EventTailer::Mode::Finished);
        StateMachine sm(devnull);
        Decoder decoder;
        NullSink null_sink;
        Record rec;
        const int64_t start = now_ns();
        while (events.next(rec)) {
            const uint64_t a0 = thread_allocations();
            const int64_t t0 = now_ns();
            if (decode_only) {
                decoder.decode(rec, null_sink);
            } else {
                sm.update(rec);
            }
            const int64_t dt = now_ns() - t0;
            if (p > 0) {
                auto& [records, count] = allocs[int(rec.type)];
                ++records;
                count += thread_allocations() - a0;
            }
            (rec.type == EventType::WsIn ? ws_in : other).push_back(dt);
        }
        pass_ns.push_back(now_ns() - start);
    }

    std::printf("%d passes over %s, %s time:\n", passes, argv[1],
                decode_only ? "Decoder::decode()" : "StateMachine::update()");
    report("ws_in", ws_in);
    report("other", other);
    std::printf("  heap allocations per record type (passes 2-%d, after warm-up):\n", passes);
    for (const auto& [type, rc] : allocs) {
        std::printf("    %-16s %8llu records  %8llu allocations\n", event_type_name(EventType(type)),
                    (unsigned long long)rc.first, (unsigned long long)rc.second);
    }
    std::sort(pass_ns.begin(), pass_ns.end());
    std::printf("  whole pass   median %.3f ms\n", double(pass_ns[pass_ns.size() / 2]) / 1e6);
    return 0;
}
