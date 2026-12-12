#pragma once

// Sans-io WebSocket client (RFC 6455): builds the HTTP upgrade request,
// validates the 101 response, decodes server frames and encodes masked
// client frames. Works only on byte buffers; never does I/O.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace babo {

enum class WsOp : uint8_t {
    Continuation = 0x0,
    Text = 0x1,
    Binary = 0x2,
    Close = 0x8,
    Ping = 0x9,
    Pong = 0xA,
};

const char* ws_op_name(WsOp op);

// Called for each complete message. `payload` points straight into the
// decode buffer (no copy) and is only valid during the call.
// Return false to stop decoding.
using WsHandler = std::function<bool(WsOp op, std::string_view payload)>;

class WsClient {
public:
    // Returns the full HTTP request text, with a fresh Sec-WebSocket-Key.
    std::string make_handshake(std::string_view host, std::string_view path);

    enum class Hs { Incomplete, Done, Failed };
    // Looks for the complete HTTP response head in `buf`. On Done/Failed the
    // head is moved into `head` and removed from `buf` (leftover bytes are
    // already WebSocket frames).
    Hs parse_handshake(std::string& buf, std::string& head, std::string& err);

    // Decodes all complete frames in `buf`, calling `on_message` for each
    // message, then removes the consumed bytes. Control frames are delivered
    // as they arrive, data messages once complete. Returns false on a
    // protocol error.
    bool feed(std::string& buf, const WsHandler& on_message, std::string& err);

    // Builds a masked client frame into `out` (cleared first). Pass a reused
    // buffer: once its capacity covers the largest frame, no allocation.
    static void encode(WsOp op, std::string_view payload, std::string& out);

private:
    std::string key_;
    bool in_fragment_ = false;
    WsOp fragment_op_ = WsOp::Text;
    std::string fragment_;  // only used for messages split over several frames
};

}  // namespace babo
