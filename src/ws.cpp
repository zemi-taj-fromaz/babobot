#include "ws.h"

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <cctype>

namespace babo {

namespace {

constexpr uint64_t kMaxMessage = 64ull * 1024 * 1024;
constexpr size_t kMaxHandshakeHead = 16 * 1024;
constexpr std::string_view kWsGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

std::string base64_encode(const unsigned char* data, size_t n) {
    std::string out(4 * ((n + 2) / 3), '\0');
    int len = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), data, int(n));
    out.resize(size_t(len));
    return out;
}

std::string lower(std::string_view s) {
    std::string r(s);
    std::transform(r.begin(), r.end(), r.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return r;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

}  // namespace

const char* ws_op_name(WsOp op) {
    switch (op) {
    case WsOp::Continuation: return "continuation";
    case WsOp::Text: return "text";
    case WsOp::Binary: return "binary";
    case WsOp::Close: return "close";
    case WsOp::Ping: return "ping";
    case WsOp::Pong: return "pong";
    }
    return "unknown";
}

std::string WsClient::make_handshake(std::string_view host, std::string_view path) {
    unsigned char nonce[16];
    RAND_bytes(nonce, sizeof nonce);
    key_ = base64_encode(nonce, sizeof nonce);

    std::string r;
    r += "GET ";
    r += path;
    r += " HTTP/1.1\r\nHost: ";
    r += host;
    r += "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ";
    r += key_;
    r += "\r\nSec-WebSocket-Version: 13\r\n\r\n";
    return r;
}

WsClient::Hs WsClient::parse_handshake(std::string& buf, std::string& head, std::string& err) {
    size_t end = buf.find("\r\n\r\n");
    if (end == std::string::npos) {
        if (buf.size() > kMaxHandshakeHead) {
            err = "handshake response too large";
            return Hs::Failed;
        }
        return Hs::Incomplete;
    }
    head = buf.substr(0, end + 4);
    buf.erase(0, end + 4);

    std::string_view rest(head);
    size_t eol = rest.find("\r\n");
    std::string_view status = rest.substr(0, eol);
    if (status.substr(0, 12) != "HTTP/1.1 101") {
        err = "expected 101, got: " + std::string(status);
        return Hs::Failed;
    }

    // Expected accept value: base64(SHA1(key + GUID)).
    std::string concat = key_ + std::string(kWsGuid);
    unsigned char digest[SHA_DIGEST_LENGTH];
    SHA1(reinterpret_cast<const unsigned char*>(concat.data()), concat.size(), digest);
    std::string expected = base64_encode(digest, sizeof digest);

    bool accept_ok = false;
    rest = rest.substr(eol + 2);
    while (!rest.empty()) {
        eol = rest.find("\r\n");
        std::string_view line = rest.substr(0, eol);
        rest = eol == std::string_view::npos ? std::string_view{} : rest.substr(eol + 2);
        size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        if (lower(trim(line.substr(0, colon))) == "sec-websocket-accept") {
            accept_ok = trim(line.substr(colon + 1)) == expected;
        }
    }
    if (!accept_ok) {
        err = "missing or wrong Sec-WebSocket-Accept";
        return Hs::Failed;
    }
    return Hs::Done;
}

bool WsClient::feed(std::string& buf, const WsHandler& on_message, std::string& err) {
    size_t pos = 0;
    bool ok = true;
    auto byte = [&](size_t i) { return uint8_t(buf[pos + i]); };
    auto fail = [&](const char* msg) {
        err = msg;
        ok = false;
    };

    while (ok) {
        size_t avail = buf.size() - pos;
        if (avail < 2) break;

        bool fin = byte(0) & 0x80;
        uint8_t op = byte(0) & 0x0f;
        if (byte(0) & 0x70) {
            fail("reserved bits set");
            break;
        }
        if (byte(1) & 0x80) {
            fail("server frame is masked");
            break;
        }

        uint64_t len = byte(1) & 0x7f;
        size_t hdr = 2;
        if (len == 126) {
            if (avail < 4) break;
            len = (uint64_t(byte(2)) << 8) | byte(3);
            hdr = 4;
        } else if (len == 127) {
            if (avail < 10) break;
            len = 0;
            for (size_t i = 0; i < 8; ++i) len = (len << 8) | byte(2 + i);
            hdr = 10;
        }
        if (len > kMaxMessage) {
            fail("frame too large");
            break;
        }
        if (avail < hdr + len) break;  // wait for the rest of the frame

        // The payload stays where it is in `buf`; the handler gets a view.
        std::string_view payload(buf.data() + pos + hdr, size_t(len));
        pos += hdr + size_t(len);

        if (op >= 0x8) {
            if (op != 0x8 && op != 0x9 && op != 0xA) {
                fail("unknown control opcode");
            } else if (!fin || len > 125) {
                fail("invalid control frame");
            } else if (!on_message(WsOp(op), payload)) {
                break;
            }
        } else if (op == 0x0) {
            if (!in_fragment_) {
                fail("unexpected continuation frame");
            } else if (fragment_.size() + payload.size() > kMaxMessage) {
                fail("message too large");
            } else {
                fragment_.append(payload);
                if (fin) {
                    in_fragment_ = false;
                    bool go_on = on_message(fragment_op_, fragment_);
                    fragment_.clear();
                    if (!go_on) break;
                }
            }
        } else if (op == 0x1 || op == 0x2) {
            if (in_fragment_) {
                fail("new data frame inside fragmented message");
            } else if (fin) {
                if (!on_message(WsOp(op), payload)) break;
            } else {
                in_fragment_ = true;
                fragment_op_ = WsOp(op);
                fragment_.assign(payload);
            }
        } else {
            fail("unknown data opcode");
        }
    }
    buf.erase(0, pos);
    return ok;
}

std::string WsClient::encode(WsOp op, std::string_view payload) {
    std::string f;
    f.reserve(payload.size() + 14);
    f += char(0x80 | uint8_t(op));  // FIN + opcode; we never fragment
    uint64_t n = payload.size();
    if (n < 126) {
        f += char(0x80 | n);
    } else if (n <= 0xffff) {
        f += char(0x80 | 126);
        f += char((n >> 8) & 0xff);
        f += char(n & 0xff);
    } else {
        f += char(0x80 | 127);
        for (int i = 7; i >= 0; --i) f += char((n >> (8 * i)) & 0xff);
    }
    // Client frames must be masked. The random mask is fine here: this is
    // networking-edge code, never part of the replayed state machine.
    unsigned char mask[4];
    RAND_bytes(mask, sizeof mask);
    f.append(reinterpret_cast<char*>(mask), sizeof mask);
    for (size_t i = 0; i < payload.size(); ++i) f += char(payload[i] ^ mask[i & 3]);
    return f;
}

}  // namespace babo
