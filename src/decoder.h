#pragma once

// Turns raw log records into common events (events.h):
//   - connection records (tcp_connecting, tls_open, ws_open, tcp_close...)
//     become ConnEvents; these are the same for every venue
//   - ws_in text messages go to the parser of the connection's venue
// The venue of a connection comes from its tcp_connecting record
// ("venue=hyperliquid host=... port=...").

#include "events.h"
#include "hl_parser.h"
#include "log_reader.h"

#include <cstdint>
#include <map>

namespace babo {

class Decoder {
public:
    void decode(const Record& rec, EventSink& sink);

private:
    Venue venue_of(uint16_t conn) const;

    std::map<uint16_t, Venue> conn_venue_;
    HlParser hl_;
};

}  // namespace babo
