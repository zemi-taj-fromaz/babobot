#include "hl_parser.h"

#include <openssl/evp.h>
#include <simdjson.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace babo {

static_assert(kPayloadPadding >= simdjson::SIMDJSON_PADDING);

namespace {
namespace od = simdjson::ondemand;

constexpr size_t kMaxLevels = 20;                     // per side, Hyperliquid's book depth
constexpr size_t kMaxInflated = 16u * 1024 * 1024;   // sanity limit for one diff

struct BadField {
    const char* what;
};

int64_t fixed_field(od::object& o, std::string_view key) {
    std::string_view s = o[key].get_string();
    int64_t v;
    if (!parse_fixed(s, v)) throw BadField{"bad decimal number"};
    return v;
}

}  // namespace

struct HlParser::Impl {
    od::parser parser;        // outer message
    od::parser diff_parser;   // decompressed diff (outer document still in use)

    // Reused buffers: no allocation per message once warmed up.
    std::vector<BookLevel> bids, asks;
    std::vector<BookChange> changes;
    std::vector<unsigned char> compressed;
    std::vector<char> inflated;
    z_stream zs{};

    // Prices of the current ladder per (connection, coin): [0] bids best-first,
    // [1] asks best-first. Needed to turn the diff's positions into prices.
    using Ladder = std::array<std::vector<Px>, 2>;
    std::map<std::pair<uint16_t, std::string>, Ladder> ladders;

    Impl() {
        if (inflateInit2(&zs, -15) != Z_OK) throw std::runtime_error("inflateInit2 failed");  // raw deflate
    }
    ~Impl() { inflateEnd(&zs); }

    // ---- snapshot: "l2" {"s": ...} -------------------------------------
    void snapshot(const Record& rec, od::object data, EventSink& sink) {
        std::string_view coin = data["coin"].get_string();
        int64_t exch_time = data["time"].get_int64();

        bids.clear();
        asks.clear();
        int side = 0;
        for (auto side_value : data["levels"].get_array()) {
            if (side > 1) throw BadField{"book has more than two sides"};
            std::vector<BookLevel>& dst = side == 0 ? bids : asks;
            for (auto level_value : side_value.get_array()) {
                od::object level = level_value.get_object();
                BookLevel l{};
                l.px = fixed_field(level, "px");
                l.sz = fixed_field(level, "sz");
                l.orders = uint32_t(uint64_t(level["n"].get_uint64()));
                dst.push_back(l);
            }
            ++side;
        }

        Ladder& lad = ladders[{rec.conn, std::string(coin)}];
        lad[0].clear();
        lad[1].clear();
        for (const auto& l : bids) lad[0].push_back(l.px);
        for (const auto& l : asks) lad[1].push_back(l.px);

        sink.on_book({rec.t, rec.conn, Venue::Hyperliquid, coin, exch_time, bids, asks});
    }

    // ---- "l2" {"c": base64(deflate(json))} ------------------------------
    void diff(const Record& rec, std::string_view b64, EventSink& sink) {
        std::string_view json = decompress(b64);
        // simdjson needs padding after the input; decompress() leaves it.
        od::document doc = diff_parser.iterate(
            simdjson::padded_string_view(json.data(), json.size(), inflated.size()));
        od::object d = doc.get_object();

        std::string_view coin = d["c"].get_string();
        const std::string coin_key(coin);  // coin's view dies on the next string read
        int64_t exch_time = d["t"].get_int64();

        auto it = ladders.find({rec.conn, coin_key});
        if (it == ladders.end()) {
            sink.on_book_invalid({rec.t, rec.conn, Venue::Hyperliquid, coin_key, "diff before any snapshot"});
            return;
        }
        Ladder& lad = it->second;

        // "r": positions to remove, per side.
        std::vector<bool> removed[2] = {std::vector<bool>(lad[0].size()), std::vector<bool>(lad[1].size())};
        int side = 0;
        for (auto side_value : d["r"].get_array()) {
            if (side > 1) throw BadField{"diff has more than two sides"};
            for (auto idx_value : side_value.get_array()) {
                uint64_t idx = idx_value.get_uint64();
                if (idx >= removed[side].size()) {
                    invalidate(rec, it, coin_key, sink, "diff removes a position we don't have");
                    return;
                }
                removed[side][idx] = true;
            }
            ++side;
        }

        changes.clear();
        // Removals first: every removed price that isn't set again below.
        // "l" is read into `sets` first so we can tell those apart.
        std::vector<BookChange> sets;
        side = 0;
        for (auto side_value : d["l"].get_array()) {
            if (side > 1) throw BadField{"diff has more than two sides"};
            for (auto level_value : side_value.get_array()) {
                od::object level = level_value.get_object();
                Px px = fixed_field(level, "p");
                Qty sz = fixed_field(level, "s");
                sets.push_back({side == 0 ? Side::Buy : Side::Sell, px, sz});
            }
            ++side;
        }

        for (int s = 0; s < 2; ++s) {
            const Side book_side = s == 0 ? Side::Buy : Side::Sell;
            std::vector<Px> next;
            next.reserve(kMaxLevels);
            for (size_t i = 0; i < lad[s].size(); ++i) {
                Px px = lad[s][i];
                if (!removed[s][i]) {
                    next.push_back(px);
                    continue;
                }
                bool set_again = std::any_of(sets.begin(), sets.end(),
                                             [&](const BookChange& c) { return c.side == book_side && c.px == px; });
                if (!set_again) changes.push_back({book_side, px, 0});
            }
            for (const auto& c : sets) {
                if (c.side == book_side && std::find(next.begin(), next.end(), c.px) == next.end()) {
                    next.push_back(c.px);
                }
            }
            if (s == 0) {
                std::sort(next.begin(), next.end(), std::greater<>());  // bids: best = highest
            } else {
                std::sort(next.begin(), next.end());  // asks: best = lowest
            }
            if (next.size() > kMaxLevels) {
                invalidate(rec, it, coin_key, sink, "diff leaves more than 20 levels");
                return;
            }
            lad[s] = std::move(next);
        }
        changes.insert(changes.end(), sets.begin(), sets.end());

        sink.on_book_delta({rec.t, rec.conn, Venue::Hyperliquid, coin_key, exch_time, changes});
    }

