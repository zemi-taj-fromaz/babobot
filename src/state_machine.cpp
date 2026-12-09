#include "state_machine.h"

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

// Keeps the top `sig` significant digits, rounding down. Hyperliquid prices
// allow at most 5 significant figures (e.g. 47123, 1440.1, 0.12345).
Px round_down_sig(Px px, int sig) {
    int digits = 0;
    for (Px v = px; v > 0; v /= 10) ++digits;
    Px step = 1;
    for (int i = sig; i < digits; ++i) step *= 10;
    return px / step * step;
}

// Smallest size worth at least `notional` at `px`, rounded up to 4 decimals.
// TODO(step 5): use the coin's real size decimals from Hyperliquid's meta.
Qty size_for_notional(int64_t notional, Px px) {
    __int128 raw = (__int128(notional) * kScale + px - 1) / px;  // ceil(notional / px)
    constexpr Qty step = kScale / 10'000;                         // 0.0001
    return Qty((raw + step - 1) / step * step);
}

constexpr int64_t kDryNotional = 12 * kScale;  // $12: above Hyperliquid's $10 minimum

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

StateMachine::StateMachine(std::FILE* out) : out_(out) {}

const std::vector<Action>& StateMachine::update(const Record& rec) {
    now_ = rec.t;  // time comes from the event, not the clock
    decided_.clear();

    switch (rec.type) {
    case EventType::SessionStart:
        on_session_start(rec.payload);
        break;
    case EventType::ActionOut:
        on_action_logged(rec.payload);
        break;
    case EventType::SessionEnd: {
        size_t levels = 0;
        for (const auto& [key, b] : books_) levels += b.bids.size() + b.asks.size();
        if (policy_ == Policy::PaperMm) {
            std::fprintf(out_, "%" PRId64 " mm_summary fills=%" PRIu64 " inv=%s %s\n", now_, fills_,
                         format_fixed(inventory_).c_str(), pnl_text().c_str());
        }
        std::fprintf(out_,
                     "%" PRId64 " session_end digest=%016" PRIx64 " books=%zu levels=%zu conns=%zu orders=%zu "
                     "unconfirmed=%zu\n",
                     now_, digest(), books_.size(), levels, conns_.size(), orders_.size(), unconfirmed_.size());
        return decided_;  // no decisions after the session ended
    }
    default:
        decoder_.decode(rec, *this);
        break;
    }

    decide();
    return decided_;
}

// ---- our own records --------------------------------------------------------

void StateMachine::on_session_start(std::string_view payload) {
    policy_ = policy_from_name(kv_value(payload, "policy"));
    session_id_ = uint64_t(now_);
    std::fprintf(out_, "%" PRId64 " session_start policy=%s\n", now_, policy_name(policy_));

    if (policy_ == Policy::PaperMm) {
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
        mm_venue_ = venue_from_name(kv_value(payload, "venue"));
        mm_coin_ = std::string(kv_value(payload, "mm_coin"));
        mm_.spread_bps = int_field("spread_bps", mm_.spread_bps);
        mm_.requote_bps = int_field("requote_bps", mm_.requote_bps);
        mm_.max_inventory = qty_field("max_inv");
        mm_.size = qty_field("size");
        std::fprintf(out_, "%" PRId64 " mm coin=%s spread_bps=%" PRId64 " max_inv=%s size=%s requote_bps=%" PRId64 "\n",
                     now_, mm_coin_.c_str(), mm_.spread_bps, format_fixed(mm_.max_inventory).c_str(),
                     format_fixed(mm_.size).c_str(), mm_.requote_bps);
    }
}

void StateMachine::on_action_logged(std::string_view payload) {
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
    if (!o) return;  // can't happen: every decision creates or updates an order
    const bool paper = policy_ == Policy::PaperMm;
    if (logged.type == ActionType::Place) {
        o->t_sent = now_;
        // Paper mode: nothing goes to an exchange, so "logged" stands in for
        // "acknowledged": the order rests from now on.
        o->status = paper ? OrderStatus::Live : OrderStatus::Sent;
        if (paper) o->t_live = now_;
    } else {
        o->status = paper ? OrderStatus::Cancelled : OrderStatus::CancelSent;
    }
    std::fprintf(out_, "%" PRId64 " %s cloid=%s %s (decision->log %.3f ms)\n", now_,
                 logged.type == ActionType::Place ? "place_logged" : "cancel_logged", format_cloid(o->cloid).c_str(),
                 order_status_name(o->status), double(now_ - logged.decided_t) / 1e6);
    if (o->status == OrderStatus::Cancelled) {
        orders_.erase(orders_.begin() + (o - orders_.data()));  // done with it
    }
}

// ---- decisions ----------------------------------------------------------------

void StateMachine::decide() {
    switch (policy_) {
    case Policy::None:
        break;
    case Policy::DryOnce:
        decide_dry_once();
        break;
    case Policy::PaperMm:
        decide_paper_mm();
        break;
    }
}

