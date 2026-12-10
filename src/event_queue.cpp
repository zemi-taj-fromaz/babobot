#include "event_queue.h"

#include "log_reader.h"

#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace babo {

namespace {

constexpr char kSegMagic[8] = {'B', 'A', 'B', 'O', 'Q', '0', '0', '1'};
constexpr size_t kSegHeader = 64;
constexpr size_t kMsgFixed = 24;              // header word, type/op/conn, t, kt
constexpr uint32_t kFlagEof = 0x80000000u;    // segment full: continue in the next file
constexpr uint32_t kFlagEnd = 0x40000000u;    // queue closed
constexpr size_t kTouchAhead = size_t(8) << 20;            // pre-touched distance ahead of the writer
constexpr auto kToucherIdle = std::chrono::microseconds(200);  // pre-toucher sleep when there's nothing to do
constexpr size_t kReaderTouchAhead = size_t(4) << 20;          // the tailer's own touch-ahead distance
// A tailer touches pages only while it waits for data, one page per check,
// so a message that arrives meanwhile waits for at most one page fault.
// (Touching right after returning a message put the fault on the next
// message's path: reader p99 went from 0.12 to 1 us.)
constexpr size_t kReaderTouchIdle = 1;
constexpr size_t kPage = 4096;
constexpr int kSpinsBeforeSleep = 2000;
constexpr auto kIdleSleep = std::chrono::microseconds(100);

size_t align8(size_t n) { return (n + 7) & ~size_t(7); }

// The header word is the only thing writer and readers synchronize on.
void publish(char* p, uint32_t v) { __atomic_store_n(reinterpret_cast<uint32_t*>(p), v, __ATOMIC_RELEASE); }
uint32_t observe(const char* p) { return __atomic_load_n(reinterpret_cast<const uint32_t*>(p), __ATOMIC_ACQUIRE); }

[[noreturn]] void fail(const std::string& what) { throw std::runtime_error(what + ": " + std::strerror(errno)); }

std::string segment_path(const std::string& dir, uint32_t n) {
    char name[32];
    std::snprintf(name, sizeof name, "/%05u.babq", n);
    return dir + name;
}

bool is_directory(const std::string& path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// One memory-mapped segment file.
struct Segment {
    int fd = -1;
    char* base = nullptr;
    size_t size = 0;
    uint32_t number = 0;

    Segment() = default;
    Segment(const Segment&) = delete;
    Segment& operator=(const Segment&) = delete;
    Segment(Segment&& o) noexcept { *this = std::move(o); }
    Segment& operator=(Segment&& o) noexcept {
        if (this != &o) {
            release();
            fd = o.fd;
            base = o.base;
            size = o.size;
            number = o.number;
            o.fd = -1;
            o.base = nullptr;
        }
        return *this;
    }
    ~Segment() { release(); }

    void release() {
        if (base) ::munmap(base, size);
        if (fd >= 0) ::close(fd);
        base = nullptr;
        fd = -1;
    }
};

Segment create_segment(const std::string& dir, uint32_t n, size_t size) {
    const std::string path = segment_path(dir, n);
    Segment s;
    s.fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (s.fd < 0) fail("create " + path);
    // Sparse file: disk blocks are only allocated as pages are first written.
    if (::ftruncate(s.fd, off_t(size)) != 0) fail("ftruncate " + path);
    void* m = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, s.fd, 0);
    if (m == MAP_FAILED) fail("mmap " + path);
    s.base = static_cast<char*>(m);
    s.size = size;
    s.number = n;
    std::memcpy(s.base, kSegMagic, sizeof kSegMagic);
    std::memcpy(s.base + 8, &n, 4);
    const uint64_t size64 = size;
    std::memcpy(s.base + 16, &size64, 8);
    return s;
}

// Read-only mapping of an existing segment. False if it doesn't exist.
bool open_segment(const std::string& dir, uint32_t n, Segment& out) {
    const std::string path = segment_path(dir, n);
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return false;
        fail("open " + path);
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        ::close(fd);
        fail("fstat " + path);
    }
    if (size_t(st.st_size) < kSegHeader) {
        ::close(fd);
        throw std::runtime_error(path + ": too small for a queue segment");
    }
    void* m = ::mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        ::close(fd);
        fail("mmap " + path);
    }
    Segment s;
    s.fd = fd;
    s.base = static_cast<char*>(m);
    s.size = size_t(st.st_size);
    s.number = n;
    if (std::memcmp(s.base, kSegMagic, sizeof kSegMagic) != 0) {
        throw std::runtime_error(path + " is not a babobot queue segment");
    }
    out = std::move(s);
    return true;
}

}  // namespace

