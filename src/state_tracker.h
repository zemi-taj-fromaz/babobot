#pragma once

// State machine 1 of 3 (yenwod step 11): the state tracker.
//
// The only part that reads records. It keeps an accurate picture of the world
// and makes no decisions:
//   - order books and connection states (from market data)
//   - our orders and their status, including PENDING ones: decided but not yet
//     in the log (Requested, CancelRequested), and sent but not yet acked
//   - position and cash (from fills; in paper mode the fills are simulated)
//   - the session configuration (policy, parameters) from session_start
//
//   records -> [StateTracker] -> state -> [Strategy] -> wanted orders
//                                     \                      |
//                                      `-> [OrderManager] <--'  -> actions
//
// Determinism rules (needed for replay):
//   - "now" is the timestamp of the record being processed, never the clock
//   - no randomness, no unordered containers (iteration order must be fixed)
//   - prices are exact integers (fixed_point.h), never double
//   - configuration comes from the session_start record, not the command line

#include "action.h"
#include "decoder.h"
#include "events.h"
#include "record.h"
#include "ring.h"
#include "strategy.h"
#include "text_buf.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace babo {

enum class Policy : uint8_t {
    None,     // only track state, never act
    DryOnce,  // step 4 plumbing test: place one far-away order, then cancel it (nothing is sent)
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
inline bool is_terminal(OrderStatus s) {
    return s == OrderStatus::Filled || s == OrderStatus::Cancelled || s == OrderStatus::Rejected;
}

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

// One side of a book: price levels in a fixed, sorted array (contiguous
// memory), best first. Setting or removing a level shifts a few entries; it
// never allocates, and a whole side sits in a few cache lines. Hyperliquid
// sends at most 20 levels per side; kCap leaves room.
struct Level {
    Px px = 0;
    Qty sz = 0;
    uint32_t orders = 0;  // 0 = unknown (diffs don't carry order counts)
};

template <bool Descending>  // bids: highest first; asks: lowest first
class BookSide {
public:
    static constexpr size_t kCap = 64;

    void clear() { n_ = 0; }
    bool empty() const { return n_ == 0; }
    size_t size() const { return n_; }
    const Level& best() const { return levels_[0]; }
    const Level* begin() const { return levels_.data(); }
    const Level* end() const { return levels_.data() + n_; }

    // Inserts the level or updates its size. False if the side is full.
    bool set(Px px, Qty sz, uint32_t orders) {
        const size_t i = position(px);
        if (i < n_ && levels_[i].px == px) {
            levels_[i].sz = sz;
            levels_[i].orders = orders;
            return true;
        }
        if (n_ == kCap) return false;
        std::memmove(&levels_[i + 1], &levels_[i], (n_ - i) * sizeof(Level));
        levels_[i] = Level{px, sz, orders};
        ++n_;
        return true;
    }

    // Removes the level at `px`. False if there is none.
    bool erase(Px px) {
        const size_t i = position(px);
        if (i == n_ || levels_[i].px != px) return false;
        std::memmove(&levels_[i], &levels_[i + 1], (n_ - i - 1) * sizeof(Level));
        --n_;
        return true;
    }

private:
    static bool better(Px a, Px b) { return Descending ? a > b : a < b; }
    // First position whose price is not better than px (a linear scan: at
    // most a few dozen entries, all in cache).
    size_t position(Px px) const {
        size_t i = 0;
        while (i < n_ && better(levels_[i].px, px)) ++i;
        return i;
    }

    std::array<Level, kCap> levels_{};
    size_t n_ = 0;
};

// Top of book from the venue's bbo stream (separate from the l2 ladder: it
// arrives more often, so it can be ahead of the ladder's best levels).
struct Top {
    bool valid = false;  // false until the first bbo, and after a disconnect
    bool has_bid = false, has_ask = false;
    Px bid_px = 0, ask_px = 0;
    Qty bid_sz = 0, ask_sz = 0;
    int64_t exch_time_ms = 0;
    int64_t local_t = 0;  // when it arrived
};

struct Book {
    Top top;               // from the bbo stream
    BookSide<true> bids;   // best (highest) bid first
    BookSide<false> asks;  // best (lowest) ask first
    int64_t exch_time_ms = 0;
    bool valid = false;  // false until a snapshot arrives, after a disconnect or a bad diff
    Px last_trade_px = 0;

