// babodump: print a recording (event queue directory, or a legacy .blog
// file) as text, one record per line.
//
// Usage: babodump [-f | -s] PATH
//   -f   keep following a queue that is still being written, until it is
//        closed (like tail -f); works from another process too
//   -s   summary, as percentiles:
//          - kernel wait: how long received data waited in the kernel before
//            it was logged (t - kt, step 8; Linux only)
//          - staleness: our arrival time minus the exchange's own timestamp,
//            for book updates and trades (how old our picture of the market is)
//          - tick-to-order: from logging the market message that triggered a
//            decision to logging that decision as action_out (action_out.t -
//            decided_t): queue -> state machine -> action queue -> network thread
//
// Output: <t_ns> conn=<id> <type> [<ws op>] [wait=<t-kt>us] <payload>
// Payload bytes are printed as-is, except \n \r \t and other control bytes,
// which are escaped so every record stays on one line (grep-friendly).

#include "action.h"
#include "decoder.h"
#include "event_queue.h"
#include "ws.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <exception>
#include <map>
#include <string>
#include <vector>

using namespace babo;

namespace {

void append_escaped(std::string& out, std::string_view payload) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (unsigned char c : payload) {
        if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20 || c == 0x7f) {
            out += "\\x";
            out += kHex[c >> 4];
            out += kHex[c & 0xf];
        } else {
            out += char(c);
        }
    }
}

}  // namespace

// Collects exchange timestamps while the recording is decoded with the same
// Decoder/HlParser the bot uses: an EventSink that only measures.
class StalenessSink {
public:
    std::vector<int64_t> book_ns, trade_ns;  // local arrival time - exchange time
    uint64_t trades_from_history = 0;

    void on_conn(const ConnEvent& e) {
        if (e.status == ConnStatus::Open) open_at_[e.conn] = e.t;
    }
    void on_book(const BookSnapshot& e) { book_ns.push_back(e.t - e.exch_time_ms * 1'000'000); }
    void on_book_delta(const BookDelta& e) { book_ns.push_back(e.t - e.exch_time_ms * 1'000'000); }
    void on_book_invalid(const BookInvalid&) {}
    void on_trade(const Trade& e) {
        // Right after subscribing, Hyperliquid sends recent trades from before
        // we connected; those say nothing about delivery delay.
        auto it = open_at_.find(e.conn);
        if (it == open_at_.end() || e.exch_time_ms * 1'000'000 < it->second) {
            ++trades_from_history;
            return;
        }
        trade_ns.push_back(e.t - e.exch_time_ms * 1'000'000);
    }
    void on_decode_error(const DecodeError&) {}
    void on_schema_notice(const SchemaNotice&) {}
    void on_bbo(const BookTop&) {}

private:
    std::map<uint16_t, int64_t> open_at_;  // conn -> when its WebSocket opened (local time)
};

void print_percentiles(const char* label, std::vector<int64_t>& v, double unit, const char* unit_name) {
    if (v.empty()) {
        std::printf("  %-14s none\n", label);
        return;
    }
    std::sort(v.begin(), v.end());
    auto at = [&](double p) { return double(v[size_t(p * double(v.size() - 1))]) / unit; };
    std::printf("  %-14s n=%-7zu min %8.1f  p50 %8.1f  p90 %8.1f  p99 %8.1f  max %8.1f %s\n", label, v.size(),
                double(v.front()) / unit, at(0.5), at(0.9), at(0.99), double(v.back()) / unit, unit_name);
}

int summary(const char* path) {
    EventTailer reader(path, EventTailer::Mode::Finished);
    Decoder decoder;
    StalenessSink stale;
    Record rec;
    std::vector<int64_t> waits;  // ns
    std::vector<int64_t> tto;    // ns
    uint64_t incoming = 0;
    while (reader.next(rec)) {
        decoder.decode(rec, stale);
        if (rec.type == EventType::ActionOut) {
            Action a;
            if (parse_action(rec.payload, a)) tto.push_back(rec.t - a.decided_t);
        }
        if (rec.type != EventType::WsIn) continue;
        ++incoming;
        if (rec.kt > 0) waits.push_back(rec.t - rec.kt);
    }

    std::printf("%llu ws_in records\n\n", (unsigned long long)incoming);

    std::printf("staleness: local arrival time - exchange timestamp\n");
    std::printf("  (network + exchange-side delay + any offset between our clock and theirs; it does NOT include\n");
    std::printf("   the up-to-0.5 s a change can wait for Hyperliquid's next l2 push, which is invisible here)\n");
    print_percentiles("book updates", stale.book_ns, 1e6, "ms");
    print_percentiles("trades", stale.trade_ns, 1e6, "ms");
    if (stale.trades_from_history > 0) {
        std::printf("  (%llu trades from before the connection opened skipped: subscription history)\n",
                    (unsigned long long)stale.trades_from_history);
    }

    std::printf("\ntick-to-order: action_out.t - decided_t (on the Mac, log timestamps have 1 us resolution)\n");
    print_percentiles("actions", tto, 1e3, "us");

    std::printf("\nkernel wait: t - kt (received data waiting in the kernel before it was logged)\n");
    if (waits.empty()) {
        std::printf("  no kernel timestamps (macOS can't timestamp TCP; record on Linux)\n");
    } else {
        print_percentiles("ws_in", waits, 1e3, "us");
    }
    return 0;
}

int main(int argc, char** argv) {
    bool follow = false;
    bool stats = false;
    const char* path = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-f") == 0) {
            follow = true;
        } else if (std::strcmp(argv[i], "-s") == 0) {
            stats = true;
        } else {
            path = argv[i];
        }
    }
    if (!path) {
        std::fprintf(stderr, "usage: %s [-f | -s] PATH\n", argv[0]);
        return 2;
    }
    if (stats) {
        try {
            return summary(path);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "babodump: %s\n", e.what());
            return 1;
        }
    }

    if (follow) std::setvbuf(stdout, nullptr, _IOLBF, 0);  // show each record as it arrives
    try {
        EventTailer reader(path, follow ? EventTailer::Mode::Follow : EventTailer::Mode::Finished);
        Record rec;
        std::string line;
        while (reader.next(rec)) {
            line.clear();
            line += std::to_string(rec.t);
            line += " conn=";
            line += std::to_string(rec.conn);
            line += ' ';
            line += event_type_name(rec.type);
            if (rec.type == EventType::WsIn || rec.type == EventType::WsOut) {
                line += ' ';
                line += ws_op_name(WsOp(rec.op));
            }
            if (rec.kt > 0) {
                char w[32];
                std::snprintf(w, sizeof w, " wait=%.1fus", double(rec.t - rec.kt) / 1e3);
                line += w;
            }
            if (!rec.payload.empty()) {
                line += ' ';
                append_escaped(line, rec.payload);
            }
            line += '\n';
            std::fwrite(line.data(), 1, line.size(), stdout);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "babodump: %s\n", e.what());
        return 1;
    }
    return 0;
}
