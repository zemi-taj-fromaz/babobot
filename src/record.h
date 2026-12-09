#pragma once

// One event as read back from the event queue (or a legacy log file).

#include "event_log.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace babo {

// Every payload handed out by a tailer is followed by at least this many
// readable bytes. SIMD parsers (simdjson) read past the end of their input in
// 64-byte blocks; with this guarantee they can parse in place, without a copy.
inline constexpr size_t kPayloadPadding = 64;

struct Record {
    int64_t t;   // local wall-clock time when the event was appended
    int64_t kt;  // kernel receive timestamp of the data that completed it, 0 if unknown
    EventType type;
    uint8_t op;
    uint16_t conn;
    std::string_view payload;  // points into the tailer's memory; valid until its next call
};

}  // namespace babo
