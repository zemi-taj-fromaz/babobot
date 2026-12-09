#pragma once

// The state machine (yenwod steps 2-4, 10, 11): three small state machines
// wired together. update(record) is still the only way anything changes.
//
//   record -> [1 StateTracker]  books, connections, our orders (incl. pending), position
//                   |
//                   +--> [2 Strategy]      "I want: bid 46c x 10, ask 51c x 10"
//                   |          |
//                   +--> [3 OrderManager]  wanted vs actual -> place / cancel
//                              |
//                   <----------'  decisions are recorded in the tracker (Requested),
//                                 then returned for the networking thread
//
// Our own actions: a decision is remembered at once as "Requested" (in memory
// only). The networking thread logs it later as an action_out record; when
// the tracker reads that record it becomes "Sent" (or "Live" in paper mode).
// Without the Requested state, the records processed in between would trigger
// the same decision again (duplicate orders), and how many records that is
// depends on thread timing.

#include "action.h"
#include "order_manager.h"
#include "record.h"
#include "state_tracker.h"
#include "strategies.h"

#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

namespace babo {

class StateMachine {
public:
    explicit StateMachine(std::FILE* out);

    // Processes one record and returns the actions decided on it (often none).
    // The returned vector is valid until the next call.
    const std::vector<Action>& update(const Record& rec);

    const StateTracker& state() const { return tracker_; }
    uint64_t digest() const { return tracker_.digest(); }

private:
    std::FILE* out_;
    StateTracker tracker_;
    std::unique_ptr<Strategy> strategy_;  // chosen by the session_start record
    OrderManager manager_;

    // Reused between calls.
    std::vector<DesiredOrder> wanted_;
    std::vector<Intent> intents_;
    std::vector<Action> decided_;
};

}  // namespace babo
