#include "state_tracker.h"

#include "kv.h"

#include <algorithm>
#include <charconv>
#include <cinttypes>

namespace babo {

namespace {

// FNV-1a, 64-bit. Hand-written rather than std::hash, whose results are not
// guaranteed to match across compilers, platforms or library versions.
class Fnv1a {
public:
    void bytes(std::string_view s) {
        for (unsigned char c : s) {
            h_ ^= c;
            h_ *= 0x100000001b3ull;
        }
        u64(s.size());  // length too, so "ab"+"c" != "a"+"bc"
    }
    void u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) {  // fixed byte order, independent of the CPU
            h_ ^= (v >> (8 * i)) & 0xff;
            h_ *= 0x100000001b3ull;
        }
    }
    uint64_t value() const { return h_; }

private:
    uint64_t h_ = 0xcbf29ce484222325ull;
};

}  // namespace

const char* policy_name(Policy p) {
    switch (p) {
    case Policy::None: return "none";
    case Policy::DryOnce: return "dry-once";
    case Policy::PaperMm: return "paper-mm";
    }
    return "unknown";
}

Policy policy_from_name(std::string_view name) {
    if (name == "dry-once") return Policy::DryOnce;
    if (name == "paper-mm") return Policy::PaperMm;
    return Policy::None;
}

const char* order_status_name(OrderStatus s) {
    switch (s) {
    case OrderStatus::Requested: return "requested";
    case OrderStatus::Sent: return "sent";
    case OrderStatus::Live: return "live";
    case OrderStatus::CancelRequested: return "cancel_requested";
    case OrderStatus::CancelSent: return "cancel_sent";
    case OrderStatus::Filled: return "filled";
    case OrderStatus::Cancelled: return "cancelled";
    case OrderStatus::Rejected: return "rejected";
    }
    return "unknown";
}

StateTracker::StateTracker(std::FILE* out) : out_(out) { orders_.reserve(kOrdersReserve); }

void StateTracker::update(const Record& rec) {
    now_ = rec.t;  // time comes from the event, not the clock

    switch (rec.type) {
    case EventType::SessionStart:
        on_session_start(rec.payload);
        break;
    case EventType::ActionOut:
        on_action_logged(rec.payload);
        break;
    case EventType::SessionEnd:
        on_session_end();
        break;
    default:
        decoder_.decode(rec, *this);
        break;
    }
}

const Book* StateTracker::book(Venue v, const std::string& coin) const {
    auto it = books_.find(BookKey{v, coin});
    return it == books_.end() ? nullptr : &it->second;
}

// ---- our own decisions --------------------------------------------------------

Action StateTracker::record_place(Venue venue, std::string_view coin, Side side, Px px, Qty sz) {
    Action a;
    a.type = ActionType::Place;
    a.venue = venue;
    a.side = side;
    a.set_coin(coin);
    a.px = px;
    a.sz = sz;
    a.cloid = Cloid{session_id_, next_cloid_++};
    a.decided_t = now_;

    Order o;
    o.cloid = a.cloid;
    o.venue = venue;
    o.coin = std::string(coin);
    o.side = side;
    o.px = px;
    o.sz = sz;
    o.status = OrderStatus::Requested;
    o.t_decided = now_;
    orders_.push_back(std::move(o));

    unconfirmed_.push_back(a);
    return a;
}

Action StateTracker::record_cancel(const Cloid& cloid) {
    Order* o = find_order(cloid);
    Action a;
    a.type = ActionType::Cancel;
    a.venue = o->venue;
    a.side = o->side;
    a.set_coin(o->coin);
    a.px = o->px;
    a.sz = 0;
    a.cloid = o->cloid;  // Hyperliquid can cancel by our cloid
    a.decided_t = now_;

    o->status = OrderStatus::CancelRequested;
    unconfirmed_.push_back(a);
    return a;
}

Order* StateTracker::find_order(const Cloid& cloid) {
    auto it = std::find_if(orders_.begin(), orders_.end(), [&](const Order& o) { return o.cloid == cloid; });
    return it == orders_.end() ? nullptr : &*it;
}

