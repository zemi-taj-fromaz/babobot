#include "hl_parser.h"

#include "json_scan.h"

#include <openssl/evp.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace babo {

namespace {

constexpr size_t kMaxLevels = 20;                   // per side, Hyperliquid's book depth (diffs beyond it: invalid)
constexpr size_t kLadderCap = 64;                   // fixed room per side in a ladder
constexpr size_t kMaxCoin = 31;                     // longest coin name we keep for a ladder
constexpr size_t kMaxInflated = 16u * 1024 * 1024;  // sanity limit for one diff

Px decimal(JsonCursor& c) {
    Px v;
    if (!parse_fixed(c.string(), v)) throw ScanError{"bad decimal number"};
    return v;
}

// Prices of the current ladder for one (connection, coin): [0] bids
// best-first, [1] asks best-first. Needed to turn a diff's positions into
// prices. Fixed arrays: updating a ladder never allocates.
struct Ladder {
    uint16_t conn = 0;
    char coin[kMaxCoin + 1] = {};
    uint8_t coin_len = 0;
    std::array<std::array<Px, kLadderCap>, 2> px{};
    std::array<uint8_t, 2> n{};

    std::string_view coin_view() const { return std::string_view(coin, coin_len); }
};

}  // namespace

struct HlParser::Impl {
    ParsedEvents out;  // what the current message produced

    // Reused buffers: no allocation per message once warmed up.
    std::vector<BookLevel> bids, asks;
    std::vector<BookChange> changes, sets;
    std::array<std::array<bool, kLadderCap>, 2> removed{};
    std::vector<unsigned char> compressed;
    std::vector<char> inflated;
    z_stream zs{};

    // A handful of entries (one per coin per connection): a linear search is
    // fast and needs no allocation; entries are added only on a snapshot.
    std::vector<Ladder> ladders;

    Impl() {
        if (inflateInit2(&zs, -15) != Z_OK) throw std::runtime_error("inflateInit2 failed");  // raw deflate
        bids.reserve(kLadderCap);
        asks.reserve(kLadderCap);
        changes.reserve(4 * kLadderCap);
        sets.reserve(4 * kLadderCap);
        compressed.reserve(64 * 1024);
        inflated.resize(64 * 1024);
        ladders.reserve(64);
    }
    ~Impl() { inflateEnd(&zs); }

    Ladder* find_ladder(uint16_t conn, std::string_view coin) {
        for (Ladder& l : ladders) {
            if (l.conn == conn && l.coin_view() == coin) return &l;
        }
        return nullptr;
    }

    void begin_book() {
        if (out.book_seen) throw ScanError{"more than one l2 snapshot/diff in a message"};
        out.book_seen = true;
    }

    // ---- schema monitoring ----------------------------------------------
    // Anything the parser was not written for is reported as a SchemaNotice,
    // once per distinct (where, detail) pair per run. The names are copied
    // here, so the notices stay valid however the message buffer changes.
    struct Seen {
        char where[24];
        char detail[48];
        uint8_t where_len, detail_len;
    };
    std::array<Seen, ParsedEvents::kMaxNotices> seen{};
    size_t seen_n = 0;

    void note(const Record& rec, std::string_view where, std::string_view detail, bool breaking) {
        for (size_t i = 0; i < seen_n; ++i) {
            if (std::string_view(seen[i].where, seen[i].where_len) == where &&
                std::string_view(seen[i].detail, seen[i].detail_len) == detail) {
                return;  // already reported
            }
        }
        if (seen_n == seen.size()) return;
        Seen& e = seen[seen_n++];
        e.where_len = uint8_t(std::min(where.size(), sizeof e.where));
        e.detail_len = uint8_t(std::min(detail.size(), sizeof e.detail));
        std::memcpy(e.where, where.data(), e.where_len);
        std::memcpy(e.detail, detail.data(), e.detail_len);
        out.add_notice({rec.t, rec.conn, Venue::Hyperliquid, std::string_view(e.where, e.where_len),
                        std::string_view(e.detail, e.detail_len), breaking});
    }
    // A field the parser doesn't know, in an object it does know.
    void unknown_field(const Record& rec, JsonCursor& c, std::string_view where, std::string_view key) {
        note(rec, where, key, /*breaking=*/true);
        c.skip_value();
    }

    // The coin of the book data in the current message, once known (for
    // invalidating the right book if the message turns out malformed).
    std::string_view book_coin;
    bool book_coin_known = false;