// ---- appender -------------------------------------------------------------------
//
// Two threads:
//   the writer (the caller of append(), the networking thread) only copies
//     messages into pages that are already mapped and touched, and at a
//     roll-over takes a segment that is already prepared
//   the pre-toucher (a background thread owned by the appender) does
//     everything slow, ahead of time:
//       - touches pages 8 MB ahead of the writer, so the first write to a page
//         (a page fault, and in a sparse file a disk block allocation) happens
//         here instead of in append()
//       - once the writer is half way through a segment, creates, maps and
//         touches the next one
//       - unmaps segments the writer has finished with (munmap is a system call)
// If the pre-toucher ever falls behind, nothing breaks: the writer takes the
// page fault itself, or creates the next segment itself.
//
// Touching is an atomic compare-and-swap 0 -> 0 on the first word of a page
// (as Chronicle Queue's pretoucher does). It needs write access, so it faults
// the page in for writing, but it can never change data: if the writer has
// already written there the comparison fails and nothing is stored. A plain
// store of 0 could overwrite a message the writer just wrote.

namespace {

bool touch_pages(char* base, size_t size, size_t& next_page, size_t until) {
    until = std::min(size, until);
    bool did = false;
    while (next_page * kPage < until) {
        uint32_t expected = 0;
        __atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(base + next_page * kPage), &expected, 0u, false,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        ++next_page;
        did = true;
    }
    return did;
}

// Linux: keep the segment in RAM (no swapping out). Needs RLIMIT_MEMLOCK
// (ulimit -l) of at least the segment size; best effort, warns once.
void lock_in_memory(const Segment& s) {
#ifdef __linux__
    static std::atomic<bool> warned{false};
    if (::mlock(s.base, s.size) != 0 && !warned.exchange(true)) {
        std::fprintf(stderr, "warning: mlock of queue segment failed (%s); raise `ulimit -l` to keep it in RAM\n",
                     std::strerror(errno));
    }
#else
    (void)s;
#endif
}

}  // namespace

struct EventAppender::Impl {
    std::string dir;
    size_t segment_size;
    std::unique_ptr<Segment> seg;  // the segment being written (writer thread only)
    size_t pos = kSegHeader;       // where the next header word goes
    bool closed = false;

    // Shared with the pre-toucher.
    std::atomic<size_t> writer_pos{kSegHeader};  // hot: one relaxed store per append
    std::mutex mu;                               // everything below: rare (roll-overs)
    std::condition_variable cv;
    char* cur_base = nullptr;  // the writer's current segment, for touching
    size_t cur_size = 0;
    uint32_t cur_number = 0;
    std::unique_ptr<Segment> ready;                 // next segment, prepared in advance
    bool preparing = false;                         // the pre-toucher is creating `ready` right now
    // Highest segment number already created or being created. Whoever
    // creates a segment (pre-toucher or, as a fallback, the writer) claims its
    // number here first, under `mu`, so the same file is never created twice.
    uint32_t next_claimed = 0;
    std::vector<std::unique_ptr<Segment>> retired;  // finished segments, unmapped by the pre-toucher
    bool stop = false;
    std::thread toucher;