// ---- our own records ----------------------------------------------------------

void StateTracker::on_session_start(std::string_view payload) {
    cfg_.policy = policy_from_name(kv_value(payload, "policy"));
    session_id_ = uint64_t(now_);
    std::fprintf(out_, "%" PRId64 " session_start policy=%s\n", now_, policy_name(cfg_.policy));

    if (cfg_.policy == Policy::PaperMm) {
        auto int_field = [&](std::string_view key, int64_t fallback) {
            int64_t v = fallback;
            std::string_view s = kv_value(payload, key);
            std::from_chars(s.data(), s.data() + s.size(), v);
            return v;
        };
        auto qty_field = [&](std::string_view key) {
            Qty q = 0;
            parse_fixed(kv_value(payload, key), q);
            return q;
        };
        cfg_.venue = venue_from_name(kv_value(payload, "venue"));
        cfg_.mm_coin = std::string(kv_value(payload, "mm_coin"));
        cfg_.mm.spread_bps = int_field("spread_bps", cfg_.mm.spread_bps);
        cfg_.mm.requote_bps = int_field("requote_bps", cfg_.mm.requote_bps);
        cfg_.mm.max_inventory = qty_field("max_inv");
        cfg_.mm.size = qty_field("size");
        std::fprintf(out_, "%" PRId64 " mm coin=%s spread_bps=%" PRId64 " max_inv=%s size=%s requote_bps=%" PRId64 "\n",
                     now_, cfg_.mm_coin.c_str(), cfg_.mm.spread_bps, format_fixed(cfg_.mm.max_inventory).c_str(),
                     format_fixed(cfg_.mm.size).c_str(), cfg_.mm.requote_bps);
    }
}

void StateTracker::on_action_logged(std::string_view payload) {
    Action logged;
    if (!parse_action(payload, logged)) {
        std::fprintf(out_, "%" PRId64 " action_unparseable %.*s\n", now_, int(payload.size()), payload.data());
        return;
    }
    // The networking thread logs actions in the order we decided them, so the
    // record must match the oldest unconfirmed decision exactly. In replay,
    // a mismatch means today's code decides differently than the live run did.
    if (unconfirmed_.empty() || !(unconfirmed_.front() == logged)) {
        std::string expected = unconfirmed_.empty() ? "none" : format_action(unconfirmed_.front());
        std::fprintf(out_, "%" PRId64 " action_mismatch logged=[%.*s] expected=[%s]\n", now_, int(payload.size()),
                     payload.data(), expected.c_str());
        return;
    }
    unconfirmed_.pop_front();

    Order* o = find_order(logged.cloid);
    if (!o) return;  // e.g. filled completely while its cancel was in flight
    const bool paper = cfg_.policy == Policy::PaperMm;
    if (logged.type == ActionType::Place) {
        o->t_sent = now_;
        // Paper mode: nothing goes to an exchange, so "logged" stands in for
        // "acknowledged": the order rests from now on.
        o->status = paper ? OrderStatus::Live : OrderStatus::Sent;
        if (paper) o->t_live = now_;
    } else {
        o->status = paper ? OrderStatus::Cancelled : OrderStatus::CancelSent;
    }
    TextBuf<40> cloid;
    format_cloid(o->cloid, cloid);
    std::fprintf(out_, "%" PRId64 " %s cloid=%s %s (decision->log %.3f ms)\n", now_,
                 logged.type == ActionType::Place ? "place_logged" : "cancel_logged", cloid.c_str(),
                 order_status_name(o->status), double(now_ - logged.decided_t) / 1e6);
    if (o->status == OrderStatus::Cancelled) {
        orders_.erase(orders_.begin() + (o - orders_.data()));  // done with it
    }
}

