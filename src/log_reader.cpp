#include "log_reader.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>

namespace babo {

namespace {
constexpr size_t kInitialBuffer = 1 << 20;
}  // namespace

LogReader::LogReader(const std::string& path) : buf_(kInitialBuffer) {
    fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd_ < 0) throw std::runtime_error("open " + path + ": " + std::strerror(errno));
}

LogReader::~LogReader() {
    if (fd_ >= 0) ::close(fd_);
}

bool LogReader::read_more() {
    // Compact: move the unconsumed tail (a partial record) to the front.
    // Source and destination can overlap, so this must be memmove, not memcpy.
    if (begin_ > 0) {
        std::memmove(buf_.data(), buf_.data() + begin_, end_ - begin_);
        end_ -= begin_;
        begin_ = 0;
    }
    // Never fill the last kPayloadPadding bytes, so any record (which ends at
    // or before end_) is followed by that many readable bytes.
    if (buf_.size() - end_ <= kPayloadPadding) buf_.resize(buf_.size() * 2);  // big record

    ssize_t n;
    do {
        n = ::read(fd_, buf_.data() + end_, buf_.size() - end_ - kPayloadPadding);
    } while (n < 0 && errno == EINTR);
    if (n < 0) throw std::runtime_error(std::string("log read: ") + std::strerror(errno));
    end_ += size_t(n);
    return n > 0;
}

bool LogReader::next(Record& rec) {
    if (!magic_checked_) {
        while (end_ - begin_ < sizeof kLogMagic) {
            if (!read_more()) return false;
        }
        if (std::memcmp(buf_.data() + begin_, kLogMagic, sizeof kLogMagic) == 0) {
            header_size_ = sizeof(RecordHeader);
        } else if (std::memcmp(buf_.data() + begin_, kLogMagicV1, sizeof kLogMagicV1) == 0) {
            header_size_ = kRecordHeaderSizeV1;
        } else {
            throw std::runtime_error("not a babobot log");
        }
        begin_ += sizeof kLogMagic;
        magic_checked_ = true;
    }

    while (end_ - begin_ < header_size_) {
        if (!read_more()) return false;
    }
    RecordHeader h{};  // version 1 headers leave kt = 0
    std::memcpy(&h, buf_.data() + begin_, header_size_);  // records aren't aligned
    if (h.len > kMaxPayload) throw std::runtime_error("corrupt log: record too large");

    const size_t total = header_size_ + h.len;
    while (end_ - begin_ < total) {
        if (!read_more()) return false;  // writer is mid-record; try again later
    }

    rec.t = h.t;
    rec.kt = h.kt;
    rec.type = EventType(h.type);
    rec.op = h.op;
    rec.conn = h.conn;
    rec.payload = std::string_view(buf_.data() + begin_ + header_size_, h.len);
    begin_ += total;
    ++records_;
    bytes_ += total;
    return true;
}

}  // namespace babo