    Impl(const std::string& d, size_t size) : dir(d), segment_size(size) {
        if (size < kSegHeader + kMsgFixed + 8 + kPayloadPadding) throw std::invalid_argument("segment too small");
        if (::mkdir(dir.c_str(), 0755) != 0) fail("create queue directory " + dir + " (it must not exist yet)");
        seg = std::make_unique<Segment>(create_segment(dir, 0, segment_size));
        lock_in_memory(*seg);
        size_t first = 0;
        touch_pages(seg->base, seg->size, first, kTouchAhead);  // at startup, before any message
        cur_base = seg->base;
        cur_size = seg->size;
        cur_number = seg->number;
        toucher = std::thread([this, first] { run_toucher(first); });
    }

    ~Impl() {
        close();
        {
            std::lock_guard<std::mutex> lock(mu);
            stop = true;
        }
        cv.notify_all();
        toucher.join();
    }

    int64_t append(EventType type, uint16_t conn, std::string_view payload, uint8_t op, int64_t kt) {
        if (closed) throw std::logic_error("append to a closed queue");
        if (payload.size() > kMaxQueuePayload) throw std::runtime_error("event payload too large");
        const size_t need = align8(kMsgFixed + payload.size());
        // Room for the message, then 8 bytes for the next header word (EOF/END
        // marker), then the padding readers may read past the payload.
        if (pos + need + 8 + kPayloadPadding > seg->size) roll(need);

        char* p = seg->base + pos;
        const int64_t t = wall_ns();
        p[4] = char(type);
        p[5] = char(op);
        std::memcpy(p + 6, &conn, 2);
        std::memcpy(p + 8, &t, 8);
        std::memcpy(p + 16, &kt, 8);
        std::memcpy(p + kMsgFixed, payload.data(), payload.size());
        publish(p, uint32_t(kMsgFixed + payload.size()));  // LAST: now the message is visible

        pos += need;
        writer_pos.store(pos, std::memory_order_relaxed);  // tells the pre-toucher how far to stay ahead
        return t;
    }

    void roll(size_t need) {
        if (kSegHeader + need + 8 + kPayloadPadding > segment_size) {
            throw std::runtime_error("event larger than a queue segment");
        }
        std::unique_ptr<Segment> next;
        {
            std::unique_lock<std::mutex> lock(mu);
            // Normally `ready` was prepared long ago. If the pre-toucher is in
            // the middle of preparing it, wait for that rather than racing it.
            cv.wait(lock, [this] { return ready != nullptr || !preparing; });
            next = std::move(ready);
            if (!next) next_claimed = seg->number + 1;  // nobody prepared it: the writer claims it
        }
        if (!next) {  // the pre-toucher fell behind: do it here (slow, but correct)
            next = std::make_unique<Segment>(create_segment(dir, seg->number + 1, segment_size));
        }
        // The next segment exists before EOF is published, so a tailer that
        // sees EOF can always open it.
        publish(seg->base + pos, kFlagEof);
        {
            std::lock_guard<std::mutex> lock(mu);
            retired.push_back(std::move(seg));  // unmapped by the pre-toucher, not here
            cur_base = next->base;
            cur_size = next->size;
            cur_number = next->number;
        }
        seg = std::move(next);
        pos = kSegHeader;
        writer_pos.store(pos, std::memory_order_relaxed);
    }

    void close() {
        if (closed) return;
        publish(seg->base + pos, kFlagEnd);
        closed = true;
    }

    void run_toucher(size_t first_touched_page) {
        // Ctrl+C must reach the networking thread, not this one.
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGINT);
        sigaddset(&set, SIGTERM);
        pthread_sigmask(SIG_BLOCK, &set, nullptr);

        uint32_t number = cur_number;  // the segment being touched
        char* base = cur_base;
        size_t size = cur_size;
        size_t next_page = first_touched_page;
        uint32_t prepared_number = UINT32_MAX;  // pages of a prepared segment touched in advance
        size_t prepared_pages = 0;

