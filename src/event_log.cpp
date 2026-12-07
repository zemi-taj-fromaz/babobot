#include "event_log.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <ctime>
#include <stdexcept>

namespace babo {

int64_t wall_ns() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return int64_t(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

namespace {

void escape_into(std::string& s, std::string_view v) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (unsigned char c : v) {
        switch (c) {
        case '"': s += "\\\""; break;
        case '\\': s += "\\\\"; break;
        case '\n': s += "\\n"; break;
        case '\r': s += "\\r"; break;
        case '\t': s += "\\t"; break;
        default:
            if (c < 0x20) {
                s += "\\u00";
                s += kHex[c >> 4];
                s += kHex[c & 0xf];
            } else {
                s += char(c);
            }
        }
    }
}

}  // namespace

LogLine::LogLine(int64_t t, std::string_view type) {
    s_.reserve(256);
    s_ += "{\"t\":";
    s_ += std::to_string(t);
    s_ += ",\"type\":\"";
    escape_into(s_, type);
    s_ += '"';
}

LogLine& LogLine::field(std::string_view key, std::string_view value) {
    s_ += ",\"";
    escape_into(s_, key);
    s_ += "\":\"";
    escape_into(s_, value);
    s_ += '"';
    return *this;
}

LogLine& LogLine::field(std::string_view key, int64_t value) {
    s_ += ",\"";
    escape_into(s_, key);
    s_ += "\":";
    s_ += std::to_string(value);
    return *this;
}

std::string LogLine::finish() {
    s_ += "}\n";
    return std::move(s_);
}

EventLog::EventLog(const std::string& path) {
    fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd_ < 0) {
        throw std::runtime_error("open " + path + ": " + std::strerror(errno));
    }
}

EventLog::~EventLog() {
    if (fd_ >= 0) ::close(fd_);
}

void EventLog::append(const std::string& line) {
    // No fsync: the data reaches the OS page cache immediately (visible to a
    // tailing reader, survives a process crash), not necessarily the disk.
    const char* p = line.data();
    size_t n = line.size();
    while (n > 0) {
        ssize_t w = ::write(fd_, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error(std::string("event log write: ") + std::strerror(errno));
        }
        p += w;
        n -= size_t(w);
    }
}

}  // namespace babo
