#include "event_log.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <bit>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <stdexcept>

static_assert(std::endian::native == std::endian::little, "the log format assumes a little-endian CPU");

namespace babo {

int64_t wall_ns() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return int64_t(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

int64_t mono_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

const char* event_type_name(EventType t) {
    switch (t) {
    case EventType::SessionStart: return "session_start";
    case EventType::SessionEnd: return "session_end";
    case EventType::TcpConnecting: return "tcp_connecting";
    case EventType::TcpConnect: return "tcp_connect";
    case EventType::TcpOpen: return "tcp_open";
    case EventType::TcpClose: return "tcp_close";
    case EventType::ConnectFailed: return "connect_failed";
    case EventType::TcpAttemptFailed: return "tcp_attempt_failed";
    case EventType::DnsResolved: return "dns_resolved";
    case EventType::TlsOpen: return "tls_open";
    case EventType::HttpRequest: return "http_request";
    case EventType::HttpResponse: return "http_response";
    case EventType::WsOpen: return "ws_open";
    case EventType::WsIn: return "ws_in";
    case EventType::WsOut: return "ws_out";
    case EventType::ActionOut: return "action_out";
    case EventType::Timer: return "timer";
    }
    return "unknown";
}

namespace {

[[noreturn]] void fail(const std::string& what) {
    throw std::runtime_error(what + ": " + std::strerror(errno));
}

}  // namespace

EventLog::EventLog(const std::string& path) {
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd_ < 0) fail("open " + path);

    struct stat st {};
    if (::fstat(fd_, &st) != 0) fail("fstat " + path);
    if (st.st_size == 0) {
        iovec iov{const_cast<char*>(kLogMagic), sizeof kLogMagic};
        write_all(&iov, 1);
    } else {
        char magic[sizeof kLogMagic];
        if (::pread(fd_, magic, sizeof magic, 0) != ssize_t(sizeof magic) ||
            std::memcmp(magic, kLogMagic, sizeof magic) != 0) {
            ::close(fd_);
            fd_ = -1;
            throw std::runtime_error(path + " exists and is not a babobot log of the current version");
        }
    }
}

EventLog::~EventLog() {
    if (fd_ >= 0) ::close(fd_);
}

int64_t EventLog::append(EventType type, uint16_t conn, std::string_view payload, uint8_t op, int64_t kt) {
    if (payload.size() > kMaxPayload) throw std::runtime_error("event payload too large");
    RecordHeader h{uint32_t(payload.size()), uint8_t(type), op, conn, wall_ns(), kt};
    // Header and payload leave in a single system call; the kernel copies the
    // payload straight from the caller's buffer into the file.
    iovec iov[2] = {
        {&h, sizeof h},
        {const_cast<char*>(payload.data()), payload.size()},
    };
    write_all(iov, payload.empty() ? 1 : 2);
    return h.t;
}

void EventLog::write_all(iovec* iov, int count) {
    // No fsync: data reaches the OS page cache immediately (visible to a
    // tailing reader, survives a process crash), not necessarily the disk.
    while (count > 0) {
        ssize_t w = ::writev(fd_, iov, count);
        if (w < 0) {
            if (errno == EINTR) continue;
            fail("event log write");
        }
        // Partial write (rare for files, e.g. disk full): skip what was written.
        size_t done = size_t(w);
        while (count > 0 && done >= iov->iov_len) {
            done -= iov->iov_len;
            ++iov;
            --count;
        }
        if (count > 0) {
            iov->iov_base = static_cast<char*>(iov->iov_base) + done;
            iov->iov_len -= done;
        }
    }
}

}  // namespace babo