void StateTracker::on_session_end() {
    size_t levels = 0;
    for (const auto& [key, b] : books_) levels += b.bids.size() + b.asks.size();
    if (cfg_.policy == Policy::PaperMm) {
        std::fprintf(out_, "%" PRId64 " mm_summary fills=%" PRIu64 " inv=%s %s\n", now_, fills_,
                     fx(inventory_).c_str(), pnl_text().c_str());
    }
    std::fprintf(out_,
                 "%" PRId64 " session_end digest=%016" PRIx64 " books=%zu levels=%zu conns=%zu orders=%zu "
                 "unconfirmed=%zu\n",
                 now_, digest(), books_.size(), levels, conns_.size(), orders_.size(), unconfirmed_.size());
}

// ---- paper mode: simulated exchange responses ------------------------------------
//
// Paper fills: a public trade at or through the price of one of our resting
// orders is assumed to have filled it, up to the trade's size.
// OPTIMISTIC: it ignores everyone queued ahead of us at that price, so this
// checks the logic (skew, limits, order handling), not profitability (that
// needs the simulator, step 14). Only trades the exchange executed after our
// order went live count; that also skips the history sent on subscribe.
void StateTracker::paper_fill(const Trade& t) {
    if (t.venue != cfg_.venue || t.coin != cfg_.mm_coin) return;
    Qty left = t.sz;
    for (size_t i = 0; i < orders_.size() && left > 0;) {
        Order& o = orders_[i];
        const bool resting = o.status == OrderStatus::Live || o.status == OrderStatus::CancelRequested;
        const bool crosses = (o.side == Side::Buy && t.aggressor == Side::Sell && t.px <= o.px) ||
                             (o.side == Side::Sell && t.aggressor == Side::Buy && t.px >= o.px);
        if (!resting || !crosses || o.coin != cfg_.mm_coin || t.exch_time_ms * 1'000'000 <= o.t_live) {
            ++i;
            continue;
        }

        const Qty q = std::min(o.sz - o.filled, left);
        left -= q;
        o.filled += q;
        ++fills_;
        const int64_t notional = int64_t(__int128(o.px) * q / kScale);  // we trade at our own price (maker)
        if (o.side == Side::Buy) {
            inventory_ += q;
            cash_ -= notional;
        } else {
            inventory_ -= q;
            cash_ += notional;
        }
        std::fprintf(out_, "%" PRId64 " paper_fill %s %s %s @ %s (trade %s) inv=%s %s\n", now_,
                     o.side == Side::Buy ? "buy" : "sell", cfg_.mm_coin.c_str(), fx(q).c_str(),
                     fx(o.px).c_str(), fx(t.px).c_str(), fx(inventory_).c_str(),
                     pnl_text().c_str());

        if (o.filled == o.sz) {
            // A cancel may still be in flight for it; its action_out will find
            // no order, which is fine.
            orders_.erase(orders_.begin() + std::ptrdiff_t(i));
        } else {
            ++i;
        }
    }
}

// Cash plus inventory marked at the mid (no fees).
TextBuf<96> StateTracker::pnl_text() const {
    int64_t mark = cash_;
    const Book* b = book(cfg_.venue, cfg_.mm_coin);
    if (b && !b->bids.empty() && !b->asks.empty()) {
        mark += int64_t(__int128(inventory_) * b->mid() / kScale);
    }
    TextBuf<96> t;
    t.add("cash=").add_fixed(cash_, kDecimals).add(" pnl@mid=").add_fixed(mark, kDecimals);
    return t;
}

// ---- market data ----------------------------------------------------------------

void StateTracker::on_conn(const ConnEvent& e) {
    ConnInfo& c = conns_[e.conn];
    c.venue = e.venue;
    c.status = e.status;
    std::fprintf(out_, "%" PRId64 " conn=%u %s %s%s%.*s\n", now_, unsigned(e.conn), venue_name(e.venue),
                 conn_status_name(e.status), e.detail.empty() ? "" : " ", int(e.detail.size()), e.detail.data());

    if (e.status == ConnStatus::Closed) {
        // Without a live feed the book is stale: don't trust it until a fresh
        // snapshot (which the reconnect's subscription delivers).
        // TODO(step 13): with redundant connections to one venue, books must be
        // tracked per connection, and only that connection's books invalidated.
        for (auto& [key, book] : books_) {
            if (key.first == e.venue) {
                book.valid = false;
                book.top.valid = false;
            }
        }
        conns_.erase(e.conn);  // ids are never reused
    }
}

