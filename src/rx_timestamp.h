#pragma once

// Kernel receive timestamps (yenwod step 8).
//
// The kernel notes when each packet arrived (software timestamp, taken in the
// network stack; with supporting NICs also a hardware timestamp). Reading it
// with recvmsg() next to the data shows how long the data waited in the
// socket buffer before our loop picked it up.
//
// Linux: SO_TIMESTAMPING with SOF_TIMESTAMPING_RX_SOFTWARE. For TCP, recvmsg()
//   returns the timestamp of the most recent packet included in that read
//   (struct scm_timestamping, ts[0] = software, CLOCK_REALTIME).
// macOS: no receive timestamps for TCP (SO_TIMESTAMP is accepted but only
//   delivered for UDP; checked on 2026-12-09), so kt stays 0.
//
// TODO(server): hardware timestamps (SOF_TIMESTAMPING_RX_HARDWARE |
// SOF_TIMESTAMPING_RAW_HARDWARE, ts[2]) where the NIC supports them.

#include <sys/socket.h>
#include <sys/types.h>

#include <cstdint>
#include <cstring>

#ifdef __linux__
#include <linux/errqueue.h>
#include <linux/net_tstamp.h>
#endif

namespace babo {

// Returns false if the OS can't timestamp received TCP data.
inline bool enable_rx_timestamps(int fd) {
#ifdef __linux__
    int flags = SOF_TIMESTAMPING_RX_SOFTWARE | SOF_TIMESTAMPING_SOFTWARE;
    return setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPING, &flags, sizeof flags) == 0;
#else
    (void)fd;
    return false;
#endif
}

// recv() that also returns the kernel receive timestamp in `kt` (ns,
// CLOCK_REALTIME), or 0 when there is none.
inline ssize_t recv_with_timestamp(int fd, char* buf, size_t len, int64_t& kt) {
    kt = 0;
    iovec iov{buf, len};
    alignas(cmsghdr) char control[256];
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    ssize_t n = ::recvmsg(fd, &msg, 0);
    if (n <= 0) return n;  // control data is only meaningful on success
#ifdef __linux__
    for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_TIMESTAMPING) {
            scm_timestamping ts;
            std::memcpy(&ts, CMSG_DATA(c), sizeof ts);
            kt = int64_t(ts.ts[0].tv_sec) * 1'000'000'000 + ts.ts[0].tv_nsec;
        }
    }
#endif
    return n;
}

}  // namespace babo
