#pragma once

// Event types, clocks, and the legacy single-file log format.
//
// babobot records into the mmap event queue (event_queue.h). The single-file
// format below (EventLog writes it, LogReader reads it) is kept so older
// recordings stay readable, and as the baseline in tests/queue_test.cpp.
//
// Legacy file layout (version 2):
//   8-byte magic "BABOLOG2"
//   then records back to back, no padding:
//     u32 len     payload length in bytes
//     u8  type    EventType
//     u8  op      WebSocket opcode for ws_in / ws_out, otherwise 0
//     u16 conn    connection id (0 = not tied to a connection)
//     i64 t       local wall-clock timestamp, ns since the Unix epoch
//     i64 kt      kernel receive timestamp (same clock) of the packet that
//                 completed this event, 0 if unknown (step 8, see connection.cpp)
//     len bytes   payload
//   Integers are little-endian (native on x86-64 and arm64).
//   t - kt = how long the data waited in the kernel before we logged it.
//
// Version 1 ("BABOLOG1") had a 16-byte header without kt; LogReader still
// reads it (kt = 0).
//
// Payloads:
//   ws_in / ws_out, http_request / http_response: the raw bytes, exactly as
//     received or sent (no escaping, no copying into strings)
//   action_out: format_action() text (action.h)
//   everything else: short "key=value" text; a free-text "reason=" is last
//
// Rules (yenwod step 1): incoming events are appended as soon as they are
// seen, outgoing events BEFORE they are sent. Each record goes out in one
// writev() on an O_APPEND fd, and the length prefix lets a reader tailing the
// file tell a complete record from one that is still being written.

#include <sys/uio.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace babo {

// Wall-clock time in ns. Used for log timestamps. Only the networking edge
// may call this; the state machine must take time from events instead.
int64_t wall_ns();

// Monotonic time in ns: never jumps (NTP corrections, laptop sleep), so it is
// what timeouts and intervals must be measured with. Not related to the
// calendar; only differences are meaningful.
int64_t mono_ns();

enum class EventType : uint8_t {
    SessionStart = 1,
    SessionEnd = 2,
    TcpConnecting = 10,
    TcpConnect = 11,
    TcpOpen = 12,
    TcpClose = 13,
    ConnectFailed = 14,
    TcpAttemptFailed = 15,  // one address failed; the connection tries the next one
    DnsResolved = 16,
    TlsOpen = 20,
    HttpRequest = 30,
    HttpResponse = 31,
    WsOpen = 40,
    WsIn = 41,
    WsOut = 42,
    ActionOut = 50,  // an action taken from the state machine, logged BEFORE it is sent
    Timer = 60,      // 1-second tick, so the state machine can act when nothing else happens
};

const char* event_type_name(EventType t);

inline constexpr char kLogMagic[8] = {'B', 'A', 'B', 'O', 'L', 'O', 'G', '2'};
inline constexpr char kLogMagicV1[8] = {'B', 'A', 'B', 'O', 'L', 'O', 'G', '1'};
inline constexpr uint32_t kMaxPayload = 64u * 1024 * 1024;

struct RecordHeader {
    uint32_t len;
    uint8_t type;
    uint8_t op;
    uint16_t conn;
    int64_t t;
    int64_t kt;
};
static_assert(sizeof(RecordHeader) == 24);
static_assert(offsetof(RecordHeader, t) == 8);
static_assert(offsetof(RecordHeader, kt) == 16);

inline constexpr size_t kRecordHeaderSizeV1 = 16;  // same fields without kt

class EventLog {
public:
    // Creates the file (writing the magic) or appends to an existing log.
    explicit EventLog(const std::string& path);
    ~EventLog();
    EventLog(const EventLog&) = delete;
    EventLog& operator=(const EventLog&) = delete;

    // Appends one record stamped with the current wall-clock time and
    // returns that timestamp. `kt`: kernel receive time of the data that
    // completed this event (incoming events only), 0 if unknown.
    int64_t append(EventType type, uint16_t conn, std::string_view payload = {}, uint8_t op = 0, int64_t kt = 0);

private:
    void write_all(iovec* iov, int count);
    int fd_ = -1;
};

}  // namespace babo
