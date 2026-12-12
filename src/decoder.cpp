#include "decoder.h"

namespace babo {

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

}  // namespace babo
