#pragma once

// Turns raw log records into common events (events.h):
//   - connection records (tcp_connecting, tls_open, ws_open, tcp_close...)
//     become ConnEvents; these are the same for every venue
//   - ws_in text messages go to the parser of the connection's venue
// The venue of a connection comes from its tcp_connecting record
// ("venue=hyperliquid host=... port=...").

#include "events.h"
#include "event_log.h"
#include "hl_parser.h"
#include "kv.h"
#include "record.h"
#include "ws.h"

#include <cstdint>
#include <map>

namespace babo {

class Decoder {
public:
    // Static dispatch: `sink` is any type satisfying EventSink (events.h), and
    // each event is a direct call into it.
    template <EventSink Sink>
    void decode(const Record& rec, Sink& sink) {
        auto conn_event = [&](ConnStatus status) {
            sink.on_conn({rec.t, rec.conn, venue_of(rec.conn), status, rec.payload});
        };

        switch (rec.type) {
        case EventType::TcpConnecting:
            conn_venue_[rec.conn] = venue_from_name(kv_value(rec.payload, "venue"));
            conn_event(ConnStatus::Connecting);
            break;
        case EventType::TcpOpen:
            conn_event(ConnStatus::TcpOpen);
            break;
        case EventType::TlsOpen:
            conn_event(ConnStatus::TlsOpen);
            break;
        case EventType::WsOpen:
            conn_event(ConnStatus::Open);
            break;
        case EventType::TcpClose:
        case EventType::ConnectFailed:
            conn_event(ConnStatus::Closed);
            // The id is never reused (a reconnect gets a new one), so drop
            // everything kept for it.
            if (venue_of(rec.conn) == Venue::Hyperliquid) hl_.drop_connection(rec.conn);
            conn_venue_.erase(rec.conn);
            break;
        case EventType::WsIn:
            if (WsOp(rec.op) != WsOp::Text) break;
            switch (venue_of(rec.conn)) {
            case Venue::Hyperliquid:
                hl_.parse(rec, sink);
                break;
            case Venue::Unknown:
                sink.on_decode_error({rec.t, rec.conn, "message on a connection with unknown venue"});
                break;
            }
            break;
        default:
            break;  // session markers, http, ws_out, tcp_connect: no state change
        }
    }

private:
    Venue venue_of(uint16_t conn) const {
        auto it = conn_venue_.find(conn);
        return it == conn_venue_.end() ? Venue::Unknown : it->second;
    }

    std::map<uint16_t, Venue> conn_venue_;
    HlParser hl_;
};

}  // namespace babo
