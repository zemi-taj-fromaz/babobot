// babodump: print a binary event log as text, one record per line.
//
// Usage: babodump [-f] FILE
//   -f   keep following the file as it grows (like tail -f)
//
// Output: <t_ns> conn=<id> <type> [<ws op>] <payload>
// Payload bytes are printed as-is, except \n \r \t and other control bytes,
// which are escaped so every record stays on one line (grep-friendly).

#include "log_reader.h"
#include "ws.h"

#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <exception>
#include <string>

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

int main(int argc, char** argv) {
    bool follow = false;
    const char* path = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-f") == 0) {
            follow = true;
        } else {
            path = argv[i];
        }
    }
    if (!path) {
        std::fprintf(stderr, "usage: %s [-f] FILE\n", argv[0]);
        return 2;
    }

    try {
        LogReader reader(path);
        Record rec;
        std::string line;
        for (;;) {
            if (!reader.next(rec)) {
                if (!follow) break;
                std::fflush(stdout);
                ::usleep(20'000);  // poll the growing file every 20ms
                continue;
            }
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