    void emit_invalid(const Record& rec, std::string_view coin, std::string_view reason) {
        out.add_invalid(rec.t, rec.conn, Venue::Hyperliquid, coin, reason);
    }

    // A malformed message that carried book data: a change was missed, so the
    // affected books can't be trusted until the next snapshot.
    void invalidate_after_error(const Record& rec) {
        constexpr std::string_view reason = "malformed l2 message";
        for (size_t i = 0; i < ladders.size();) {
            const bool hit = ladders[i].conn == rec.conn && (!book_coin_known || ladders[i].coin_view() == book_coin);
            if (!hit) {
                ++i;
                continue;
            }
            emit_invalid(rec, ladders[i].coin_view(), reason);
            ladders.erase(ladders.begin() + std::ptrdiff_t(i));
        }
        if (book_coin_known && !find_ladder(rec.conn, book_coin)) {
            // No ladder (yet) for that coin: still tell the tracker, so a book it may hold is invalidated.
            bool reported = false;
            for (const auto& inv : out.invalids) reported = reported || inv.coin == book_coin;
            if (!reported) emit_invalid(rec, book_coin, reason);
        }
    }

    // ---- the outer message: {"channel": ..., "data": ...} ------------------
    void message(const Record& rec) {
        JsonCursor c(rec.payload);
        std::string_view channel;
        bool have_channel = false;
        bool data_deferred = false;  // "data" came before "channel" (never seen in practice)
        c.object([&](std::string_view key) {
            if (key == "channel") {
                channel = c.string();
                have_channel = true;
            } else if (key == "data") {
                if (have_channel) {
                    data(rec, channel, c);
                } else {
                    data_deferred = true;
                    c.skip_value();
                }
            } else {
                unknown_field(rec, c, "message", key);
            }
        });
        c.finish();
        if (!have_channel) throw ScanError{"message without a channel"};
        if (data_deferred) {
            // Rare path: read "data" again now that the channel is known.
            JsonCursor again(rec.payload);
            again.object([&](std::string_view key) {
                if (key == "data") {
                    data(rec, channel, again);
                } else {
                    again.skip_value();
                }
            });
        }
    }

    void data(const Record& rec, std::string_view channel, JsonCursor& c) {
        if (channel == "l2") {
            c.object([&](std::string_view key) {
                if (key == "s") {
                    snapshot(rec, c);
                } else if (key == "c") {
                    // base64(raw deflate(diff JSON)): the usual form
                    JsonCursor inner(decompress(c.string()));
                    diff(rec, inner);
                    inner.finish();
                } else if (key == "u") {
                    // The same diff uncompressed. Seen when compression wouldn't
                    // make it smaller (1 in ~1,900 diffs, a 2-level diff).
                    diff(rec, c);
                } else {
                    unknown_field(rec, c, "l2 data", key);
                }
            });
        } else if (channel == "trades") {
            trades(rec, c);
        } else if (channel == "bbo") {
            bbo(rec, c);
        } else if (channel == "subscriptionResponse" || channel == "pong") {
            c.skip_value();  // expected, no market state
        } else {
            note(rec, "channel", channel, /*breaking=*/true);  // e.g. "error" from the exchange
            c.skip_value();
        }
    }

