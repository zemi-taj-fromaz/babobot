#pragma once

// Tiny helper for the "key=value key=value" text payloads used by our own
// log records (tcp_connecting, session_start, action_out, ...).

#include <string_view>

namespace babo {

// Value of `key`, or "" if absent. Values can't contain spaces, except a
// free-text "reason=" that is always the last field.
inline std::string_view kv_value(std::string_view payload, std::string_view key) {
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

}  // namespace babo
