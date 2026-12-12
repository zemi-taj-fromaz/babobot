#pragma once

// State machine 3 of 3 (yenwod step 11): the order manager (reconciler).
//
// Compares the orders the strategy wants with the orders we actually have,
// and computes the actions that close the gap. "Actually have" includes
// pending states, which is what prevents the classic bugs (duplicate orders
// while waiting for an ack, cancelling the same order twice, forgetting an
// order that is still on its way).
//
// Per venue/coin/side, at most one order:
//   nothing there, something wanted  -> place it
//   an action for it in flight       -> wait (Requested, CancelRequested,
//                                      CancelSent; Sent while an ack is expected)
//   resting and still about right    -> leave it (cancel/replace loses queue position)
//   resting but wrong or not wanted  -> cancel; the replacement follows once
//                                      the cancel is confirmed
//
// It only reads state; the caller records the returned intents in the state
// tracker and sends the resulting actions.

#include "state_tracker.h"
#include "strategies.h"

#include <string_view>
#include <vector>

namespace babo {

struct Intent {
    enum class Kind { Place, Cancel };
    Kind kind = Kind::Place;
    DesiredOrder order;  // Place
    Cloid cloid;         // Cancel
};

class OrderManager {
public:
    OrderManager() { keys_.reserve(64); }
    void plan(const StateTracker& state, const std::vector<DesiredOrder>& wanted, std::vector<Intent>& out);

private:
    // Every venue/coin/side that is wanted or has a live order. Scratch,
    // reused between calls (no allocation once warmed up); the coin names
    // are views into `wanted` and the tracker's orders, valid during plan().
    struct Key {
        Venue venue;
        std::string_view coin;
        Side side;
        bool operator<(const Key& o) const {
            if (venue != o.venue) return venue < o.venue;
            if (coin != o.coin) return coin < o.coin;
            return side < o.side;  // bids before asks
        }
        bool operator==(const Key& o) const = default;
    };
    std::vector<Key> keys_;
};

}  // namespace babo