    // ---- l2 {"s": {"coin", "time", "levels": [[bids], [asks]]}} -------------
    void snapshot(const Record& rec, JsonCursor& c) {
        begin_book();
        std::string_view coin;
        int64_t exch_time = 0;
        bool have_coin = false, have_time = false, have_levels = false;
        bids.clear();
        asks.clear();
        c.object([&](std::string_view key) {
            if (key == "coin") {
                coin = c.string();
                have_coin = true;
                book_coin = coin;
                book_coin_known = true;
            } else if (key == "time") {
                exch_time = c.int64();
                have_time = true;
            } else if (key == "levels") {
                have_levels = true;
                c.array([&](size_t side) {
                    if (side > 1) throw ScanError{"book has more than two sides"};
                    std::vector<BookLevel>& dst = side == 0 ? bids : asks;
                    c.array([&](size_t) {
                        BookLevel l{};
                        bool have_px = false, have_sz = false, have_n = false;
                        c.object([&](std::string_view k) {
                            if (k == "px") {
                                l.px = decimal(c);
                                have_px = true;
                            } else if (k == "sz") {
                                l.sz = decimal(c);
                                have_sz = true;
                            } else if (k == "n") {
                                l.orders = uint32_t(c.uint64());
                                have_n = true;
                            } else {
                                unknown_field(rec, c, "l2 snapshot level", k);
                            }
                        });
                        if (!have_px || !have_sz || !have_n) throw ScanError{"book level without px, sz or n"};
                        if (dst.size() == kLadderCap) throw ScanError{"book side too deep"};
                        dst.push_back(l);
                    });
                });
            } else {
                unknown_field(rec, c, "l2 snapshot", key);
            }
        });
        if (!have_coin || !have_time || !have_levels) throw ScanError{"snapshot without coin, time or levels"};
        if (coin.size() > kMaxCoin) throw ScanError{"coin name too long"};

        Ladder* lad = find_ladder(rec.conn, coin);
        if (!lad) {
            lad = &ladders.emplace_back();  // first snapshot for this coin on this connection
            lad->conn = rec.conn;
            std::memcpy(lad->coin, coin.data(), coin.size());
            lad->coin_len = uint8_t(coin.size());
        }
        lad->n[0] = uint8_t(bids.size());
        lad->n[1] = uint8_t(asks.size());
        for (size_t i = 0; i < bids.size(); ++i) lad->px[0][i] = bids[i].px;
        for (size_t i = 0; i < asks.size(); ++i) lad->px[1][i] = asks[i].px;

        out.book = {rec.t, rec.conn, Venue::Hyperliquid, coin, exch_time, bids, asks};
        out.seq.push_back({ParsedEvents::Kind::Book, 0});
    }

    // ---- l2 {"c": base64(raw deflate(JSON))} --------------------------------
    // Reads one diff object at the cursor (either the decompressed document
    // or the "u" value inside the message).
    void diff(const Record& rec, JsonCursor& c) {
        begin_book();

        // Read everything first (keys may come in any order), apply after.
        std::string_view coin;
        int64_t exch_time = 0;
        bool have_coin = false, have_time = false, have_sets = false, have_removed = false;
        std::array<std::array<uint32_t, kLadderCap>, 2> remove_idx;
        std::array<size_t, 2> remove_n{0, 0};
        sets.clear();
        c.object([&](std::string_view key) {
            if (key == "c") {
                coin = c.string();
                have_coin = true;
                book_coin = coin;
                book_coin_known = true;
            } else if (key == "t") {
                exch_time = c.int64();
                have_time = true;
            } else if (key == "l") {
                have_sets = true;
                c.array([&](size_t side) {
                    if (side > 1) throw ScanError{"diff has more than two sides"};
                    c.array([&](size_t) {
                        BookChange ch{side == 0 ? Side::Buy : Side::Sell, 0, 0};
                        bool have_p = false, have_s = false;
                        c.object([&](std::string_view k) {
                            if (k == "p") {
                                ch.px = decimal(c);
                                have_p = true;
                            } else if (k == "s") {
                                ch.sz = decimal(c);
                                have_s = true;
                            } else {
                                unknown_field(rec, c, "l2 diff level", k);
                            }
                        });
                        if (!have_p || !have_s) throw ScanError{"diff level without p or s"};
                        if (sets.size() == sets.capacity()) throw ScanError{"diff sets too many levels"};
                        sets.push_back(ch);
                    });
                });
            } else if (key == "r") {
                have_removed = true;
                c.array([&](size_t side) {
                    if (side > 1) throw ScanError{"diff has more than two sides"};
                    c.array([&](size_t) {
                        if (remove_n[side] == kLadderCap) throw ScanError{"diff removes too many levels"};
                        const uint64_t idx = c.uint64();
                        remove_idx[side][remove_n[side]++] = idx > 0xffffffffu ? 0xffffffffu : uint32_t(idx);
                    });
                });
            } else {
                unknown_field(rec, c, "l2 diff", key);
            }
        });
        if (!have_coin || !have_time || !have_sets || !have_removed) throw ScanError{"diff without c, t, l or r"};

        Ladder* lad = find_ladder(rec.conn, coin);
        if (!lad) {
            emit_invalid(rec, coin, "diff before any snapshot");
            return;
        }

        // "r": positions to remove, per side.
        for (int s = 0; s < 2; ++s) {
            std::fill_n(removed[s].begin(), lad->n[s], false);
            for (size_t k = 0; k < remove_n[s]; ++k) {
                if (remove_idx[s][k] >= lad->n[s]) {
                    invalidate(rec, lad, "diff removes a position we don't have");
                    return;
                }
                removed[s][remove_idx[s][k]] = true;
            }
        }

        // Removals first (every removed price that isn't set again), then the sets.
        changes.clear();
        for (int s = 0; s < 2; ++s) {
            const Side book_side = s == 0 ? Side::Buy : Side::Sell;
            std::array<Px, kLadderCap> next;
            size_t n = 0;
            for (size_t i = 0; i < lad->n[s]; ++i) {
                const Px px = lad->px[s][i];
                if (!removed[s][i]) {
                    next[n++] = px;
                    continue;
                }
                const bool set_again = std::any_of(sets.begin(), sets.end(),
                                                   [&](const BookChange& ch) { return ch.side == book_side && ch.px == px; });
                if (!set_again) changes.push_back({book_side, px, 0});
            }
            for (const auto& ch : sets) {
                if (ch.side != book_side || std::find(next.begin(), next.begin() + n, ch.px) != next.begin() + n) {
                    continue;
                }
                if (n == kLadderCap) {
                    invalidate(rec, lad, "diff leaves more than 20 levels");
                    return;
                }
                next[n++] = ch.px;
            }
            if (s == 0) {
                std::sort(next.begin(), next.begin() + n, std::greater<>());  // bids: best = highest
            } else {
                std::sort(next.begin(), next.begin() + n);  // asks: best = lowest
            }
            if (n > kMaxLevels) {
                invalidate(rec, lad, "diff leaves more than 20 levels");
                return;
            }
            std::copy_n(next.begin(), n, lad->px[s].begin());
            lad->n[s] = uint8_t(n);
        }
        changes.insert(changes.end(), sets.begin(), sets.end());

        out.delta_coin.assign(coin.data(), coin.size());
        out.delta = {rec.t, rec.conn, Venue::Hyperliquid, out.delta_coin, exch_time, changes};
        out.seq.push_back({ParsedEvents::Kind::Delta, 0});
    }

