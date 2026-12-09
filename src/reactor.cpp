#include "reactor.h"

#include "reactor_backend.h"

#include <stdexcept>

namespace babo {

Reactor::Reactor() : be_(std::make_unique<Backend>()) {}

Reactor::~Reactor() {
    for (auto& [id, t] : timers_) be_->remove_timer(id, t->fd);
}

void Reactor::watch(int fd, Handler* h, bool want_write) {
    if (watches_.count(fd)) throw std::logic_error("Reactor::watch: fd already watched");
    uint32_t gen = next_gen_;
    next_gen_ = (next_gen_ + 1) & kGenMask;
    if (next_gen_ == 0) next_gen_ = 1;
    watches_[fd] = Watch{h, gen, want_write};
    be_->add(fd, gen, want_write);
}

void Reactor::set_write(int fd, bool want_write) {
    auto it = watches_.find(fd);
    if (it == watches_.end() || it->second.want_write == want_write) return;
    it->second.want_write = want_write;
    be_->modify(fd, it->second.gen, want_write);
}

void Reactor::unwatch(int fd) {
    if (watches_.erase(fd)) be_->remove(fd);
}

Reactor::TimerId Reactor::add_timer(int64_t interval_ns, bool repeat, std::function<void()> cb) {
    TimerId id = next_timer_++;
    int fd = be_->add_timer(id, interval_ns, repeat);
    timers_[id] = std::make_shared<Timer>(Timer{std::move(cb), repeat, fd});
    return id;
}

void Reactor::cancel_timer(TimerId id) {
    auto it = timers_.find(id);
    if (it == timers_.end()) return;
    be_->remove_timer(id, it->second->fd);
    timers_.erase(it);
}

void Reactor::on_each_pass(std::function<void()> cb) { pass_hooks_.push_back(std::move(cb)); }

void Reactor::wakeup() { be_->wakeup(); }

void Reactor::post(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lock(post_mu_);
        posted_.push_back(std::move(fn));
    }
    be_->wakeup();
}

void Reactor::run_once(int timeout_ms) {
    be_->wait(*this, timeout_ms);
    for (auto& hook : pass_hooks_) hook();
}

void Reactor::dispatch_io(int fd, uint32_t gen, bool readable, bool writable, bool error) {
    // An earlier handler in this same batch may have unwatched this fd (and a
    // new socket may even have reused the number): only deliver the event if
    // the registration it was raised for still exists.
    auto it = watches_.find(fd);
    if (it == watches_.end() || it->second.gen != gen) return;
    it->second.handler->on_io(readable, writable, error);
}

void Reactor::dispatch_timer(TimerId id) {
    auto it = timers_.find(id);
    if (it == timers_.end()) return;  // cancelled earlier in this batch
    std::shared_ptr<Timer> t = it->second;  // keeps the callback alive even if it cancels itself
    be_->ack_timer(t->fd);
    if (!t->repeat) {
        be_->remove_timer(id, t->fd);
        timers_.erase(it);
    }
    t->cb();
}

void Reactor::dispatch_wakeup() {
    std::vector<std::function<void()>> todo;
    {
        std::lock_guard<std::mutex> lock(post_mu_);
        todo.swap(posted_);
    }
    for (auto& fn : todo) fn();
    // Pass hooks (e.g. draining the action queue) run right after this batch.
}

}  // namespace babo
