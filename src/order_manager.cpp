#include "order_manager.h"

#include <algorithm>

namespace babo {

void OrderManager::plan(const StateTracker& s, const std::vector<DesiredOrder>& wanted, std::vector<Intent>& out) {
    auto key_of_d = [](const DesiredOrder& d) { return Key{d.venue, d.coin, d.side}; };
    auto key_of_o = [](const Order& o) { return Key{o.venue, o.coin, o.side}; };

    // Every venue/coin/side that is wanted or has a live order, in a fixed order.
    keys_.clear();
    for (const auto& d : wanted) keys_.push_back(key_of_d(d));
    for (const auto& o : s.orders()) {
        if (!is_terminal(o.status)) keys_.push_back(key_of_o(o));
    }
    std::sort(keys_.begin(), keys_.end());
    keys_.erase(std::unique(keys_.begin(), keys_.end()), keys_.end());

    for (const Key& k : keys_) {
        const DesiredOrder* want = nullptr;
        for (const auto& d : wanted) {
            if (key_of_d(d) == k) {
                want = &d;
                break;
            }
        }
        const Order* have = nullptr;
        for (const auto& o : s.orders()) {
            if (!is_terminal(o.status) && key_of_o(o) == k) {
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
