#include "strategy.h"

#include <algorithm>

namespace babo {

namespace {

using i128 = __int128;

// ---- Hyperliquid: prices have at most 5 significant figures --------------------
// (e.g. 47123, 1440.1, 0.12345). TODO(step 5): also the max-decimals rule
// (6 - szDecimals for perps) from the venue's meta.
constexpr int kHlSigFigs = 5;

Px sig_step(Px px) {  // one unit in the last allowed digit, for a price of this magnitude
    int digits = 0;
    for (Px v = px; v > 0; v /= 10) ++digits;
    Px step = 1;
    for (int i = kHlSigFigs; i < digits; ++i) step *= 10;
    return step;
}
Px hl_round_down(Px px) {
    if (px <= 0) return 0;
    const Px step = sig_step(px);
    return px / step * step;
}
Px hl_round_up(Px px) {
    if (px <= 0) return 0;
    const Px down = hl_round_down(px);
    return down == px ? px : hl_round_down(down + sig_step(down));
}
Px hl_next_above(Px px) { return hl_round_up(hl_round_down(px) + sig_step(hl_round_down(px))); }
Px hl_next_below(Px px) {
    const Px down = hl_round_down(px);
    if (down < px) return down;
    return hl_round_down(px - 1);
}

// ---- Fallback: plain 0.01 tick (e.g. Polymarket's default tick) -----------------
constexpr Px kCent = kScale / 100;
Px cent_down(Px px) { return px / kCent * kCent; }
Px cent_up(Px px) { return (px + kCent - 1) / kCent * kCent; }
Px cent_above(Px px) { return cent_down(px) + kCent; }
Px cent_below(Px px) { return cent_up(px) - kCent; }

// Size granularity: 4 decimals. TODO(step 5): the coin's szDecimals from meta.
constexpr Qty kSizeStep = kScale / 10'000;
Qty round_size_down(Qty q) { return q / kSizeStep * kSizeStep; }

}  // namespace

PriceRules price_rules(Venue v) {
    switch (v) {
    case Venue::Hyperliquid:
        return {hl_round_down, hl_round_up, hl_next_above, hl_next_below};
    case Venue::Unknown:
        break;
    }
    return {cent_down, cent_up, cent_above, cent_below};
}

Quotes compute_quotes(Px best_bid, Px best_ask, Qty inventory, const MmParams& p, const PriceRules& rules) {
    Quotes q;
    if (best_bid <= 0 || best_ask <= best_bid || p.max_inventory <= 0 || p.size <= 0) return q;

    const Px mid = best_bid + (best_ask - best_bid) / 2;
    const Px s = Px(i128(mid) * p.spread_bps / 10'000);  // base distance
    const Qty max = p.max_inventory;
    const Qty held = std::min(inventory < 0 ? -inventory : inventory, max);  // |inventory|, capped at x = 1

    // Distances, exact: s / (1 - x) = s * max / (max - held), s * (1 - x) = s * (max - held) / max.
    const bool at_max = held >= max;
    const Px increasing = at_max ? 0 : Px(i128(s) * max / (max - held));
    const Px reducing = Px(i128(s) * (max - held) / max);

    Px bid_dist = s;
    Px ask_dist = s;
    bool bid_on = true;
    bool ask_on = true;
    if (inventory > 0) {  // long: we were hit on the bid
        bid_dist = increasing;
        ask_dist = reducing;
        bid_on = !at_max;
    } else if (inventory < 0) {  // short: we were lifted on the ask
        ask_dist = increasing;
        bid_dist = reducing;
        ask_on = !at_max;
    }

    // Sizes: never let a fill take the position past max_inventory.
    const Qty room_long = max - inventory;    // how much more we may buy
    const Qty room_short = max + inventory;   // how much more we may sell
    const Qty bid_sz = round_size_down(std::min(p.size, room_long));
    const Qty ask_sz = round_size_down(std::min(p.size, room_short));

    if (bid_on && bid_sz > 0 && mid > bid_dist) {
        Px px = rules.round_bid(mid - bid_dist);
        if (px >= best_ask) px = rules.next_below(best_ask);  // post-only: never cross
        if (px > 0) q.bid = {true, px, bid_sz};
    }
    if (ask_on && ask_sz > 0) {
        Px px = rules.round_ask(mid + ask_dist);
        if (px <= best_bid) px = rules.next_above(best_bid);  // post-only: never cross
        q.ask = {true, px, ask_sz};
    }
    return q;
}

}  // namespace babo
