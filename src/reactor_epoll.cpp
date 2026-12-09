// Reactor backend for Linux: epoll.
//
// epoll only watches file descriptors, so timers and wake-ups become file
// descriptors too:
//   timerfd  one per timer, CLOCK_MONOTONIC (not affected by clock jumps)
//   eventfd  the cross-thread wake-up
//
// Each event's 64-bit user data says what it is:
//   bits 63-62  tag: 0 = socket, 1 = timer, 2 = wake-up
//   socket:     bits 61-32 registration generation, bits 31-0 fd
//   timer:      the timer id

#include "reactor_backend.h"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>

namespace babo {

namespace {

constexpr int kMaxEvents = 64;

constexpr uint64_t kTagSocket = 0;
constexpr uint64_t kTagTimer = 1;
constexpr uint64_t kTagWake = 2;
constexpr uint64_t kPayloadMask = (uint64_t(1) << 62) - 1;

uint64_t pack_socket(int fd, uint32_t gen) { return (uint64_t(gen & kGenMask) << 32) | uint32_t(fd); }

[[noreturn]] void fail(const char* what) { throw std::runtime_error(std::string(what) + ": " + std::strerror(errno)); }

void ctl(int ep, int op, int fd, uint32_t events, uint64_t data) {
    epoll_event ev{};
    ev.events = events;
    ev.data.u64 = data;
    if (epoll_ctl(ep, op, fd, &ev) < 0) fail("epoll_ctl");
}

uint32_t socket_events(bool want_write) { return EPOLLIN | EPOLLRDHUP | (want_write ? EPOLLOUT : 0u); }

}  // namespace

Reactor::Backend::Backend() {
    poll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (poll_fd < 0) fail("epoll_create1");
    wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd < 0) fail("eventfd");
    ctl(poll_fd, EPOLL_CTL_ADD, wake_fd, EPOLLIN, kTagWake << 62);
}

Reactor::Backend::~Backend() {
    ::close(wake_fd);
    ::close(poll_fd);
}

void Reactor::Backend::add(int fd, uint32_t gen, bool want_write) {
    ctl(poll_fd, EPOLL_CTL_ADD, fd, socket_events(want_write), pack_socket(fd, gen));
}

void Reactor::Backend::modify(int fd, uint32_t gen, bool want_write) {
    ctl(poll_fd, EPOLL_CTL_MOD, fd, socket_events(want_write), pack_socket(fd, gen));
}

void Reactor::Backend::remove(int fd) {
    epoll_event ev{};
    epoll_ctl(poll_fd, EPOLL_CTL_DEL, fd, &ev);  // errors ignored: nothing left to remove
}

int Reactor::Backend::add_timer(TimerId id, int64_t interval_ns, bool repeat) {
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (fd < 0) fail("timerfd_create");
    itimerspec its{};
    its.it_value.tv_sec = interval_ns / 1'000'000'000;
    its.it_value.tv_nsec = interval_ns % 1'000'000'000;
    if (repeat) its.it_interval = its.it_value;
    if (timerfd_settime(fd, 0, &its, nullptr) < 0) fail("timerfd_settime");
    ctl(poll_fd, EPOLL_CTL_ADD, fd, EPOLLIN, (kTagTimer << 62) | (uint64_t(id) & kPayloadMask));
    return fd;
}

void Reactor::Backend::remove_timer(TimerId /*id*/, int fd) {
    if (fd < 0) return;
    epoll_event ev{};
    epoll_ctl(poll_fd, EPOLL_CTL_DEL, fd, &ev);
    ::close(fd);
}

void Reactor::Backend::ack_timer(int fd) {
    uint64_t expirations;
    [[maybe_unused]] ssize_t n = ::read(fd, &expirations, sizeof expirations);  // missed ticks coalesce
}

void Reactor::Backend::wakeup() {
    const uint64_t one = 1;
    [[maybe_unused]] ssize_t n = ::write(wake_fd, &one, sizeof one);  // thread-safe
}

void Reactor::Backend::wait(Reactor& r, int timeout_ms) {
    epoll_event evs[kMaxEvents];
    int n = epoll_wait(poll_fd, evs, kMaxEvents, timeout_ms);
    if (n < 0) {
        if (errno == EINTR) return;  // a signal (Ctrl+C): let the caller check its flag
        fail("epoll_wait");
    }
    for (int i = 0; i < n; ++i) {
        const uint64_t data = evs[i].data.u64;
        const uint32_t events = evs[i].events;
        switch (data >> 62) {
        case kTagSocket: {
            const int fd = int(uint32_t(data));
            const uint32_t gen = uint32_t(data >> 32) & kGenMask;
            const bool error = (events & EPOLLERR) != 0;
            const bool readable = (events & (EPOLLIN | EPOLLRDHUP | EPOLLHUP)) != 0 || error;
            r.dispatch_io(fd, gen, readable, (events & EPOLLOUT) != 0, error);
            break;
        }
        case kTagTimer:
            r.dispatch_timer(TimerId(data & kPayloadMask));
            break;
        case kTagWake: {
            uint64_t count;
            [[maybe_unused]] ssize_t rd = ::read(wake_fd, &count, sizeof count);
            r.dispatch_wakeup();
            break;
        }
        default:
            break;
        }
    }
}

}  // namespace babo
