#pragma once

// Common, venue-independent events. Each venue's parser turns its raw
// messages into these; the state machine only ever sees these types and
// never knows which wire format they came from.
//
// String views and spans inside an event are only valid during the sink
// call that receives it.

#include "fixed_point.h"

#include <concepts>
#include <cstdint>
#include <span>
#include <string_view>

namespace babo {

enum class Venue : uint8_t { Unknown = 0, Hyperliquid = 1 };

const char* venue_name(Venue v);
Venue venue_from_name(std::string_view name);

enum class Side : uint8_t { Buy, Sell };

enum class ConnStatus : uint8_t { Connecting, TcpOpen, TlsOpen, Open, Closed };

const char* conn_status_name(ConnStatus s);

struct ConnEvent {
    int64_t t;
    uint16_t conn;
    Venue venue;
    ConnStatus status;
    std::string_view detail;  // e.g. "reason=peer closed connection"
};

struct BookLevel {
    Px px;
    Qty sz;
    uint32_t orders;
};

// A full replacement of the visible book.
struct BookSnapshot {
    int64_t t;
    uint16_t conn;
    Venue venue;
    std::string_view coin;
    int64_t exch_time_ms;
    std::span<const BookLevel> bids;  // best (highest) first
    std::span<const BookLevel> asks;  // best (lowest) first
};

// One price level changed. sz == 0 means the level is gone.
struct BookChange {
    Side side;  // Buy = bid side, Sell = ask side
    Px px;
    Qty sz;
};

// Incremental update to the book of the last snapshot: venue-independent,
// keyed by price.
struct BookDelta {
    int64_t t;
    uint16_t conn;
    Venue venue;
    std::string_view coin;
    int64_t exch_time_ms;
    std::span<const BookChange> changes;  // removals first, then sets
};

// The venue feed for this book can no longer be trusted (e.g. a diff that
// doesn't fit the book we have). Stays invalid until the next snapshot.
struct BookInvalid {
    int64_t t;
    uint16_t conn;
    Venue venue;
    std::string_view coin;
    std::string_view reason;
};

struct Trade {
    int64_t t;
    uint16_t conn;
    Venue venue;
    std::string_view coin;
    Side aggressor;  // side of the taker
    Px px;
    Qty sz;
    int64_t exch_time_ms;
    int64_t trade_id;
};

// Best bid and offer (top of book), from its own stream: sent on each block
// in which it changed, more often than the l2 diffs (~2/s).
struct BookTop {
    int64_t t;
    uint16_t conn;
    Venue venue;
    std::string_view coin;
    int64_t exch_time_ms;
    bool has_bid, has_ask;  // a side can be empty (null)
    Px bid_px, ask_px;
    Qty bid_sz, ask_sz;
    uint32_t bid_orders, ask_orders;
};

struct DecodeError {
    int64_t t;
    uint16_t conn;
    std::string_view what;
};

// The venue's messages no longer match the schema the parser was written
// for: an unknown field or channel (breaking: trading halts, the parser needs
// a look), or only a different field order (not breaking: the message was
// still read correctly). Each distinct change is reported once per run.
struct SchemaNotice {
    int64_t t;
    uint16_t conn;
    Venue venue;
    std::string_view where;   // e.g. "trade", "l2 snapshot", "channel"
    std::string_view detail;  // e.g. the unknown field's name
    bool breaking;
};

// What a consumer of these events must provide. A compile-time contract (a
// C++20 concept), not a virtual interface: the decoder and the parsers are
// templates over the sink type, so every event is a direct call the compiler
// can inline (no vtable lookup per book update or trade).
template <typename S>
concept EventSink = requires(S& s, const ConnEvent& c, const BookSnapshot& b, const BookDelta& d,
                             const BookInvalid& i, const Trade& t, const BookTop& top, const DecodeError& e,
                             const SchemaNotice& n) {
    s.on_conn(c);
    s.on_book(b);
    s.on_book_delta(d);
    s.on_book_invalid(i);
    s.on_trade(t);
    s.on_bbo(top);
    s.on_decode_error(e);
    s.on_schema_notice(n);
};

}  // namespace babo
