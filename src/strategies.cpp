#include "strategies.h"

#include "strategy.h"

namespace babo {

namespace {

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

// Step 4 plumbing test. Wants one small buy order 5% below the best bid of
// the first usable book (far away, so it could never fill) until that order
// exists; from then on it wants nothing, so the order manager cancels it once
// it has been sent. Nothing reaches an exchange.
class DryOnce final : public Strategy {
public:
    void desired(const StateTracker& s, std::vector<DesiredOrder>& out) override {
        if (!s.orders().empty()) return;          // placed already: want nothing any more
        for (const auto& [key, b] : s.books()) {  // std::map: same book chosen every time
            if (!b.usable()) continue;
            const Px px = round_down_sig(b.best_bid() / 100 * 95, 5);
            out.push_back({key.first, key.second, Side::Buy, px, size_for_notional(kDryNotional, px)});
            return;
        }
    }
};

// Step 10: a bid and an ask around the mid, skewed by inventory
// (compute_quotes in strategy.cpp). Wants nothing while the book can't be
// trusted, which makes the order manager pull both quotes.
class PaperMm final : public Strategy {
public:
    explicit PaperMm(const SessionConfig& cfg) : cfg_(cfg) {}

    void desired(const StateTracker& s, std::vector<DesiredOrder>& out) override {
        const Book* b = s.book(cfg_.venue, cfg_.mm_coin);
        if (!b || !b->usable()) return;
        const Quotes q = compute_quotes(b->best_bid(), b->best_ask(), s.inventory(), cfg_.mm, price_rules(cfg_.venue));
        if (q.bid.active) out.push_back({cfg_.venue, cfg_.mm_coin, Side::Buy, q.bid.px, q.bid.sz});
        if (q.ask.active) out.push_back({cfg_.venue, cfg_.mm_coin, Side::Sell, q.ask.px, q.ask.sz});
    }

private:
    SessionConfig cfg_;
};

}  // namespace

std::unique_ptr<Strategy> make_strategy(const SessionConfig& cfg) {
    switch (cfg.policy) {
    case Policy::None:
        return nullptr;
    case Policy::DryOnce:
        return std::make_unique<DryOnce>();
    case Policy::PaperMm:
        return std::make_unique<PaperMm>(cfg);
    }
    return nullptr;
}

}  // namespace babo