        for (;;) {
            std::vector<std::unique_ptr<Segment>> unmap;
            bool prepare = false;
            uint32_t prepare_number = 0;
            {
                std::lock_guard<std::mutex> lock(mu);
                if (stop) return;
                if (cur_number != number) {  // the writer moved to another segment
                    number = cur_number;
                    base = cur_base;
                    size = cur_size;
                    next_page = number == prepared_number ? prepared_pages : 0;
                }
                unmap.swap(retired);
                if (!ready && !preparing && next_claimed == number &&
                    writer_pos.load(std::memory_order_relaxed) > size / 2) {
                    preparing = true;
                    prepare = true;
                    prepare_number = number + 1;
                    next_claimed = prepare_number;
                }
            }
            const bool unmapped = !unmap.empty();
            unmap.clear();  // munmap happens here, off the writer's thread

            const bool touched = touch_pages(base, size, next_page,
                                             writer_pos.load(std::memory_order_relaxed) + kTouchAhead);

            if (prepare) {
                std::unique_ptr<Segment> s;
                try {
                    s = std::make_unique<Segment>(create_segment(dir, prepare_number, segment_size));
                    lock_in_memory(*s);
                    size_t pages = 0;
                    touch_pages(s->base, s->size, pages, kTouchAhead);
                    prepared_number = prepare_number;
                    prepared_pages = pages;
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "queue pre-toucher: %s\n", e.what());  // the writer will try itself
                    s.reset();
                }
                {
                    std::lock_guard<std::mutex> lock(mu);
                    ready = std::move(s);
                    preparing = false;
                }
                cv.notify_all();
            }

            if (!touched && !prepare && !unmapped) {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait_for(lock, kToucherIdle, [this] { return stop; });
            }
        }
    }
};

EventAppender::EventAppender(const std::string& dir, size_t segment_size)
    : impl_(std::make_unique<Impl>(dir, segment_size)) {}

EventAppender::~EventAppender() = default;  // Impl's destructor closes the queue and stops the pre-toucher

int64_t EventAppender::append(EventType type, uint16_t conn, std::string_view payload, uint8_t op, int64_t kt) {
    return impl_->append(type, conn, payload, op, kt);
}

void EventAppender::close() { impl_->close(); }

const std::string& EventAppender::path() const { return impl_->dir; }

// ---- tailers --------------------------------------------------------------------

struct EventTailer::Impl {
    virtual ~Impl() = default;
    virtual bool next(Record& rec) = 0;
    uint64_t records = 0;
    uint64_t bytes = 0;
    size_t incomplete = 0;
};

namespace {

// Why a tailer touches pages too, even in the writer's process: page tables
// map VIRTUAL addresses. The tailer maps the segment files itself (it only
// knows the queue's path, so the same code works for replay and for other
// processes), which puts the same physical pages at a second range of
// addresses. The pre-toucher faulted in the writer's range only, so the
// tailer's first read of each page through its own range is a (minor) page
// fault: the page is already in RAM, the kernel just adds the page-table
// entry. Touching ahead takes those faults while waiting for data, not while
// handing out a message.
class QueueTailer final : public EventTailer::Impl {
public:
    QueueTailer(const std::string& dir, EventTailer::Mode mode, EventTailer::Wait wait)
        : dir_(dir), mode_(mode), wait_(wait) {
        if (!open_segment(dir_, 0, seg_)) throw std::runtime_error(dir_ + ": not a queue (no 00000.babq)");
    }

