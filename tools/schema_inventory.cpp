// schema_inventory: what do a venue's messages actually contain?
//
// Walks every received WebSocket message (ws_in) in one or more recordings
// and prints every key path with how often it occurs, how often it is
// present in its parent object, its JSON types, and examples. Write a new
// parser from this inventory, and re-run it on fresh recordings to spot
// variants the parser doesn't know (like Hyperliquid's rare uncompressed
// l2 diff under "u").
//
//   schema_inventory [--venue hyperliquid] RECORDING...
//
// Paths start with the message's "channel" value when there is one:
//   trades.data[].px      a field of each object in the "data" array
//   l2.data.s.levels[][]  arrays of arrays
//   l2.data.c=>.l[][].p   "=>" : inside a field the venue's unpack hook
//                         decoded (Hyperliquid: base64 + raw deflate JSON)
//
// A diagnostics tool, not hot-path code: it uses std::map and std::string
// freely, and its JSON walker is tolerant (escapes allowed) so that it can
// describe messages the strict parser would reject.

#include "event_queue.h"
#include "record.h"

#include <openssl/evp.h>
#include <zlib.h>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace babo;

namespace {

// ---- statistics per path ---------------------------------------------------------

struct PathStats {
    uint64_t count = 0;                    // occurrences of this path
    std::map<std::string, uint64_t> types;  // "string(decimal)", "int", "object", ...
    std::set<std::string> values;           // distinct short scalar values, until too many
    bool many_values = false;
    std::string example;
    std::string first_seen;  // recording + time of the first occurrence (for rare paths)
    uint64_t parent_count = 0;  // occurrences of the parent object (keys only)
    bool is_key = false;        // an object key (vs an array element / root)
};

constexpr size_t kMaxDistinct = 8;
constexpr size_t kMaxValueLen = 24;
constexpr size_t kExampleLen = 60;

std::map<std::string, PathStats> g_paths;
std::map<std::string, uint64_t> g_objects;  // occurrences of each object path (for presence)
std::string g_where;                        // "recording @ t" of the current message
uint64_t g_messages = 0, g_not_json = 0, g_binary = 0, g_unpack_failed = 0;

bool is_decimal(std::string_view s) {
    size_t i = 0;
    if (i < s.size() && s[i] == '-') ++i;
    size_t digits = 0, dots = 0;
    for (; i < s.size(); ++i) {
        if (s[i] >= '0' && s[i] <= '9') {
            ++digits;
        } else if (s[i] == '.' && dots == 0) {
            ++dots;
        } else {
            return false;
        }
    }
    return digits > 0;
}
bool is_hex(std::string_view s) {
    if (s.size() < 3 || s[0] != '0' || s[1] != 'x') return false;
    return std::all_of(s.begin() + 2, s.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)); });
}

void record(const std::string& path, const std::string& type, std::string_view raw, bool scalar) {
    PathStats& p = g_paths[path];
    if (p.count == 0) {
        p.example = std::string(raw.substr(0, kExampleLen)) + (raw.size() > kExampleLen ? "..." : "");
        p.first_seen = g_where;
    }
    ++p.count;
    ++p.types[type];
    if (scalar && !p.many_values) {
        if (raw.size() > kMaxValueLen) {
            p.many_values = true;
        } else {
            p.values.insert(std::string(raw));
            if (p.values.size() > kMaxDistinct) p.many_values = true;
        }
    }
}

// ---- unpack hooks: fields that hold another JSON document ------------------------

// Returns the decoded JSON text if `path` is a field the venue packs.
using UnpackHook = std::function<std::optional<std::string>(const std::string& path, std::string_view value)>;

std::optional<std::string> hyperliquid_unpack(const std::string& path, std::string_view value) {
    if (path != "l2.data.c") return std::nullopt;  // compressed l2 diff: base64(raw deflate(JSON))
    std::vector<unsigned char> bin(value.size() / 4 * 3 + 3);
    int n = EVP_DecodeBlock(bin.data(), reinterpret_cast<const unsigned char*>(value.data()), int(value.size()));
    if (n < 0) return std::string();
    if (!value.empty() && value.back() == '=') --n;
    if (value.size() > 1 && value[value.size() - 2] == '=') --n;
    z_stream zs{};
    if (inflateInit2(&zs, -15) != Z_OK) return std::string();
    std::string out(256 * 1024, '\0');
    zs.next_in = bin.data();
    zs.avail_in = uInt(n);
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = uInt(out.size());
    const int r = inflate(&zs, Z_FINISH);
    out.resize(zs.total_out);
    inflateEnd(&zs);
    if (r != Z_STREAM_END) return std::string();
    return out;
}

