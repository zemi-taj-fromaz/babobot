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

std::string base64_encode(std::string_view data) {
    std::string out(4 * ((data.size() + 2) / 3), '\0');
    int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()),
                            reinterpret_cast<const unsigned char*>(data.data()), int(data.size()));
    out.resize(size_t(n));
    return out;
}

std::string WsClient::make_handshake(std::string_view host, std::string_view path) {
    unsigned char nonce[16];
    RAND_bytes(nonce, sizeof nonce);
    key_ = base64_encode(std::string_view(reinterpret_cast<char*>(nonce), sizeof nonce));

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
    head = buf.substr(0, end);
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
    std::string expected = base64_encode(std::string_view(reinterpret_cast<char*>(digest), sizeof digest));

    bool accept_ok = false;
    rest = eol == std::string_view::npos ? std::string_view{} : rest.substr(eol + 2);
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

bool WsClient::feed(std::string& buf, std::vector<WsMessage>& out, std::string& err) {
    size_t pos = 0;
    auto byte = [&](size_t i) { return uint8_t(buf[pos + i]); };

    for (;;) {
        size_t avail = buf.size() - pos;
        if (avail < 2) break;

        bool fin = byte(0) & 0x80;
        if (byte(0) & 0x70) {
            err = "reserved bits set";
            return false;
        }
        uint8_t op = byte(0) & 0x0f;
        if (byte(1) & 0x80) {
            err = "server frame is masked";
            return false;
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
            err = "frame too large";
            return false;
        }
        if (avail < hdr + len) break;  // wait for the rest of the frame

        std::string_view payload(buf.data() + pos + hdr, size_t(len));
        pos += hdr + size_t(len);

        if (op >= 0x8) {
            if (op != 0x8 && op != 0x9 && op != 0xA) {
                err = "unknown control opcode";
                return false;
            }
            if (!fin || len > 125) {
                err = "invalid control frame";
                return false;
            }
            out.push_back({WsOp(op), std::string(payload)});
        } else if (op == 0x0) {
            if (!in_fragment_) {
                err = "unexpected continuation frame";
                return false;
            }
            if (fragment_.size() + payload.size() > kMaxMessage) {
                err = "message too large";
                return false;
            }
            fragment_.append(payload);
            if (fin) {
                out.push_back({fragment_op_, std::move(fragment_)});
                fragment_.clear();
                in_fragment_ = false;
            }
        } else if (op == 0x1 || op == 0x2) {
            if (in_fragment_) {
                err = "new data frame inside fragmented message";
                return false;
            }
            if (fin) {
                out.push_back({WsOp(op), std::string(payload)});
            } else {
                in_fragment_ = true;
                fragment_op_ = WsOp(op);
                fragment_.assign(payload);
            }
        } else {
            err = "unknown data opcode";
            return false;
        }
    }
    buf.erase(0, pos);
    return true;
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