    void invalidate(const Record& rec, std::map<std::pair<uint16_t, std::string>, Ladder>::iterator it,
                    const std::string& coin, EventSink& sink, std::string_view reason) {
        ladders.erase(it);  // ignore further diffs until a new snapshot
        sink.on_book_invalid({rec.t, rec.conn, Venue::Hyperliquid, coin, reason});
    }

    // base64 -> raw deflate -> JSON in `inflated`, followed by padding.
    std::string_view decompress(std::string_view b64) {
        compressed.resize(b64.size() / 4 * 3 + 3);
        int n = EVP_DecodeBlock(compressed.data(), reinterpret_cast<const unsigned char*>(b64.data()),
                                int(b64.size()));
        if (n < 0) throw BadField{"bad base64 in l2 diff"};
        // EVP_DecodeBlock counts '=' padding as decoded zero bytes; drop them.
        if (!b64.empty() && b64.back() == '=') --n;
        if (b64.size() > 1 && b64[b64.size() - 2] == '=') --n;

        if (inflated.size() < 4096) inflated.resize(4096);
        inflateReset(&zs);
        zs.next_in = compressed.data();
        zs.avail_in = uInt(n);
        size_t used = 0;
        for (;;) {
            if (inflated.size() - used <= kPayloadPadding) {
                if (inflated.size() >= kMaxInflated) throw BadField{"l2 diff too large"};
                inflated.resize(inflated.size() * 2);
            }
            zs.next_out = reinterpret_cast<Bytef*>(inflated.data() + used);
            zs.avail_out = uInt(inflated.size() - used - kPayloadPadding);
            int ret = inflate(&zs, Z_NO_FLUSH);
            used = inflated.size() - kPayloadPadding - zs.avail_out;
            if (ret == Z_STREAM_END) break;
            if (ret == Z_OK && zs.avail_out == 0) continue;  // need more room
            throw BadField{"corrupt deflate data in l2 diff"};
        }
        return std::string_view(inflated.data(), used);
    }

    // ---- trades ----------------------------------------------------------
    void trades(const Record& rec, od::array data, EventSink& sink) {
        for (auto trade_value : data) {
            od::object o = trade_value.get_object();
            Trade t{};
            t.t = rec.t;
            t.conn = rec.conn;
            t.venue = Venue::Hyperliquid;
            t.coin = o["coin"].get_string();
            std::string_view side = o["side"].get_string();
            if (side == "B") {
                t.aggressor = Side::Buy;
            } else if (side == "A") {
                t.aggressor = Side::Sell;
            } else {
                throw BadField{"unknown trade side"};
            }
            t.px = fixed_field(o, "px");
            t.sz = fixed_field(o, "sz");
            t.exch_time_ms = o["time"].get_int64();
            t.trade_id = int64_t(uint64_t(o["tid"].get_uint64()));
            sink.on_trade(t);
        }
    }
};

HlParser::HlParser() : impl_(std::make_unique<Impl>()) {}
HlParser::~HlParser() = default;

void HlParser::drop_connection(uint16_t conn) {
    std::erase_if(impl_->ladders, [conn](const auto& entry) { return entry.first.first == conn; });
}

void HlParser::parse(const Record& rec, EventSink& sink) {
    try {
        simdjson::padded_string_view json(rec.payload.data(), rec.payload.size(),
                                          rec.payload.size() + kPayloadPadding);
        od::document doc = impl_->parser.iterate(json);
        std::string_view channel = doc["channel"].get_string();
        if (channel == "l2") {
            od::object data = doc["data"].get_object();
            // {"s": snapshot} or {"c": compressed diff}
            for (auto field : data) {
                std::string_view key = field.unescaped_key();
                if (key == "s") {
                    impl_->snapshot(rec, field.value().get_object(), sink);
                } else if (key == "c") {
                    impl_->diff(rec, field.value().get_string(), sink);
                }
            }
        } else if (channel == "trades") {
            impl_->trades(rec, doc["data"].get_array(), sink);
        }
        // subscriptionResponse, pong, ...: no market state.
        // l2Book is deliberately not handled: its snapshots would overwrite the
        // ladder that l2 diffs are applied to.
    } catch (const simdjson::simdjson_error& e) {
        sink.on_decode_error({rec.t, rec.conn, e.what()});
    } catch (const BadField& e) {
        sink.on_decode_error({rec.t, rec.conn, e.what});
    }
}

}  // namespace babo