// Step 4 plumbing test. Once a book is known, place one small buy order 5%
// below the best bid (far away, so it could never fill), and once that place
// shows up in the log, cancel it. Nothing reaches the exchange yet, so no ack
// will ever come: in step 5 the cancel will wait for the ack instead.
void StateMachine::decide_dry_once() {
    if (!dry_placed_) {
        for (const auto& [key, b] : books_) {  // std::map: same book chosen every time
            if (!b.valid || b.bids.empty() || b.asks.empty()) continue;
            Px px = round_down_sig(b.bids.begin()->first / 100 * 95, 5);
            place(key.first, key.second, Side::Buy, px, size_for_notional(kDryNotional, px));
            dry_placed_ = true;
            return;
        }
        return;
    }
    for (Order& o : orders_) {
        if (o.status == OrderStatus::Sent) cancel(o);
    }
}

// ---- step 10: market making, paper mode ----------------------------------------
//
// Strategy (strategy.cpp) says which quotes we want; this order manager turns
// that into actions, one order per side at most:
//   no order on that side          -> place the wanted quote (if any)
//   an action in flight            -> wait (never stack a second order)
//   resting, still about right     -> leave it (cancel/replace loses queue position)
//   resting, wrong / not wanted    -> cancel; the replacement comes once the
//                                     cancel is confirmed

Order* StateMachine::active_order(Side side) {
    for (Order& o : orders_) {
        if (o.side == side && o.venue == mm_venue_ && o.coin == mm_coin_ && o.status != OrderStatus::Filled &&
            o.status != OrderStatus::Cancelled && o.status != OrderStatus::Rejected) {
            return &o;
        }
    }
    return nullptr;
}

void StateMachine::decide_paper_mm() {
    Quotes want;  // nothing, unless the book can be trusted
    const Book empty;
    const Book* book = &empty;
    auto it = books_.find(BookKey{mm_venue_, mm_coin_});
    if (it != books_.end()) book = &it->second;
    if (book->valid && !book->bids.empty() && !book->asks.empty()) {
        want = compute_quotes(book->bids.begin()->first, book->asks.begin()->first, inventory_, mm_,
                              price_rules(mm_venue_));
    }
    manage_side(Side::Buy, want.bid, *book);
    manage_side(Side::Sell, want.ask, *book);
}

void StateMachine::manage_side(Side side, const Quote& want, const Book& book) {
    Order* o = active_order(side);
    if (!o) {
        if (want.active) place(mm_venue_, mm_coin_, side, want.px, want.sz);
        return;
    }
    if (o->status != OrderStatus::Live) return;  // an action for it is in flight: wait

    bool stale = !want.active;
    if (!stale) {
        const Px mid = book.bids.begin()->first / 2 + book.asks.begin()->first / 2;
        const Px moved = o->px > want.px ? o->px - want.px : want.px - o->px;
        // Requote only for a real move; every cancel/replace sends us to the back of the queue.
        stale = __int128(moved) * 10'000 > __int128(mm_.requote_bps) * mid;
        // Never rest more size than the inventory limit allows.
        if (o->sz - o->filled > want.sz) stale = true;
    }
    if (stale) cancel(*o);
}

