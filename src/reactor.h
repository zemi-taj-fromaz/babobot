#pragma once

// Reactor (yenwod step 7): a generic, single-threaded event loop.
//
//   for (;;) {
//       wait until something is ready          <- epoll (Linux) / kqueue (macOS)
//       for each ready event: call its handler  <- "react"
//   }
//
// The loop knows nothing about exchanges, TLS or orders. Components register
// what they want to be told about:
//   watch(fd, handler)   a socket became readable / writable
//   add_timer(...)       a timer fired (kernel timers on a monotonic clock:
//                        timerfd on Linux, EVFILT_TIMER on macOS)
//   wakeup() / post()    another thread wants the loop's attention
//                        (eventfd on Linux, EVFILT_USER on macOS)
//   on_each_pass(...)    run after every pass (e.g. drain the action queue)
//
// Both backends are level-triggered: a socket that still has unread data is
// reported again on the next pass, so handlers may read in bounded chunks.
//
// Everything except wakeup() and post() must be called on the loop's thread.

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace babo {

class Reactor {
public:
    class Handler {
    public:
        virtual ~Handler() = default;
        virtual void on_io(bool readable, bool writable, bool error) = 0;
    };
    using TimerId = uint64_t;

    Reactor();
    ~Reactor();
    Reactor(const Reactor&) = delete;
    Reactor& operator=(const Reactor&) = delete;

    // Sockets. Read interest is always on; write interest only when asked
    // (a socket is almost always writable, so permanent write interest would
    // wake the loop for nothing).
    void watch(int fd, Handler* h, bool want_write);
    void set_write(int fd, bool want_write);
    void unwatch(int fd);  // call BEFORE closing the fd

    // Timers: fire after `interval_ns`, then every `interval_ns` if `repeat`.
    // Safe to call from inside a timer callback, including cancelling the
    // timer that is firing (it is removed once its callback returns).
    TimerId add_timer(int64_t interval_ns, bool repeat, std::function<void()> cb);
    void cancel_timer(TimerId id);

    void on_each_pass(std::function<void()> cb);

    // Thread-safe.
    void wakeup();
    void post(std::function<void()> fn);  // runs fn on the loop thread, soon

    // One pass: wait up to `timeout_ms` (-1 = until something happens,
    // 0 = don't wait: busy-spin), dispatch ready events, run pass hooks.
    void run_once(int timeout_ms);

private:
    struct Backend;  // reactor_kqueue.cpp or reactor_epoll.cpp
    struct Watch {
        Handler* handler;
        uint32_t gen;  // registration generation: filters stale events after unwatch/fd reuse
        bool want_write;
    };
    struct Timer {
        std::function<void()> cb;
        bool repeat;
        int fd;                  // timerfd on Linux, -1 on macOS
        bool cancelled = false;  // cancelled while its own callback was running
    };

    void dispatch_io(int fd, uint32_t gen, bool readable, bool writable, bool error);
    void dispatch_timer(TimerId id);
    void dispatch_wakeup();

    std::unique_ptr<Backend> be_;
    std::unordered_map<int, Watch> watches_;
    uint32_t next_gen_ = 1;
    // By value: references to elements stay valid when others are inserted
    // (unordered_map never moves its nodes), and the firing timer is never
    // erased during its own callback (deferred cancellation, see cancel_timer).
    std::unordered_map<TimerId, Timer> timers_;
    TimerId next_timer_ = 1;
    TimerId firing_ = 0;  // the timer whose callback is running, 0 = none
    std::vector<std::function<void()>> pass_hooks_;

    std::mutex post_mu_;
    std::vector<std::function<void()>> posted_;
};

}  // namespace babo
