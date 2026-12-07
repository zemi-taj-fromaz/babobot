#pragma once

// Append-only event log: one JSON object per line (JSONL).
//
// Rules (yenwod step 1):
//   - every event carries the local timestamp "t" (ns since Unix epoch)
//   - incoming events are appended as soon as they are seen
//   - outgoing events are appended BEFORE they are sent
//   - each line goes out in a single write() on an O_APPEND fd, so a reader
//     tailing the file never sees two events interleaved

#include <cstdint>
#include <string>
#include <string_view>

namespace babo {

// Wall-clock time in ns. Only the networking edge may call this; the state
// machine (step 2+) must take time from events instead.
int64_t wall_ns();

// Builds one JSON line: {"t":...,"type":"...", <fields>}\n
class LogLine {
public:
    LogLine(int64_t t, std::string_view type);

    LogLine& field(std::string_view key, std::string_view value);  // JSON string
    LogLine& field(std::string_view key, int64_t value);           // JSON number

    std::string finish();  // closes the object and adds the newline

private:
    std::string s_;
};

inline LogLine event(std::string_view type) { return LogLine(wall_ns(), type); }

class EventLog {
public:
    explicit EventLog(const std::string& path);
    ~EventLog();
    EventLog(const EventLog&) = delete;
    EventLog& operator=(const EventLog&) = delete;

    void append(const std::string& line);

private:
    int fd_ = -1;
};

}  // namespace babo
