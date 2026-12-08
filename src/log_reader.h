#pragma once

// Reads a binary event log (format in event_log.h), including a log that is
// still being written: next() only returns complete records and simply
// reports "nothing yet" when the writer is mid-record.

#include "event_log.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace babo {

// Every payload returned by LogReader is followed by at least this many
// readable bytes. SIMD parsers (simdjson) read past the end of their input in
// 64-byte blocks; with this guarantee they can parse in place, without a copy.
inline constexpr size_t kPayloadPadding = 64;

struct Record {
    int64_t t;
    EventType type;
    uint8_t op;
    uint16_t conn;
    std::string_view payload;  // points into the reader's buffer
};

class LogReader {
public:
    explicit LogReader(const std::string& path);
    ~LogReader();
    LogReader(const LogReader&) = delete;
    LogReader& operator=(const LogReader&) = delete;

    // Returns true and fills `rec` with the next complete record, or false if
    // there is none yet (end of the file so far). Call again later to pick up
    // records appended in the meantime.
    // rec.payload is only valid until the next call.
    bool next(Record& rec);

private:
    bool read_more();

    int fd_ = -1;
    std::vector<char> buf_;
    size_t begin_ = 0;  // first unconsumed byte
    size_t end_ = 0;    // one past the last byte read
    bool magic_checked_ = false;
};

}  // namespace babo