    void invalidate(const Record& rec, Ladder* lad, std::string_view reason) {
        char coin[kMaxCoin + 1];
        const size_t len = lad->coin_len;
        std::memcpy(coin, lad->coin, len);
        ladders.erase(ladders.begin() + (lad - ladders.data()));  // ignore further diffs until a new snapshot
        emit_invalid(rec, std::string_view(coin, len), reason);
    }

    // base64 -> raw deflate -> JSON text in `inflated` (reused buffers).
    std::string_view decompress(std::string_view b64) {
        const size_t need = b64.size() / 4 * 3 + 3;
        if (compressed.size() < need) compressed.resize(need);  // grows to the largest diff seen, then stays
        int n = EVP_DecodeBlock(compressed.data(), reinterpret_cast<const unsigned char*>(b64.data()),
                                int(b64.size()));
        if (n < 0) throw ScanError{"bad base64 in l2 diff"};
        // EVP_DecodeBlock counts '=' padding as decoded zero bytes; drop them.
        if (!b64.empty() && b64.back() == '=') --n;
        if (b64.size() > 1 && b64[b64.size() - 2] == '=') --n;

        inflateReset(&zs);
        zs.next_in = compressed.data();
        zs.avail_in = uInt(n);
        size_t used = 0;
        for (;;) {
            if (inflated.size() == used) {
                if (inflated.size() >= kMaxInflated) throw ScanError{"l2 diff too large"};
                inflated.resize(inflated.size() * 2);  // only for a diff larger than any before
            }
            zs.next_out = reinterpret_cast<Bytef*>(inflated.data() + used);
            zs.avail_out = uInt(inflated.size() - used);
            const int ret = inflate(&zs, Z_NO_FLUSH);
            used = inflated.size() - zs.avail_out;
            if (ret == Z_STREAM_END) break;
            if (ret == Z_OK && zs.avail_out == 0) continue;  // need more room
            throw ScanError{"corrupt deflate data in l2 diff"};
        }
        return std::string_view(inflated.data(), used);
    }