// Paper fills: a public trade at or through the price of one of our resting
// orders is assumed to have filled it, up to the trade's size.
// OPTIMISTIC: it ignores everyone queued ahead of us at that price, so this
// checks the logic (skew, limits, order handling), not profitability (that
// needs the simulator, step 14). Only trades the exchange executed after our
// order went live count; that also skips the history sent on subscribe.
void StateMachine::paper_fill(const Trade& t) {
    if (t.venue != mm_venue_ || t.coin != mm_coin_) return;
    Qty left = t.sz;
    for (size_t i = 0; i < orders_.size() && left > 0;) {
        Order& o = orders_[i];
        const bool resting = o.status == OrderStatus::Live || o.status == OrderStatus::CancelRequested;
        const bool crosses = (o.side == Side::Buy && t.aggressor == Side::Sell && t.px <= o.px) ||
                             (o.side == Side::Sell && t.aggressor == Side::Buy && t.px >= o.px);
        if (!resting || !crosses || o.coin != mm_coin_ || t.exch_time_ms * 1'000'000 <= o.t_live) {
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
                     o.side == Side::Buy ? "buy" : "sell", mm_coin_.c_str(), format_fixed(q).c_str(),
                     format_fixed(o.px).c_str(), format_fixed(t.px).c_str(), format_fixed(inventory_).c_str(),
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
std::string StateMachine::pnl_text() const {
    int64_t mark = cash_;
    auto it = books_.find(BookKey{mm_venue_, mm_coin_});
    if (it != books_.end() && !it->second.bids.empty() && !it->second.asks.empty()) {
        const Px mid = it->second.bids.begin()->first / 2 + it->second.asks.begin()->first / 2;
        mark += int64_t(__int128(inventory_) * mid / kScale);
    }
    return "cash=" + format_fixed(cash_) + " pnl@mid=" + format_fixed(mark);
}

void StateMachine::place(Venue venue, std::string_view coin, Side side, Px px, Qty sz) {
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
    decided_.push_back(a);
    std::fprintf(out_, "%" PRId64 " decide %s\n", now_, format_action(a).c_str());
}

void StateMachine::cancel(Order& o) {
    Action a;
    a.type = ActionType::Cancel;
    a.venue = o.venue;
    a.side = o.side;
    a.set_coin(o.coin);
    a.px = o.px;
    a.sz = 0;
    a.cloid = o.cloid;  // Hyperliquid can cancel by our cloid
    a.decided_t = now_;

    o.status = OrderStatus::CancelRequested;
    unconfirmed_.push_back(a);
    decided_.push_back(a);
    std::fprintf(out_, "%" PRId64 " decide %s\n", now_, format_action(a).c_str());
}

Order* StateMachine::find_order(const Cloid& cloid) {
    auto it = std::find_if(orders_.begin(), orders_.end(), [&](const Order& o) { return o.cloid == cloid; });
    return it == orders_.end() ? nullptr : &*it;
}

// ---- market data --------------------------------------------------------------

void StateMachine::on_conn(const ConnEvent& e) {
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
            if (key.first == e.venue) book.valid = false;
        }
        conns_.erase(e.conn);  // ids are never reused
    }
}

void StateMachine::on_book(const BookSnapshot& e) {
    Book& b = books_[BookKey{e.venue, std::string(e.coin)}];
    b.bids.clear();
    b.asks.clear();
    for (const auto& l : e.bids) b.bids[l.px] = {l.sz, l.orders};
    for (const auto& l : e.asks) b.asks[l.px] = {l.sz, l.orders};
    b.exch_time_ms = e.exch_time_ms;
    b.valid = true;
    print_top(e.coin, b);
}

void StateMachine::on_book_delta(const BookDelta& e) {
    auto it = books_.find(BookKey{e.venue, std::string(e.coin)});
    if (it == books_.end() || !it->second.valid) return;  // waiting for a snapshot
    Book& b = it->second;

    auto apply = [&](auto& side, const BookChange& c) {
        if (c.sz == 0) {
            if (side.erase(c.px) == 0) {
                std::fprintf(out_, "%" PRId64 " %.*s book_inconsistent removed missing level %s\n", now_,
                             int(e.coin.size()), e.coin.data(), format_fixed(c.px).c_str());
                b.valid = false;
            }
        } else {
            side[c.px] = {c.sz, 0};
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

void StateMachine::on_book_invalid(const BookInvalid& e) {
    books_[BookKey{e.venue, std::string(e.coin)}].valid = false;
    std::fprintf(out_, "%" PRId64 " %.*s book_invalid %.*s\n", now_, int(e.coin.size()), e.coin.data(),
                 int(e.reason.size()), e.reason.data());
}

void StateMachine::print_top(std::string_view coin, const Book& b) {
    if (b.bids.empty() || b.asks.empty()) {
        std::fprintf(out_, "%" PRId64 " %.*s one-sided book\n", now_, int(coin.size()), coin.data());
        return;
    }
    const Px bid = b.bids.begin()->first;
    const Px ask = b.asks.begin()->first;
    // (bid + ask) / 2 exactly: in units of 10^-9 that is (bid + ask) * 5.
    const int64_t mid_e9 = (bid + ask) * 5;
    std::fprintf(out_, "%" PRId64 " %.*s bid=%s ask=%s mid=%s%s\n", now_, int(coin.size()), coin.data(),
                 format_fixed(bid).c_str(), format_fixed(ask).c_str(), format_fixed(mid_e9, 9).c_str(),
                 bid >= ask ? " CROSSED" : "");
}

void StateMachine::on_trade(const Trade& e) {
    books_[BookKey{e.venue, std::string(e.coin)}].last_trade_px = e.px;
    if (policy_ == Policy::PaperMm) paper_fill(e);
}

void StateMachine::on_decode_error(const DecodeError& e) {
    std::fprintf(out_, "%" PRId64 " conn=%u decode_error %.*s\n", now_, unsigned(e.conn), int(e.what.size()),
                 e.what.data());
}

// ---- fingerprint ----------------------------------------------------------------

uint64_t StateMachine::digest() const {
    Fnv1a h;
    h.u64(uint64_t(now_));
    h.u64(uint64_t(policy_));
    h.u64(session_id_);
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
        h.u64(b.bids.size());
        for (const auto& [px, l] : b.bids) {
            h.u64(uint64_t(px));
            h.u64(uint64_t(l.sz));
            h.u64(l.orders);
        }
        h.u64(b.asks.size());
        for (const auto& [px, l] : b.asks) {
            h.u64(uint64_t(px));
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
    h.bytes(mm_coin_);
    h.u64(uint64_t(inventory_));
    h.u64(uint64_t(cash_));
    h.u64(fills_);
    return h.value();
}

}  // namespace babo
