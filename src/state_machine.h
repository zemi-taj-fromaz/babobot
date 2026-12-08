#pragma once

// The state machine (yenwod step 2): tracks the order books and connection
// states, and changes ONLY through update(record).
//
// Determinism rules (needed for replay, step 3):
//   - "now" is the timestamp of the record being processed, never the clock
//   - no randomness, no unordered containers (iteration order must be fixed)
//   - prices are exact integers (fixed_point.h), never double
//   - output depends only on the sequence of records

#include "decoder.h"
#include "events.h"
#include "log_reader.h"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <utility>

namespace babo {

class StateMachine : private EventSink {
public:
    explicit StateMachine(std::FILE* out);

    void update(const Record& rec);

    int64_t now() const { return now_; }

    // Fingerprint of the entire state (every level of every book, connection
    // states, last trades). Printed at session_end, so replay checks compare
    // the whole state, not just the top-of-book lines.
    uint64_t digest() const;

private:
    struct Level {
        Qty sz = 0;
        uint32_t orders = 0;  // 0 = unknown (diffs don't carry order counts)
    };
    struct Book {
        std::map<Px, Level, std::greater<>> bids;  // begin() = best (highest) bid
        std::map<Px, Level> asks;                  // begin() = best (lowest) ask
        int64_t exch_time_ms = 0;
        bool valid = false;  // false until a snapshot arrives, after a disconnect or a bad diff
        Px last_trade_px = 0;
    };
    struct ConnInfo {
        Venue venue = Venue::Unknown;
        ConnStatus status = ConnStatus::Connecting;
    };
    using BookKey = std::pair<Venue, std::string>;

    void on_conn(const ConnEvent& e) override;
    void on_book(const BookSnapshot& e) override;
    void on_book_delta(const BookDelta& e) override;
    void on_book_invalid(const BookInvalid& e) override;
    void on_trade(const Trade& e) override;
    void on_decode_error(const DecodeError& e) override;

    void print_top(std::string_view coin, const Book& b);

    std::FILE* out_;
    Decoder decoder_;
    int64_t now_ = 0;
    std::map<uint16_t, ConnInfo> conns_;
    std::map<BookKey, Book> books_;
};

}  // namespace babo