    bool next(Record& rec) override {
        if (done_) return false;
        int idle = 0;
        for (;;) {
            if (pos_ + 4 > seg_.size) throw std::runtime_error("corrupt queue: past the end of a segment");
            const uint32_t h = observe(seg_.base + pos_);

            if (h == 0) {  // nothing (yet)
                if (mode_ == EventTailer::Mode::Finished) {
                    incomplete = trailing_bytes();
                    done_ = true;
                    return false;
                }
                if (touch_ahead(kReaderTouchIdle)) continue;  // use the wait: fault pages in ahead
                if (wait_ == EventTailer::Wait::SpinThenSleep && ++idle > kSpinsBeforeSleep) {
                    std::this_thread::sleep_for(kIdleSleep);
                }
                continue;
            }
            if (h == kFlagEnd) {
                done_ = true;
                return false;
            }
            if (h == kFlagEof) {
                Segment next;
                if (!open_segment(dir_, seg_.number + 1, next)) {
                    throw std::runtime_error("corrupt queue: segment " + std::to_string(seg_.number + 1) + " missing");
                }
                seg_ = std::move(next);
                pos_ = kSegHeader;
                touched_page_ = 0;
                continue;
            }
            if (h < kMsgFixed || pos_ + align8(h) > seg_.size) throw std::runtime_error("corrupt queue: bad header");

            const char* p = seg_.base + pos_;
            rec.type = EventType(uint8_t(p[4]));
            rec.op = uint8_t(p[5]);
            std::memcpy(&rec.conn, p + 6, 2);
            std::memcpy(&rec.t, p + 8, 8);
            std::memcpy(&rec.kt, p + 16, 8);
            rec.payload = std::string_view(p + kMsgFixed, h - kMsgFixed);
            pos_ += align8(h);
            ++records;
            bytes += align8(h);
            return true;
        }
    }

private:
    // Reads the first word of up to `max_pages` pages ahead of the read
    // position (an atomic load: the writer may be writing there). Returns
    // true if it touched anything.
    bool touch_ahead(size_t max_pages) {
        const size_t until = std::min(seg_.size, pos_ + kReaderTouchAhead);
        bool did = false;
        while (max_pages-- > 0 && touched_page_ * kPage < until) {
            (void)__atomic_load_n(reinterpret_cast<const uint32_t*>(seg_.base + touched_page_ * kPage),
                                  __ATOMIC_RELAXED);
            ++touched_page_;
            did = true;
        }
        return did;
    }

    // After the last complete message: anything non-zero means the writer
    // died while copying a message whose header it never published.
    size_t trailing_bytes() const {
        const size_t limit = std::min(seg_.size - pos_, size_t(1) << 16);
        size_t last = 0;
        for (size_t i = 0; i < limit; ++i) {
            if (seg_.base[pos_ + i] != 0) last = i + 1;
        }
        return last;
    }

    std::string dir_;
    EventTailer::Mode mode_;
    EventTailer::Wait wait_;
    Segment seg_;
    size_t pos_ = kSegHeader;
    size_t touched_page_ = 0;  // pages of seg_ below this were touched through our own mapping
    bool done_ = false;
};

// Legacy single-file logs (BABOLOG1/2), finished recordings only.
class FileTailer final : public EventTailer::Impl {
public:
    explicit FileTailer(const std::string& path) : reader_(path) {}

    bool next(Record& rec) override {
        if (reader_.next(rec)) {
            records = reader_.records_read();
            bytes = reader_.bytes_read();
            return true;
        }
        incomplete = reader_.pending_bytes();
        return false;
    }

private:
    LogReader reader_;
};

}  // namespace

EventTailer::EventTailer(const std::string& path, Mode mode, Wait wait) {
    if (is_directory(path)) {
        impl_ = std::make_unique<QueueTailer>(path, mode, wait);
    } else if (mode == Mode::Finished) {
        impl_ = std::make_unique<FileTailer>(path);
    } else {
        throw std::runtime_error(path + ": legacy log files can only be read when finished");
    }
}

EventTailer::~EventTailer() = default;

bool EventTailer::next(Record& rec) { return impl_->next(rec); }
uint64_t EventTailer::records_read() const { return impl_->records; }
uint64_t EventTailer::bytes_read() const { return impl_->bytes; }
size_t EventTailer::incomplete_tail() const { return impl_->incomplete; }

}  // namespace babo
