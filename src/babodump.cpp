// babodump: print a recording (event queue directory, or a legacy .blog
// file) as text, one record per line.
//
// Usage: babodump [-f | -s] PATH
//   -f   keep following a queue that is still being written, until it is
//        closed (like tail -f); works from another process too
//   -s   summary: how long received data waited in the kernel before it was
//        logged (t - kt, step 8), as percentiles
//
// Output: <t_ns> conn=<id> <type> [<ws op>] [wait=<t-kt>us] <payload>
// Payload bytes are printed as-is, except \n \r \t and other control bytes,
// which are escaped so every record stays on one line (grep-friendly).

#include "event_queue.h"
#include "ws.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <exception>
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

int summary(const char* path) {
    EventTailer reader(path, EventTailer::Mode::Finished);
    Record rec;
    std::vector<int64_t> waits;  // ns
    uint64_t incoming = 0;
    while (reader.next(rec)) {
        if (rec.type != EventType::WsIn) continue;
        ++incoming;
        if (rec.kt > 0) waits.push_back(rec.t - rec.kt);
    }
    std::printf("%llu ws_in records, %zu with a kernel timestamp\n", (unsigned long long)incoming, waits.size());
    if (waits.empty()) {
        std::printf("no kernel timestamps (macOS can't timestamp TCP; record on Linux)\n");
        return 0;
    }
    std::sort(waits.begin(), waits.end());
    auto pct = [&](double p) { return double(waits[size_t(p * double(waits.size() - 1))]) / 1e3; };
    std::printf("wait in kernel before logged (t - kt), microseconds:\n");
    std::printf("  min %.1f  p50 %.1f  p90 %.1f  p99 %.1f  max %.1f\n", double(waits.front()) / 1e3, pct(0.5),
                pct(0.9), pct(0.99), double(waits.back()) / 1e3);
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