    // ---- trades: [{"coin","side","px","sz","time","tid",...}, ...] ---------
    // Fast path: the exact layout Hyperliquid sends today,
    //   {"coin":"…","side":"…","px":"…","sz":"…","time":N,"hash":"…","tid":N,"users":[…]}
    // matched byte for byte with no key reading. Returns false (having
    // consumed nothing that matters) if anything differs; the caller then
    // seeks back and uses the general path.
    bool trade_fast(JsonCursor& c, Trade& t) {
        Px px, sz;
        if (!c.literal_if(R"({"coin":")")) return false;
        t.coin = c.string_rest();
        if (!c.literal_if(R"(,"side":")")) return false;
        const std::string_view side = c.string_rest();
        if (side == "B") {
            t.aggressor = Side::Buy;
        } else if (side == "A") {
            t.aggressor = Side::Sell;
        } else {
            return false;  // the general path reports it
        }
        if (!c.literal_if(R"(,"px":")") || !parse_fixed(c.string_rest(), px)) return false;
        if (!c.literal_if(R"(,"sz":")") || !parse_fixed(c.string_rest(), sz)) return false;
        if (!c.literal_if(R"(,"time":)")) return false;
        t.exch_time_ms = c.int64();
        if (!c.literal_if(R"(,"hash":)")) return false;
        c.skip_value();
        if (!c.literal_if(R"(,"tid":)")) return false;
        t.trade_id = int64_t(c.uint64());
        if (!c.literal_if(R"(,"users":)")) return false;
        c.skip_value();
        if (!c.literal_if("}")) return false;
        t.px = px;
        t.sz = sz;
        return true;
    }

    // ---- bbo ----------------------------------------------------------------
    // Fast path: the exact layout Hyperliquid sends,
    //   {"coin":"BTC","time":1797080741652,"bbo":[{"px":"..","sz":"..","n":22},{...}]}
    // matched byte for byte (no key lookups, no whitespace handling). Anything
    // else (other order, a null side, extra fields) goes to the general path.
    static bool level_fast(JsonCursor& c, Px& px, Qty& sz, uint32_t& n) {
        if (!c.literal_if(R"({"px":")") || !parse_fixed(c.string_rest(), px)) return false;
        if (!c.literal_if(R"(,"sz":")") || !parse_fixed(c.string_rest(), sz)) return false;
        if (!c.literal_if(R"(,"n":)")) return false;
        n = uint32_t(c.uint64());
        return c.literal_if("}");
    }
    bool bbo_fast(JsonCursor& c, BookTop& b) {
        if (!c.literal_if(R"({"coin":")")) return false;
        b.coin = c.string_rest();
        if (!c.literal_if(R"(,"time":)")) return false;
        b.exch_time_ms = c.int64();
        if (!c.literal_if(R"(,"bbo":[)")) return false;
        if (!level_fast(c, b.bid_px, b.bid_sz, b.bid_orders)) return false;
        if (!c.literal_if(",")) return false;
        if (!level_fast(c, b.ask_px, b.ask_sz, b.ask_orders)) return false;
        if (!c.literal_if("]}")) return false;
        b.has_bid = b.has_ask = true;
        return true;
    }

    void bbo(const Record& rec, JsonCursor& c) {
        BookTop& b = out.top;
        b = BookTop{};
        b.t = rec.t;
        b.conn = rec.conn;
        b.venue = Venue::Hyperliquid;
        const char* start = c.pos();
        bool fast = false;
        try {
            fast = bbo_fast(c, b);
        } catch (const ScanError&) {
            fast = false;  // the general path decides and reports
        }
        if (!fast) {
            c.seek(start);
            const size_t notices_before = out.notices.size();
            bool layout_known = true;  // false when a side is null (allowed, documented)
            b = BookTop{};
            b.t = rec.t;
            b.conn = rec.conn;
            b.venue = Venue::Hyperliquid;
            unsigned have = 0;
            c.object([&](std::string_view key) {
                if (key == "coin") {
                    b.coin = c.string();
                    have |= 1;
                } else if (key == "time") {
                    b.exch_time_ms = c.int64();
                    have |= 2;
                } else if (key == "bbo") {
                    size_t sides = 0;
                    c.array([&](size_t i) {
                        if (i > 1) throw ScanError{"bbo with more than two sides"};
                        ++sides;
                        if (c.null_if()) {
                            layout_known = false;
                            return;  // that side of the book is empty
                        }
                        Px px = 0;
                        Qty sz = 0;
                        uint32_t n = 0;
                        unsigned got = 0;
                        c.object([&](std::string_view k) {
                            if (k == "px") {
                                px = decimal(c);
                                got |= 1;
                            } else if (k == "sz") {
                                sz = decimal(c);
                                got |= 2;
                            } else if (k == "n") {
                                n = uint32_t(c.uint64());
                                got |= 4;
                            } else {
                                unknown_field(rec, c, "bbo level", k);
                            }
                        });
                        if (got != 7) throw ScanError{"bbo level without px, sz or n"};
                        (i == 0 ? b.has_bid : b.has_ask) = true;
                        (i == 0 ? b.bid_px : b.ask_px) = px;
                        (i == 0 ? b.bid_sz : b.ask_sz) = sz;
                        (i == 0 ? b.bid_orders : b.ask_orders) = n;
                    });
                    if (sides != 2) throw ScanError{"bbo without two sides"};
                    have |= 4;
                } else {
                    unknown_field(rec, c, "bbo", key);
                }
            });
            if (have != 7) throw ScanError{"bbo without coin, time or bbo"};
            if (layout_known && out.notices.size() == notices_before) {
                note(rec, "bbo", "field order differs from the expected layout", /*breaking=*/false);
            }
        }
        if (b.has_bid && b.has_ask && b.bid_px >= b.ask_px) throw ScanError{"bbo crossed: bid >= ask"};
        out.seq.push_back({ParsedEvents::Kind::Top, 0});
    }

    void trades(const Record& rec, JsonCursor& c) {
        c.array([&](size_t) {
            Trade t{};
            t.t = rec.t;
            t.conn = rec.conn;
            t.venue = Venue::Hyperliquid;
            const char* start = c.pos();
            bool fast = false;
            try {
                fast = trade_fast(c, t);
            } catch (const ScanError&) {
                fast = false;  // let the general path decide and report
            }
            if (fast) {
                out.seq.push_back({ParsedEvents::Kind::Trade, uint32_t(out.trades.size())});
                out.trades.push_back(t);
                return;
            }
            c.seek(start);
            const size_t notices_before = out.notices.size();
            t = Trade{};
            t.t = rec.t;
            t.conn = rec.conn;
            t.venue = Venue::Hyperliquid;
            unsigned have = 0;
            c.object([&](std::string_view key) {
                if (key == "coin") {
                    t.coin = c.string();
                    have |= 1;
                } else if (key == "side") {
                    const std::string_view side = c.string();
                    if (side == "B") {
                        t.aggressor = Side::Buy;
                    } else if (side == "A") {
                        t.aggressor = Side::Sell;
                    } else {
                        throw ScanError{"unknown trade side"};
                    }
                    have |= 2;
                } else if (key == "px") {
                    t.px = decimal(c);
                    have |= 4;
                } else if (key == "sz") {
                    t.sz = decimal(c);
                    have |= 8;
                } else if (key == "time") {
                    t.exch_time_ms = c.int64();
                    have |= 16;
                } else if (key == "tid") {
                    t.trade_id = int64_t(c.uint64());
                    have |= 32;
                } else if (key == "hash" || key == "users") {
                    c.skip_value();  // known, not needed
                } else {
                    unknown_field(rec, c, "trade", key);
                }
            });
            if (have != 63) throw ScanError{"trade without coin, side, px, sz, time or tid"};
            if (out.notices.size() == notices_before) {
                // Every field known, only not in the expected order: read correctly, just slower.
                note(rec, "trade", "field order differs from the expected layout", /*breaking=*/false);
            }
            out.seq.push_back({ParsedEvents::Kind::Trade, uint32_t(out.trades.size())});
            out.trades.push_back(t);
        });
    }
};

HlParser::HlParser() : impl_(std::make_unique<Impl>()) {}
HlParser::~HlParser() = default;

void HlParser::drop_connection(uint16_t conn) {
    std::erase_if(impl_->ladders, [conn](const Ladder& l) { return l.conn == conn; });
}

const ParsedEvents& HlParser::parse_message(const Record& rec) {
    ParsedEvents& out = impl_->out;
    out.clear();
    impl_->book_coin_known = false;
    try {
        impl_->message(rec);
    } catch (const ScanError& e) {
        // All or nothing: drop whatever this message produced before the error
        // (its schema notices stay: they usually explain it).
        const bool had_book_data = out.book_seen;
        out.clear_keep_notices();
        if (had_book_data) impl_->invalidate_after_error(rec);
        out.error = {rec.t, rec.conn, e.what};
        out.seq.push_back({ParsedEvents::Kind::Error, 0});
    }
    return out;
}

}  // namespace babo