    bool usable() const { return valid && !bids.empty() && !asks.empty(); }
    Px best_bid() const { return bids.best().px; }
    Px best_ask() const { return asks.best().px; }
    Px mid() const { return best_bid() / 2 + best_ask() / 2; }
};
using BookKey = std::pair<Venue, std::string>;

struct ConnInfo {
    Venue venue = Venue::Unknown;
    ConnStatus status = ConnStatus::Connecting;
};

struct SessionConfig {
    Policy policy = Policy::None;
    Venue venue = Venue::Unknown;  // market making venue
    std::string mm_coin;
    MmParams mm;
};

class StateTracker {
public:
    explicit StateTracker(std::FILE* out);

    // Applies one record.
    void update(const Record& rec);

    // Our own decisions are state too: the order manager's actions are
    // recorded here at once (Requested / CancelRequested), before they reach
    // the log. Returns the action to send.
    Action record_place(Venue venue, std::string_view coin, Side side, Px px, Qty sz);
    Action record_cancel(const Cloid& cloid);

    // Read-only view for the strategy and the order manager.
    int64_t now() const { return now_; }
    const SessionConfig& config() const { return cfg_; }
    const std::map<BookKey, Book>& books() const { return books_; }
    const Book* book(Venue v, const std::string& coin) const;
    const std::vector<Order>& orders() const { return orders_; }
    Qty inventory() const { return inventory_; }
    // false: nothing goes to an exchange, so no ack will ever come and a Sent
    // order counts as resting (dry-once).
    bool acks_expected() const { return cfg_.policy != Policy::DryOnce; }

    // Trading halted: the venue's messages no longer match what the parser
    // was written for (unknown field or channel, a decode error). The state
    // machine then wants no orders at all, so the order manager cancels every
    // resting order and places nothing. Stays halted until a restart.
    bool halted() const { return halted_; }

    // Fingerprint of the entire state (books, connections, orders, position).
    uint64_t digest() const;

    // Market data, called by the decoder (statically: StateTracker satisfies
    // the EventSink concept). Public only so the concept can see them; only
    // the decoder calls them.
    void on_conn(const ConnEvent& e);
    void on_book(const BookSnapshot& e);
    void on_book_delta(const BookDelta& e);
    void on_book_invalid(const BookInvalid& e);
    void on_trade(const Trade& e);
    void on_bbo(const BookTop& e);
    void on_decode_error(const DecodeError& e);
    void on_schema_notice(const SchemaNotice& n);

private:
    void halt(std::string_view reason);

    // Our own records
    void on_session_start(std::string_view payload);
    void on_action_logged(std::string_view payload);
    void on_session_end();

    // Paper mode: simulated exchange responses
    void paper_fill(const Trade& t);
    TextBuf<96> pnl_text() const;

    Order* find_order(const Cloid& cloid);
    void print_top(std::string_view coin, const Book& b);

    std::FILE* out_;
    Decoder decoder_;
    int64_t now_ = 0;
    SessionConfig cfg_;
    bool halted_ = false;
    uint64_t session_id_ = 0;  // cloid high half: t of the session_start record
    uint64_t next_cloid_ = 1;

    std::map<uint16_t, ConnInfo> conns_;
    std::map<BookKey, Book> books_;

    // Our orders, in the order they were decided. Small, iterated often:
    // a vector is deterministic and cache-friendly; lookup is a linear scan.
    std::vector<Order> orders_;   // capacity reserved up front, so push_back doesn't allocate
    // Decided, waiting for their action_out record (FIFO). A fixed ring: no
    // allocation per decision. Its size is the number of decisions in flight
    // at once (normally a handful); running full means the networking thread
    // has stopped logging actions.
    Ring<Action> unconfirmed_{kMaxUnconfirmed};
    static constexpr size_t kMaxUnconfirmed = 4096;
    static constexpr size_t kOrdersReserve = 256;

    // Position and cash in the market-made coin, from (paper) fills.
    Qty inventory_ = 0;
    int64_t cash_ = 0;  // quote currency, fixed point: + when we sell, - when we buy
    uint64_t fills_ = 0;
};

}  // namespace babo
