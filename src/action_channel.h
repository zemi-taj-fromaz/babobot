#pragma once

// Carries actions from the state machine thread (producer) to the networking
// thread (consumer) through a lock-free SPSC queue (rigtorp::SPSCQueue).
//
// The networking thread may be asleep in the reactor when an action arrives,
// so the producer rings `notify` (the reactor's wake-up: EVFILT_USER on
// macOS, eventfd on Linux) and the reactor drains the queue right away.
// When the networking thread busy-spins it checks the queue on every pass
// anyway, so `notify` is left empty: no system call per action.

#include "action.h"

#include <rigtorp/SPSCQueue.h>

#include <functional>
#include <utility>

namespace babo {

class ActionChannel {
public:
    explicit ActionChannel(std::function<void()> notify, size_t capacity = 4096)
        : queue_(capacity), notify_(std::move(notify)) {}

    // Producer (state machine thread).
    void push(const Action& a) {
        queue_.push(a);  // spins only if the queue is full (networking thread stuck)
        if (notify_) notify_();
    }

    // Consumer (networking thread).
    Action* front() { return queue_.front(); }
    void pop() { queue_.pop(); }

private:
    rigtorp::SPSCQueue<Action> queue_;
    std::function<void()> notify_;
};

}  // namespace babo
