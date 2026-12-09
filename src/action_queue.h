#pragma once

// Action queue: state machine -> networking (yenwod steps 4 and 9).
//
// Same shape as the event queue (event_queue.h): the producer calls append(),
// the consumer calls next(). Today it is an in-memory lock-free SPSC queue
// (rigtorp::SPSCQueue). The networking thread records every action it takes
// from here in the main event log (action_out, BEFORE sending), so the
// recording still holds every decision, in one totally ordered log, next to
// the market events that caused it.
//
// The networking thread may be asleep in the reactor when an action arrives,
// so the producer rings `notify` (the reactor's wake-up). When the networking
// thread busy-spins it checks the queue on every pass anyway, so `notify` is
// left empty: no system call per action.
//
// Why this one stays an in-memory SPSC queue (and the event queue is the one
// to turn into a Chronicle-style log): Chronicle Queue
// (https://github.com/OpenHFT/Chronicle-Queue) is not a faster SPSC, it is a
// persisted, memory-mapped log that any number of readers tail independently.
// That is what the event direction needs (the recording IS the channel). For
// actions the recording already happens through action_out in the main log,
// and for a pure thread-to-thread hand-off rigtorp's ring buffer is faster.
//
// TODO(later, only if needed): if the state machine moves into its own
// process, or other processes (risk monitor, viewer) must see decisions the
// moment they are made, back this direction with our own Chronicle-style
// log as well, and order replay by a shared sequence number.

#include "action.h"

#include <rigtorp/SPSCQueue.h>

#include <functional>
#include <utility>

namespace babo {

class ActionQueue {
public:
    explicit ActionQueue(std::function<void()> notify, size_t capacity = 4096)
        : queue_(capacity), notify_(std::move(notify)) {}

    // Producer (state machine thread).
    void append(const Action& a) {
        queue_.push(a);  // spins only if the queue is full (networking thread stuck)
        if (notify_) notify_();
    }

    // Consumer (networking thread). Never waits: false = nothing queued.
    bool next(Action& out) {
        Action* a = queue_.front();
        if (!a) return false;
        out = *a;
        queue_.pop();
        return true;
    }

private:
    rigtorp::SPSCQueue<Action> queue_;
    std::function<void()> notify_;
};

}  // namespace babo
