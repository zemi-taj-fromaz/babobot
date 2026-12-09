#pragma once

// State machine 2 of 3 (yenwod step 11): the strategy.
//
// Takes the market state and says which orders it would like to have resting
// right now: prices and sizes. It does not care what is already in the
// market, pending or in flight; that is the order manager's job. A strategy
// therefore never produces "cancel" or "replace", only "this is what I want".
//
// TODO(later): when strategies start changing more often, factor out helpers
// for expressing desired orders: e.g. want_quote(side, px, sz), ladders
// (several levels per side), "keep whatever is resting if it is within N
// ticks", per-order tags, and limits (max order count, max notional) checked
// in one place instead of in each strategy.

#include "state_tracker.h"

#include <memory>
#include <string>
#include <vector>

namespace babo {

struct DesiredOrder {
    Venue venue = Venue::Unknown;
    std::string coin;
    Side side = Side::Buy;
    Px px = 0;
    Qty sz = 0;
};

class Strategy {
public:
    virtual ~Strategy() = default;
    // Appends the orders wanted now (at most one per venue/coin/side for now).
    virtual void desired(const StateTracker& state, std::vector<DesiredOrder>& out) = 0;
};

// The strategy for the session's policy; null for Policy::None.
std::unique_ptr<Strategy> make_strategy(const SessionConfig& cfg);

}  // namespace babo
