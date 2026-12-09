#pragma once

// Step 10 strategy: quote a bid and an ask around the mid, skewed by inventory.
//
// A pure function: (top of book, inventory, parameters) -> the quotes we want.
// It knows nothing about orders already in the market, pending actions or
// fills; the order manager in the state machine turns "wanted" into
// place/cancel actions. All arithmetic is exact integer fixed point.
//
// With s = base distance from mid and x = |inventory| / max_inventory:
//   side that INCREASES the position (the one that keeps getting filled):
//       s + s * x / (1 - x)  =  s / (1 - x)      -> no quote at all once x = 1
//   side that REDUCES the position:
//       s - s * x            =  s * (1 - x)      -> at the mid once x = 1
// Long inventory: the bid backs off, the ask moves in. Short: the mirror.

#include "events.h"
#include "fixed_point.h"

#include <cstdint>

namespace babo {

struct MmParams {
    int64_t spread_bps = 2;   // base distance from mid, in basis points of the mid
    Qty max_inventory = 0;    // hard position cap (long or short)
    Qty size = 0;             // size of each quote
    int64_t requote_bps = 1;  // move a resting quote only if the wanted price moved more than this
};

// Venue price rules. Rounding is always in our favour: bids down, asks up.
struct PriceRules {
    Px (*round_bid)(Px);
    Px (*round_ask)(Px);
    Px (*next_above)(Px);  // smallest valid price strictly above
    Px (*next_below)(Px);  // largest valid price strictly below
};
PriceRules price_rules(Venue v);

struct Quote {
    bool active = false;
    Px px = 0;
    Qty sz = 0;
};
struct Quotes {
    Quote bid;
    Quote ask;
};

Quotes compute_quotes(Px best_bid, Px best_ask, Qty inventory, const MmParams& p, const PriceRules& rules);

}  // namespace babo
