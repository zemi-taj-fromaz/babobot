#pragma once

// Event queue: networking -> state machine (yenwod step 9).
//
// Our own single-writer version of Chronicle Queue
// (https://github.com/OpenHFT/Chronicle-Queue): a persisted log that is also
// the channel. The state machine reads exactly the bytes that are recorded,
// every message stays on disk for replay, the writer never waits for a slow
// reader, and any number of readers (threads or other processes) can tail it
// independently.
//
//   EventAppender (networking thread)       EventTailer (state machine thread)
//     append(type, conn, payload, ...)  ->    next(rec)   the next message, or false
//     close()                                             once the queue is closed
//                                                         and fully read
//
// On disk: a directory of fixed-size segment files, memory-mapped (MAP_SHARED):
//   <dir>/00000.babq, 00001.babq, ...
//   segment = 64-byte header ("BABOQ001", segment number, size) + messages
//   message = 8-byte aligned:
//     u32 header   0 = nothing here yet; else the message length (24 + payload),
//                  or a marker: EOF (continue in the next segment) / END (closed)
//     u8 type, u8 op, u16 conn, i64 t, i64 kt, payload
//
// The central trick: the appender copies the message into mapped memory first
// and publishes its header word LAST with a release store. A tailer loads the
// header with an acquire load; once it sees a non-zero length, the whole
// message is guaranteed to be visible. No locks, no system call per message,
// no half-read messages. The tailer spins on that one word while waiting.
//
// Not done (yet):
//   - an index (message number -> segment + offset) to start mid-session
//   - msync(): data survives a crash of the process (it is in the page cache),
//     not necessarily a crash of the machine
//   - pre-touching pages on a background thread: today the appender touches
//     the next 4 MB itself, a page at a time, ahead of where it writes
//   - several appenders (Chronicle claims message slots with a CAS on the
//     header word); we have exactly one writer, so we don't need it

#include "event_log.h"
#include "record.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace babo {

inline constexpr size_t kDefaultSegmentSize = size_t(64) << 20;  // 64 MB, sparse until written
inline constexpr size_t kMaxQueuePayload = size_t(16) << 20;

class EventAppender {
public:
    // Creates a new queue directory (it must not exist yet).
    explicit EventAppender(const std::string& dir, size_t segment_size = kDefaultSegmentSize);
    ~EventAppender();  // closes the queue if close() wasn't called
    EventAppender(const EventAppender&) = delete;
    EventAppender& operator=(const EventAppender&) = delete;

    // Adds one event, stamped with the current wall-clock time; returns that time.
    // `kt`: kernel receive time of the data that completed it (0 = unknown).
    int64_t append(EventType type, uint16_t conn, std::string_view payload = {}, uint8_t op = 0, int64_t kt = 0);

    // Writes the END marker: tailers read what is there, then stop.
    void close();

    const std::string& path() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class EventTailer {
public:
    enum class Mode {
        Follow,    // live: wait for new messages until the queue is closed (END marker)
        Finished,  // replay: stop at the end of what is there
    };
    enum class Wait {
        SpinThenSleep,  // spin briefly, then sleep 100us at a time: cheap on a laptop
        Spin,           // never sleep: lowest latency, a full core (--spin)
    };

    // `path`: a queue directory, or (Finished only) a legacy .blog log file.
    EventTailer(const std::string& path, Mode mode, Wait wait = Wait::SpinThenSleep);
    ~EventTailer();
    EventTailer(const EventTailer&) = delete;
    EventTailer& operator=(const EventTailer&) = delete;

    // Next record; in Follow mode waits if none is available yet. Returns
    // false once the queue is closed (or, in Finished mode, at its end).
    // rec.payload is only valid until the next call, and is followed by
    // kPayloadPadding readable bytes.
    bool next(Record& rec);

    uint64_t records_read() const;
    uint64_t bytes_read() const;
    // Finished mode: bytes after the last complete message (the writer was
    // killed in the middle of one). 0 for a cleanly closed queue.
    size_t incomplete_tail() const;

    struct Impl;  // public so the two implementations in event_queue.cpp can derive from it

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace babo
