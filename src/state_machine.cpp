#include "state_machine.h"

#include <cinttypes>

namespace babo {

StateMachine::StateMachine(std::FILE* out) : out_(out), tracker_(out) {}

const std::vector<Action>& StateMachine::update(const Record& rec) {
    decided_.clear();

    // 1. State: apply the record.
    tracker_.update(rec);
    if (rec.type == EventType::SessionStart) strategy_ = make_strategy(tracker_.config());
    if (rec.type == EventType::SessionEnd || !strategy_) return decided_;  // nothing to decide

    // 2. Strategy: what do we want? Halted: nothing (the order manager then
    // cancels every resting order and places none).
    wanted_.clear();
    if (!tracker_.halted()) strategy_->desired(tracker_, wanted_);

    // 3. Order manager: what has to happen to get there?
    intents_.clear();
    manager_.plan(tracker_, wanted_, intents_);

    // Record each decision as pending state, and hand it to the networking thread.
    for (const Intent& in : intents_) {
        const Action a = in.kind == Intent::Kind::Place
                             ? tracker_.record_place(in.order.venue, in.order.coin, in.order.side, in.order.px,
                                                     in.order.sz)
                             : tracker_.record_cancel(in.cloid);
        decided_.push_back(a);
        ActionText text;
        format_action(a, text);
        std::fprintf(out_, "%" PRId64 " decide %s\n", tracker_.now(), text.c_str());
    }
    return decided_;
}

}  // namespace babo
