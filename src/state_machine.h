#pragma once

// The state machine (yenwod steps 2-4): tracks the order books, connection
// states and our own orders, changes ONLY through update(record), and
// returns the actions it decides to take.
//
// Determinism rules (needed for replay, step 3):
//   - "now" is the timestamp of the record being processed, never the clock
//   - no randomness, no unordered containers (iteration order must be fixed)
//   - prices are exact integers (fixed_point.h), never double
//   - output and decisions depend only on the sequence of records
//   - configuration (policy) comes from the session_start record, so replay
//     automatically runs with the settings the live session used
//
// Our own actions: a decision is remembered at once as "Requested" (in memory
// only). The networking thread logs it later as an action_out record; when
// the state machine reads that record it becomes "Sent". Without the
// Requested state, the records processed in between would trigger the same
// decision again (duplicate orders), and how many records that is depends on
// thread timing.

#include "action.h"
#include "decoder.h"
#include "events.h"
#include "record.h"
#include "strategy.h"

#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace babo {

enum class Policy : uint8_t {
    None,     // only track state, never act
    DryOnce,  // step 4 plumbing test: place one far-away order, then cancel it (nothing is sent yet)
    PaperMm,  // step 10 market making, paper mode: nothing is sent; acks and fills are simulated
};
const char* policy_name(Policy p);
Policy policy_from_name(std::string_view name);

enum class OrderStatus : uint8_t {
    Requested,        // decided, not yet seen in the log
    Sent,             // our action_out record is in the log
    Live,             // resting in the book (paper: once its action_out is in the log)
    CancelRequested,  // cancel decided, not yet seen in the log
    CancelSent,       // cancel action_out is in the log
    Filled,           // fully filled
    Cancelled,        // cancel confirmed (paper: once its action_out is in the log)
    Rejected,         // (step 5)
};
const char* order_status_name(OrderStatus s);

struct Order {
    Cloid cloid;
    Venue venue = Venue::Unknown;
    std::string coin;
    Side side = Side::Buy;
    Px px = 0;
    Qty sz = 0;
    Qty filled = 0;
    OrderStatus status = OrderStatus::Requested;
    int64_t t_decided = 0;
    int64_t t_sent = 0;
    int64_t t_live = 0;  // paper fills only count trades the exchange made after this
};

class StateMachine : private EventSink {
public:
    explicit StateMachine(std::FILE* out);

    // Processes one record and returns the actions decided on it (often none).
    // The returned vector is valid until the next call.
    const std::vector<Action>& update(const Record& rec);

    int64_t now() const { return now_; }
    const std::vector<Order>& orders() const { return orders_; }

    // Fingerprint of the entire state (books, connections, orders). Printed
    // at session_end, so replay checks compare the whole state.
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

    // Market data (EventSink)
    void on_conn(const ConnEvent& e) override;
    void on_book(const BookSnapshot& e) override;
    void on_book_delta(const BookDelta& e) override;
    void on_book_invalid(const BookInvalid& e) override;
    void on_trade(const Trade& e) override;
    void on_decode_error(const DecodeError& e) override;

    // Our own records
    void on_session_start(std::string_view payload);
    void on_action_logged(std::string_view payload);

    // Decisions
    void decide();
    void decide_dry_once();
    void decide_paper_mm();
    void manage_side(Side side, const Quote& want, const Book& book);
    Order* active_order(Side side);
    void paper_fill(const Trade& t);
    std::string pnl_text() const;
    void place(Venue venue, std::string_view coin, Side side, Px px, Qty sz);
    void cancel(Order& o);
    Order* find_order(const Cloid& cloid);

    void print_top(std::string_view coin, const Book& b);

    std::FILE* out_;
    Decoder decoder_;
    int64_t now_ = 0;
    std::map<uint16_t, ConnInfo> conns_;
    std::map<BookKey, Book> books_;

    // Our orders, in the order they were decided. Small, iterated often:
    // a vector is deterministic and cache-friendly; lookup is a linear scan.
    std::vector<Order> orders_;
    std::deque<Action> unconfirmed_;  // decided, waiting for their action_out record (FIFO)
    std::vector<Action> decided_;     // returned by update()

    Policy policy_ = Policy::None;
    uint64_t session_id_ = 0;  // cloid high half: t of the session_start record
    uint64_t next_cloid_ = 1;
    bool dry_placed_ = false;

    // Market making (step 10), from session_start
    Venue mm_venue_ = Venue::Unknown;
    std::string mm_coin_;
    MmParams mm_;
    // Position and cash in the market-made coin, from (paper) fills.
    Qty inventory_ = 0;
    int64_t cash_ = 0;  // quote currency, fixed point: + when we sell, - when we buy
    uint64_t fills_ = 0;
};

}  // namespace babo
