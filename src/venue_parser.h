#pragma once

// Base for venue parsers (CRTP). A venue parser turns one raw ws_in message
// into common events (events.h). What is shared lives here: handing the
// events to the sink, statically. What is venue-specific lives in the derived
// class, which only has to provide
//
//     const ParsedEvents& parse_message(const Record& rec);
//
//     class HlParser : public VenueParser<HlParser> { ... };   // Hyperliquid
//     class PmParser : public VenueParser<PmParser> { ... };   // e.g. Polymarket, later
//
// The decoder calls parser.parse(rec, sink): the base calls the derived
// class's parse_message() and then the sink, all resolved at compile time
// (no virtual calls).

#include "events.h"
#include "record.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace babo {

// What one message produced, in the order it happened. Reused between
// messages (no allocation once warmed up). Views inside are valid until the
// parser's next parse_message() call.
//
// All or nothing: if anything in a message is malformed, the parser delivers
// none of its events, only the error (and, if the message carried book data,
// book_invalid for the affected books, since a change was missed).
struct ParsedEvents {
    static constexpr size_t kMaxInvalid = 64;
    static constexpr size_t kMaxNotices = 64;
    enum class Kind : uint8_t { Book, Delta, Invalid, Trade, Top, Error, Notice };
    std::vector<std::pair<Kind, uint32_t>> seq;  // events in order; the index is into `trades` / `invalids`
    BookSnapshot book{};
    BookDelta delta{};
    std::vector<BookInvalid> invalids;
    DecodeError error{};
    std::vector<Trade> trades;
    BookTop top{};  // at most one per message
    std::vector<SchemaNotice> notices;  // views point into the parser's own storage
    std::string delta_coin;                                  // owns the coin name delta.coin points at
    std::array<std::array<char, 32>, kMaxInvalid> invalid_coins{};  // own the names invalids[i].coin point at
    bool book_seen = false;                                  // a message carries at most one snapshot/diff

    ParsedEvents() {
        seq.reserve(1024);
        trades.reserve(1024);
        invalids.reserve(kMaxInvalid);
        notices.reserve(kMaxNotices);
    }

    void clear() {
        seq.clear();
        trades.clear();
        invalids.clear();
        notices.clear();
        book_seen = false;
    }

    // After a malformed message: drop its events but keep its schema notices
    // (they usually explain the error).
    void clear_keep_notices() {
        seq.clear();
        trades.clear();
        invalids.clear();
        book_seen = false;
        for (uint32_t i = 0; i < notices.size(); ++i) seq.push_back({Kind::Notice, i});
    }

    void add_notice(const SchemaNotice& n) {
        if (notices.size() == kMaxNotices) return;
        seq.push_back({Kind::Notice, uint32_t(notices.size())});
        notices.push_back(n);
    }

    void add_invalid(int64_t t, uint16_t conn, Venue venue, std::string_view coin, std::string_view reason) {
        if (invalids.size() == kMaxInvalid) return;  // more books than that on one connection: not a case we have
        auto& buf = invalid_coins[invalids.size()];
        const size_t n = std::min(coin.size(), buf.size());
        std::copy_n(coin.data(), n, buf.begin());
        seq.push_back({Kind::Invalid, uint32_t(invalids.size())});
        invalids.push_back({t, conn, venue, std::string_view(buf.data(), n), reason});
    }
};

template <typename Derived>
class VenueParser {
public:
    template <EventSink Sink>
    void parse(const Record& rec, Sink& sink) {
        const ParsedEvents& p = static_cast<Derived&>(*this).parse_message(rec);
        for (const auto& [kind, index] : p.seq) {
            switch (kind) {
            case ParsedEvents::Kind::Book: sink.on_book(p.book); break;
            case ParsedEvents::Kind::Delta: sink.on_book_delta(p.delta); break;
            case ParsedEvents::Kind::Invalid: sink.on_book_invalid(p.invalids[index]); break;
            case ParsedEvents::Kind::Trade: sink.on_trade(p.trades[index]); break;
            case ParsedEvents::Kind::Top: sink.on_bbo(p.top); break;
            case ParsedEvents::Kind::Error: sink.on_decode_error(p.error); break;
            case ParsedEvents::Kind::Notice: sink.on_schema_notice(p.notices[index]); break;
            }
        }
    }

protected:
    VenueParser() = default;  // only as a base
};

}  // namespace babo
