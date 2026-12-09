#include "order_manager.h"

#include <algorithm>
#include <tuple>

namespace babo {

namespace {

using Key = std::tuple<Venue, std::string, Side>;  // ordered: bids before asks, coins alphabetically

Key key_of(const DesiredOrder& d) { return {d.venue, d.coin, d.side}; }
Key key_of(const Order& o) { return {o.venue, o.coin, o.side}; }

}  // namespace

void OrderManager::plan(const StateTracker& s, const std::vector<DesiredOrder>& wanted,
                        std::vector<Intent>& out) const {
    // Every venue/coin/side that is wanted or has a live order, in a fixed order.
    std::vector<Key> keys;
    for (const auto& d : wanted) keys.push_back(key_of(d));
    for (const auto& o : s.orders()) {
        if (!is_terminal(o.status)) keys.push_back(key_of(o));
    }
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());

    for (const Key& k : keys) {
        const DesiredOrder* want = nullptr;
        for (const auto& d : wanted) {
            if (key_of(d) == k) {
                want = &d;
                break;
            }
        }
        const Order* have = nullptr;
        for (const auto& o : s.orders()) {
            if (!is_terminal(o.status) && key_of(o) == k) {
                have = &o;
                break;
            }
        }

        if (!have) {
            if (want) out.push_back({Intent::Kind::Place, *want, {}});
            continue;
        }

        // Resting = confirmed in the book. Without acks (dry-once, nothing is
        // sent) "sent" is as far as an order ever gets, so it counts as resting.
        const bool resting =
            have->status == OrderStatus::Live || (have->status == OrderStatus::Sent && !s.acks_expected());
        if (!resting) continue;  // an action for it is in flight: wait

        bool stale = !want;
        if (!stale) {
            const Book* b = s.book(want->venue, want->coin);
            if (b && !b->bids.empty() && !b->asks.empty()) {
                const Px moved = have->px > want->px ? have->px - want->px : want->px - have->px;
                // Requote only for a real move; every cancel/replace sends us to the back of the queue.
                stale = __int128(moved) * 10'000 > __int128(s.config().mm.requote_bps) * b->mid();
            }
            // Never rest more size than the strategy (and its inventory limit) allows.
            if (have->sz - have->filled > want->sz) stale = true;
        }
        if (stale) out.push_back({Intent::Kind::Cancel, {}, have->cloid});
    }
}

}  // namespace babo
