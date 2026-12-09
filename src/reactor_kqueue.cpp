// Reactor backend for macOS / BSD: kqueue.
//
// kqueue is more general than epoll: besides sockets (EVFILT_READ /
// EVFILT_WRITE) it has kernel timers (EVFILT_TIMER) and user-triggered events
// (EVFILT_USER) built in, so no extra file descriptors are needed for them.

#include "reactor_backend.h"

#include <sys/event.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>

namespace babo {

namespace {

constexpr uintptr_t kWakeIdent = 0;
constexpr int kMaxEvents = 64;

void* to_udata(uint32_t gen) { return reinterpret_cast<void*>(uintptr_t(gen)); }
uint32_t from_udata(void* p) { return uint32_t(reinterpret_cast<uintptr_t>(p)); }

void apply(int kq, struct kevent* changes, int n) {
    // Applied one by one so one failure (e.g. deleting a filter that is
    // already gone) doesn't hide the others.
    for (int i = 0; i < n; ++i) {
        if (kevent(kq, &changes[i], 1, nullptr, 0, nullptr) < 0 && errno != ENOENT) {
            throw std::runtime_error(std::string("kevent: ") + std::strerror(errno));
        }
    }
}

}  // namespace

Reactor::Backend::Backend() {
    poll_fd = kqueue();
    if (poll_fd < 0) throw std::runtime_error(std::string("kqueue: ") + std::strerror(errno));
    struct kevent ev;
    EV_SET(&ev, kWakeIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    apply(poll_fd, &ev, 1);
}

Reactor::Backend::~Backend() { ::close(poll_fd); }

void Reactor::Backend::add(int fd, uint32_t gen, bool want_write) {
    struct kevent ch[2];
    EV_SET(&ch[0], fd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, to_udata(gen));
    EV_SET(&ch[1], fd, EVFILT_WRITE, EV_ADD | (want_write ? EV_ENABLE : EV_DISABLE), 0, 0, to_udata(gen));
    apply(poll_fd, ch, 2);
}

void Reactor::Backend::modify(int fd, uint32_t gen, bool want_write) {
    struct kevent ch;
    EV_SET(&ch, fd, EVFILT_WRITE, want_write ? EV_ENABLE : EV_DISABLE, 0, 0, to_udata(gen));
    apply(poll_fd, &ch, 1);
}

void Reactor::Backend::remove(int fd) {
    struct kevent ch[2];
    EV_SET(&ch[0], fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
    EV_SET(&ch[1], fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
    apply(poll_fd, ch, 2);
}

int Reactor::Backend::add_timer(TimerId id, int64_t interval_ns, bool repeat) {
    struct kevent ch;
    EV_SET(&ch, uintptr_t(id), EVFILT_TIMER, EV_ADD | EV_ENABLE | (repeat ? 0 : EV_ONESHOT), NOTE_NSECONDS,
           interval_ns, nullptr);
    apply(poll_fd, &ch, 1);
    return -1;
}

void Reactor::Backend::remove_timer(TimerId id, int /*fd*/) {
    struct kevent ch;
    EV_SET(&ch, uintptr_t(id), EVFILT_TIMER, EV_DELETE, 0, 0, nullptr);
    apply(poll_fd, &ch, 1);  // ENOENT (one-shot already gone) is ignored
}

void Reactor::Backend::ack_timer(int /*fd*/) {}

void Reactor::Backend::wakeup() {
    struct kevent ev;
    EV_SET(&ev, kWakeIdent, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    kevent(poll_fd, &ev, 1, nullptr, 0, nullptr);  // thread-safe
}

void Reactor::Backend::wait(Reactor& r, int timeout_ms) {
    struct kevent evs[kMaxEvents];
    timespec ts{};
    timespec* tsp = nullptr;
    if (timeout_ms >= 0) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = long(timeout_ms % 1000) * 1'000'000;
        tsp = &ts;
    }
    int n = kevent(poll_fd, nullptr, 0, evs, kMaxEvents, tsp);
    if (n < 0) {
        if (errno == EINTR) return;  // a signal (Ctrl+C): let the caller check its flag
        throw std::runtime_error(std::string("kevent wait: ") + std::strerror(errno));
    }
    for (int i = 0; i < n; ++i) {
        const struct kevent& ev = evs[i];
        const bool error = (ev.flags & EV_ERROR) != 0;
        switch (ev.filter) {
        case EVFILT_READ:  // EV_EOF also arrives here: recv() will then report it
            r.dispatch_io(int(ev.ident), from_udata(ev.udata), true, false, error);
            break;
        case EVFILT_WRITE:
            r.dispatch_io(int(ev.ident), from_udata(ev.udata), false, true, error);
            break;
        case EVFILT_TIMER:
            r.dispatch_timer(TimerId(ev.ident));
            break;
        case EVFILT_USER:
            r.dispatch_wakeup();
            break;
        default:
            break;
        }
    }
}

}  // namespace babo
