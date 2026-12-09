#pragma once

// Private interface between Reactor (reactor.cpp) and its OS backend
// (reactor_kqueue.cpp on macOS, reactor_epoll.cpp on Linux).

#include "reactor.h"

namespace babo {

// Registration generations must fit in 30 bits (the epoll backend packs them
// into the event's user data next to the fd and a 2-bit tag).
inline constexpr uint32_t kGenMask = 0x3fffffff;

struct Reactor::Backend {
    Backend();
    ~Backend();
    Backend(const Backend&) = delete;
    Backend& operator=(const Backend&) = delete;

    void add(int fd, uint32_t gen, bool want_write);
    void modify(int fd, uint32_t gen, bool want_write);
    void remove(int fd);

    int add_timer(TimerId id, int64_t interval_ns, bool repeat);  // returns a timer fd, or -1
    void remove_timer(TimerId id, int fd);
    void ack_timer(int fd);  // consume the expiration (timerfd needs a read)

    void wakeup();
    void wait(Reactor& r, int timeout_ms);  // calls r.dispatch_*

    int poll_fd = -1;  // the kqueue / epoll instance
    int wake_fd = -1;  // eventfd (Linux only; kqueue uses EVFILT_USER instead)
};

}  // namespace babo