UnpackHook g_unpack;

// ---- a tolerant JSON walker ------------------------------------------------------

struct Walker {
    std::string_view s;
    size_t i = 0;
    bool ok = true;

    void ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
    }
    bool fail() { return ok = false; }

    // Reads a string (decoding simple escapes); i on the opening quote.
    std::optional<std::string> str() {
        if (i >= s.size() || s[i] != '"') return fail(), std::nullopt;
        ++i;
        std::string out;
        while (i < s.size() && s[i] != '"') {
            if (s[i] == '\\' && i + 1 < s.size()) {
                out += s[i + 1] == 'n' ? '\n' : s[i + 1];  // good enough for an inventory
                i += 2;
                if (s[i - 1] == 'u') i += 4;
            } else {
                out += s[i++];
            }
        }
        if (i >= s.size()) return fail(), std::nullopt;
        ++i;
        return out;
    }

    // Walks one value at `path`. `key` is set when the value is an object member.
    void value(const std::string& path) {
        ws();
        if (i >= s.size()) {
            fail();
            return;
        }
        const size_t start = i;
        const char c = s[i];
        if (c == '{') {
            record(path, "object", s.substr(start, kExampleLen + 1), false);
            ++g_objects[path];
            ++i;
            ws();
            if (i < s.size() && s[i] == '}') {
                ++i;
                return;
            }
            while (ok) {
                ws();
                auto k = str();
                if (!k) return;
                ws();
                if (i >= s.size() || s[i] != ':') {
                    fail();
                    return;
                }
                ++i;
                const std::string child = path + "." + *k;
                PathStats& ps = g_paths[child];
                ps.is_key = true;
                value(child);
                ws();
                if (i < s.size() && s[i] == ',') {
                    ++i;
                } else if (i < s.size() && s[i] == '}') {
                    ++i;
                    return;
                } else {
                    fail();
                    return;
                }
            }
        } else if (c == '[') {
            record(path, "array", s.substr(start, kExampleLen + 1), false);
            ++i;
            ws();
            if (i < s.size() && s[i] == ']') {
                ++i;
                return;
            }
            while (ok) {
                value(path + "[]");
                ws();
                if (i < s.size() && s[i] == ',') {
                    ++i;
                } else if (i < s.size() && s[i] == ']') {
                    ++i;
                    return;
                } else {
                    fail();
                    return;
                }
            }
        } else if (c == '"') {
            auto v = str();
            if (!v) return;
            std::optional<std::string> inner = g_unpack ? g_unpack(path, *v) : std::nullopt;
            if (inner) {
                record(path, "string(packed JSON)", *v, false);
                if (inner->empty()) {
                    ++g_unpack_failed;
                    return;
                }
                Walker w{*inner};
                w.value(path + "=>");
                if (!w.ok) ++g_unpack_failed;
                return;
            }
            const char* type = v->empty()        ? "string(empty)"
                               : is_decimal(*v) ? "string(decimal)"
                               : is_hex(*v)     ? "string(hex)"
                                                : "string";
            record(path, type, *v, true);
        } else if (c == 't' || c == 'f' || c == 'n') {
            const std::string_view lit = c == 't' ? "true" : c == 'f' ? "false" : "null";
            if (s.substr(i, lit.size()) != lit) {
                fail();
                return;
            }
            i += lit.size();
            record(path, c == 'n' ? "null" : "bool", lit, true);
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            bool frac = false;
            while (i < s.size() && (std::strchr("+-0123456789", s[i]) || s[i] == '.' || s[i] == 'e' || s[i] == 'E')) {
                frac |= s[i] == '.' || s[i] == 'e' || s[i] == 'E';
                ++i;
            }
            record(path, frac ? "number(fraction)" : "int", s.substr(start, i - start), true);
        } else {
            fail();
        }
    }
};