void StateTracker::on_book(const BookSnapshot& e) {
    Book& b = books_[BookKey{e.venue, std::string(e.coin)}];
    b.bids.clear();
    b.asks.clear();
    bool fits = true;
    for (const auto& l : e.bids) fits = b.bids.set(l.px, l.sz, l.orders) && fits;
    for (const auto& l : e.asks) fits = b.asks.set(l.px, l.sz, l.orders) && fits;
    if (!fits) {
        std::fprintf(out_, "%" PRId64 " %.*s book_overflow snapshot deeper than %zu levels\n", now_,
                     int(e.coin.size()), e.coin.data(), size_t(BookSide<true>::kCap));
        b.valid = false;
        return;
    }
    b.exch_time_ms = e.exch_time_ms;
    b.valid = true;
    print_top(e.coin, b);
}

void StateTracker::on_book_delta(const BookDelta& e) {
    auto it = books_.find(BookKey{e.venue, std::string(e.coin)});
    if (it == books_.end() || !it->second.valid) return;  // waiting for a snapshot
    Book& b = it->second;

    auto apply = [&](auto& side, const BookChange& c) {
        if (c.sz == 0) {
            if (!side.erase(c.px)) {
                std::fprintf(out_, "%" PRId64 " %.*s book_inconsistent removed missing level %s\n", now_,
                             int(e.coin.size()), e.coin.data(), fx(c.px).c_str());
                b.valid = false;
            }
        } else if (!side.set(c.px, c.sz, 0)) {
            std::fprintf(out_, "%" PRId64 " %.*s book_overflow more than %zu levels\n", now_, int(e.coin.size()),
                         e.coin.data(), size_t(BookSide<true>::kCap));
            b.valid = false;
        }
    };
    for (const auto& c : e.changes) {
        if (c.side == Side::Buy) {
            apply(b.bids, c);
        } else {
            apply(b.asks, c);
        }
    }
    b.exch_time_ms = e.exch_time_ms;
    if (b.valid) print_top(e.coin, b);
}

void StateTracker::on_bbo(const BookTop& e) {
    Top& top = books_[BookKey{e.venue, std::string(e.coin)}].top;  // coin fits std::string's inline buffer: no heap
    top.valid = true;
    top.has_bid = e.has_bid;
    top.has_ask = e.has_ask;
    top.bid_px = e.bid_px;
    top.ask_px = e.ask_px;
    top.bid_sz = e.bid_sz;
    top.ask_sz = e.ask_sz;
    top.exch_time_ms = e.exch_time_ms;
    top.local_t = e.t;
}

void StateTracker::on_book_invalid(const BookInvalid& e) {
    books_[BookKey{e.venue, std::string(e.coin)}].valid = false;
    std::fprintf(out_, "%" PRId64 " %.*s book_invalid %.*s\n", now_, int(e.coin.size()), e.coin.data(),
                 int(e.reason.size()), e.reason.data());
}

void StateTracker::print_top(std::string_view coin, const Book& b) {
    if (b.bids.empty() || b.asks.empty()) {
        std::fprintf(out_, "%" PRId64 " %.*s one-sided book\n", now_, int(coin.size()), coin.data());
        return;
    }
    const Px bid = b.best_bid();
    const Px ask = b.best_ask();
    // (bid + ask) / 2 exactly: in units of 10^-9 that is (bid + ask) * 5.
    const int64_t mid_e9 = (bid + ask) * 5;
    std::fprintf(out_, "%" PRId64 " %.*s bid=%s ask=%s mid=%s%s\n", now_, int(coin.size()), coin.data(),
                 fx(bid).c_str(), fx(ask).c_str(), fx(mid_e9, 9).c_str(),
                 bid >= ask ? " CROSSED" : "");
}

void StateTracker::on_trade(const Trade& e) {
    books_[BookKey{e.venue, std::string(e.coin)}].last_trade_px = e.px;
    if (cfg_.policy == Policy::PaperMm) paper_fill(e);
}

