#include "decoder.h"

#include "ws.h"

namespace babo {

namespace {

// Value of `key` in a "key=value key=value" payload ("" if absent).
std::string_view kv(std::string_view payload, std::string_view key) {
    size_t pos = 0;
    while (pos < payload.size()) {
        size_t end = payload.find(' ', pos);
        if (end == std::string_view::npos) end = payload.size();
        std::string_view token = payload.substr(pos, end - pos);
        if (token.size() > key.size() && token.substr(0, key.size()) == key && token[key.size()] == '=') {
            return token.substr(key.size() + 1);
        }
        pos = end + 1;
    }
    return {};
}

}  // namespace

const char* venue_name(Venue v) {
    switch (v) {
    case Venue::Hyperliquid: return "hyperliquid";
    case Venue::Unknown: break;
    }
    return "unknown";
}

Venue venue_from_name(std::string_view name) {
    if (name == "hyperliquid") return Venue::Hyperliquid;
    return Venue::Unknown;
}

const char* conn_status_name(ConnStatus s) {
    switch (s) {
    case ConnStatus::Connecting: return "connecting";
    case ConnStatus::TcpOpen: return "tcp_open";
    case ConnStatus::TlsOpen: return "tls_open";
    case ConnStatus::Open: return "open";
    case ConnStatus::Closed: return "closed";
    }
    return "unknown";
}

Venue Decoder::venue_of(uint16_t conn) const {
    auto it = conn_venue_.find(conn);
    return it == conn_venue_.end() ? Venue::Unknown : it->second;
}

void Decoder::decode(const Record& rec, EventSink& sink) {
    auto conn_event = [&](ConnStatus status) {
        sink.on_conn({rec.t, rec.conn, venue_of(rec.conn), status, rec.payload});
    };

    switch (rec.type) {
    case EventType::TcpConnecting:
        conn_venue_[rec.conn] = venue_from_name(kv(rec.payload, "venue"));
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

}  // namespace babo
