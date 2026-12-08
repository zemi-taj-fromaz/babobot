#pragma once

// Common, venue-independent events. Each venue's parser turns its raw
// messages into these; the state machine only ever sees these types and
// never knows which wire format they came from.
//
// String views and spans inside an event are only valid during the
// EventSink call that receives it.

#include "fixed_point.h"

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

struct DecodeError {
    int64_t t;
    uint16_t conn;
    std::string_view what;
};

class EventSink {
public:
    virtual ~EventSink() = default;
    virtual void on_conn(const ConnEvent& e) = 0;
    virtual void on_book(const BookSnapshot& e) = 0;
    virtual void on_book_delta(const BookDelta& e) = 0;
    virtual void on_book_invalid(const BookInvalid& e) = 0;
    virtual void on_trade(const Trade& e) = 0;
    virtual void on_decode_error(const DecodeError& e) = 0;
};

}  // namespace babo