// The root name of a message: its "channel" value, if any.
std::string channel_of(std::string_view msg) {
    const size_t k = msg.find("\"channel\"");
    if (k == std::string_view::npos) return "(no channel)";
    Walker w{msg, k + 9};
    w.ws();
    if (w.i >= msg.size() || msg[w.i] != ':') return "(no channel)";
    ++w.i;
    w.ws();
    auto v = w.str();
    return v ? *v : "(no channel)";
}

void inventory(std::string_view msg) {
    ++g_messages;
    const std::string root = channel_of(msg);
    Walker w{msg};
    w.value(root);
    w.ws();
    if (!w.ok || w.i != msg.size()) ++g_not_json;
}

// ---- report ----------------------------------------------------------------------

std::string parent_of(const std::string& path) {
    // strip the last ".key" (keys only; arrays end with "[]")
    const size_t dot = path.rfind('.');
    return dot == std::string::npos ? "" : path.substr(0, dot);
}

void report() {
    std::printf("%" PRIu64 " messages", g_messages);
    if (g_not_json) std::printf(", %" PRIu64 " not valid JSON", g_not_json);
    if (g_binary) std::printf(", %" PRIu64 " binary frames (skipped)", g_binary);
    if (g_unpack_failed) std::printf(", %" PRIu64 " packed fields failed to unpack", g_unpack_failed);
    std::printf("\n\n");
    int w = 4;
    for (const auto& [path, p] : g_paths) w = std::max(w, int(path.size()));
    std::printf("%-*s %8s %9s  %-24s %s\n", w, "path", "count", "presence", "types", "values / example");

    std::string last_root;
    for (auto& [path, p] : g_paths) {
        const std::string root = path.substr(0, path.find_first_of(".["));
        if (root != last_root) {
            std::printf("\n");
            last_root = root;
        }
        // Presence: how often the key appears in its parent object.
        std::string presence = "";
        bool rare = false;
        if (p.is_key) {
            const auto it = g_objects.find(parent_of(path));
            const uint64_t parents = it == g_objects.end() ? 0 : it->second;
            if (parents) {
                const double pct = 100.0 * double(p.count) / double(parents);
                char buf[24];
                if (p.count == parents) {
                    std::snprintf(buf, sizeof buf, "always");
                } else {
                    std::snprintf(buf, sizeof buf, pct < 0.1 ? "%.3f%%" : "%.1f%%", pct);
                    rare = pct < 1.0;
                }
                presence = buf;
            }
        }
        std::string types;
        for (const auto& [t, n] : p.types) {
            if (!types.empty()) types += " | ";
            types += t;
            if (p.types.size() > 1) types += " " + std::to_string(n);
        }
        std::string vals;
        if (!p.many_values && !p.values.empty()) {
            for (const auto& v : p.values) vals += (vals.empty() ? "" : " ") + v;
            vals = "{" + vals + "}";
        } else {
            vals = p.example;
        }
        std::printf("%-*s %8" PRIu64 " %9s  %-24s %s\n", w, path.c_str(), p.count, presence.c_str(), types.c_str(),
                    vals.c_str());
        if (rare) std::printf("%-*s ^ RARE (<1%% of its parent), first seen in %s\n", w, "", p.first_seen.c_str());
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> recordings;
    std::string venue = "hyperliquid";
    for (int a = 1; a < argc; ++a) {
        if (std::strcmp(argv[a], "--venue") == 0 && a + 1 < argc) {
            venue = argv[++a];
        } else {
            recordings.push_back(argv[a]);
        }
    }
    if (recordings.empty()) {
        std::fprintf(stderr, "usage: %s [--venue hyperliquid|none] RECORDING...\n", argv[0]);
        return 2;
    }
    if (venue == "hyperliquid") g_unpack = hyperliquid_unpack;

    for (const auto& r : recordings) {
        EventTailer events(r, EventTailer::Mode::Finished);
        Record rec;
        while (events.next(rec)) {
            if (rec.type != EventType::WsIn) continue;
            if (rec.op != uint8_t(0x1)) {  // WebSocket opcode: 0x1 text, 0x2 binary
                if (rec.op == 0x2) ++g_binary;
                continue;
            }
            g_where = r + " @ " + std::to_string(rec.t);
            inventory(rec.payload);
        }
    }
    report();
    return 0;
}
