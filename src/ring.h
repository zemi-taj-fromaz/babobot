#pragma once

// Fixed-capacity FIFO ring buffer: one array allocated up front, two indices
// that only move forward. push_back / pop_front never allocate and never move
// elements (unlike std::deque, which allocates and frees a block every few
// dozen elements). Single-threaded.

#include <cstddef>
#include <stdexcept>
#include <vector>

namespace babo {

template <typename T>
class Ring {
public:
    explicit Ring(size_t capacity) : slots_(capacity) {}

    bool empty() const { return count_ == 0; }
    size_t size() const { return count_; }
    size_t capacity() const { return slots_.size(); }

    // Throws when full: a full ring is a bug (or a stuck consumer), not
    // something to paper over by allocating.
    void push_back(const T& v) {
        if (count_ == slots_.size()) throw std::length_error("Ring full");
        slots_[(head_ + count_) % slots_.size()] = v;
        ++count_;
    }

    T& front() { return slots_[head_]; }
    const T& front() const { return slots_[head_]; }

    void pop_front() {
        head_ = (head_ + 1) % slots_.size();
        --count_;
    }

private:
    std::vector<T> slots_;  // allocated once, in the constructor
    size_t head_ = 0;       // index of the oldest element
    size_t count_ = 0;
};

}  // namespace babo
