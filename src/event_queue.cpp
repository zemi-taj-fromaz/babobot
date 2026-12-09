#include "event_queue.h"

#include "log_reader.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <thread>

namespace babo {

namespace {

constexpr char kSegMagic[8] = {'B', 'A', 'B', 'O', 'Q', '0', '0', '1'};
constexpr size_t kSegHeader = 64;
constexpr size_t kMsgFixed = 24;              // header word, type/op/conn, t, kt
constexpr uint32_t kFlagEof = 0x80000000u;    // segment full: continue in the next file
constexpr uint32_t kFlagEnd = 0x40000000u;    // queue closed
constexpr size_t kTouchAhead = size_t(4) << 20;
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

struct EventAppender::Impl {
    std::string dir;
    size_t segment_size;
    Segment seg;
    size_t pos = kSegHeader;  // where the next header word goes
    size_t touched_page = 0;  // pages below this were touched ahead of time
    bool closed = false;

    Impl(const std::string& d, size_t size) : dir(d), segment_size(size) {
        if (size < kSegHeader + kMsgFixed + 8 + kPayloadPadding) throw std::invalid_argument("segment too small");
        if (::mkdir(dir.c_str(), 0755) != 0) fail("create queue directory " + dir + " (it must not exist yet)");
        seg = create_segment(dir, 0, segment_size);
        touch_ahead();
    }

    // The first write to a page costs a page fault (and, in a sparse file, a
    // disk block allocation). Take it here, ahead of the message path. The
    // touched byte is the last one of its page: always beyond everything
    // published, and never part of a header word (those start 8-aligned).
    void touch_ahead() {
        const size_t limit = std::min(seg.size, pos + kTouchAhead);
        while (touched_page * kPage < limit) {
            const size_t last = std::min(seg.size, (touched_page + 1) * kPage) - 1;
            if (last >= pos) __atomic_store_n(seg.base + last, char(0), __ATOMIC_RELAXED);
            ++touched_page;
        }
    }

    int64_t append(EventType type, uint16_t conn, std::string_view payload, uint8_t op, int64_t kt) {
        if (closed) throw std::logic_error("append to a closed queue");
        if (payload.size() > kMaxQueuePayload) throw std::runtime_error("event payload too large");
        const size_t need = align8(kMsgFixed + payload.size());
        // Room for the message, then 8 bytes for the next header word (EOF/END
        // marker), then the padding readers may read past the payload.
        if (pos + need + 8 + kPayloadPadding > seg.size) roll(need);

        char* p = seg.base + pos;
        const int64_t t = wall_ns();
        p[4] = char(type);
        p[5] = char(op);
        std::memcpy(p + 6, &conn, 2);
        std::memcpy(p + 8, &t, 8);
        std::memcpy(p + 16, &kt, 8);
        std::memcpy(p + kMsgFixed, payload.data(), payload.size());
        publish(p, uint32_t(kMsgFixed + payload.size()));  // LAST: now the message is visible

        pos += need;
        touch_ahead();
        return t;
    }

    void roll(size_t need) {
        if (kSegHeader + need + 8 + kPayloadPadding > segment_size) {
            throw std::runtime_error("event larger than a queue segment");
        }
        // Create the next segment BEFORE publishing EOF, so a tailer that sees
        // EOF can always open it.
        Segment next = create_segment(dir, seg.number + 1, segment_size);
        publish(seg.base + pos, kFlagEof);
        seg = std::move(next);
        pos = kSegHeader;
        touched_page = 0;
        touch_ahead();
    }

    void close() {
        if (closed) return;
        publish(seg.base + pos, kFlagEnd);
        closed = true;
    }
};

EventAppender::EventAppender(const std::string& dir, size_t segment_size)
    : impl_(std::make_unique<Impl>(dir, segment_size)) {}

EventAppender::~EventAppender() { impl_->close(); }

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