void StateTracker::on_decode_error(const DecodeError& e) {
    std::fprintf(out_, "%" PRId64 " conn=%u decode_error %.*s\n", now_, unsigned(e.conn), int(e.what.size()),
                 e.what.data());
    halt("decode_error");
}

void StateTracker::on_schema_notice(const SchemaNotice& n) {
    const char* kind = n.breaking ? "schema_change" : "schema_warning";
    std::fprintf(out_, "%" PRId64 " conn=%u %s venue=%s where=\"%.*s\" detail=\"%.*s\"\n", now_, unsigned(n.conn), kind,
                 venue_name(n.venue), int(n.where.size()), n.where.data(), int(n.detail.size()), n.detail.data());
    // Also on stderr, so it shows up live even when stdout goes to a file.
    std::fprintf(stderr, "ALERT %s venue=%s where=\"%.*s\" detail=\"%.*s\": update the parser\n", kind,
                 venue_name(n.venue), int(n.where.size()), n.where.data(), int(n.detail.size()), n.detail.data());
    if (n.breaking) halt("schema_change");
}

void StateTracker::halt(std::string_view reason) {
    if (halted_) return;
    halted_ = true;
    std::fprintf(out_, "%" PRId64 " trading_halted reason=%.*s (cancelling all orders, placing none until restart)\n",
                 now_, int(reason.size()), reason.data());
    std::fprintf(stderr, "ALERT trading_halted reason=%.*s\n", int(reason.size()), reason.data());
}

// ---- fingerprint ------------------------------------------------------------------

uint64_t StateTracker::digest() const {
    Fnv1a h;
    h.u64(uint64_t(now_));
    h.u64(uint64_t(cfg_.policy));
    h.u64(session_id_);
    if (halted_) h.u64(0x4a17);  // only when set: digests of unhalted runs stay as they were
    h.u64(conns_.size());
    for (const auto& [id, c] : conns_) {
        h.u64(id);
        h.u64(uint64_t(c.venue));
        h.u64(uint64_t(c.status));
    }
    h.u64(books_.size());
    for (const auto& [key, b] : books_) {
        h.u64(uint64_t(key.first));
        h.bytes(key.second);
        h.u64(b.valid);
        h.u64(uint64_t(b.exch_time_ms));
        h.u64(uint64_t(b.last_trade_px));
        if (b.top.local_t != 0) {  // only once a bbo was seen: older recordings keep their digests
            h.u64(b.top.valid);
            h.u64(uint64_t(b.top.bid_px));
            h.u64(uint64_t(b.top.ask_px));
            h.u64(uint64_t(b.top.bid_sz));
            h.u64(uint64_t(b.top.ask_sz));
            h.u64(uint64_t(b.top.exch_time_ms));
        }
        h.u64(b.bids.size());
        for (const Level& l : b.bids) {
            h.u64(uint64_t(l.px));
            h.u64(uint64_t(l.sz));
            h.u64(l.orders);
        }
        h.u64(b.asks.size());
        for (const Level& l : b.asks) {
            h.u64(uint64_t(l.px));
            h.u64(uint64_t(l.sz));
            h.u64(l.orders);
        }
    }
    h.u64(orders_.size());
    for (const Order& o : orders_) {
        h.u64(o.cloid.hi);
        h.u64(o.cloid.lo);
        h.u64(uint64_t(o.venue));
        h.bytes(o.coin);
        h.u64(uint64_t(o.side));
        h.u64(uint64_t(o.px));
        h.u64(uint64_t(o.sz));
        h.u64(uint64_t(o.filled));
        h.u64(uint64_t(o.status));
        h.u64(uint64_t(o.t_decided));
        h.u64(uint64_t(o.t_sent));
    }
    h.u64(unconfirmed_.size());
    h.bytes(cfg_.mm_coin);
    h.u64(uint64_t(inventory_));
    h.u64(uint64_t(cash_));
    h.u64(fills_);
    return h.value();
}

}  // namespace babo
