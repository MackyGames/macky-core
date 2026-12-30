#pragma once
// MACKY_X64_HTTP_TRACE=1: one stderr line per WinHTTP / WinINet call of the guest (off by default; without it the shims
// register their handlers unwrapped). A line carries the function, handle, option / verb / host / path, sizes, HTTP status
// and last error. It never carries header names or values, bodies, user-info or query strings, and path segments that look
// like an identifier or a token are masked: the game signs in with the player's real account.

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>

namespace macky::http_trace {

inline bool Enabled() {
    const char* v = std::getenv("MACKY_X64_HTTP_TRACE");
    return v && *v && std::strcmp(v, "0") != 0;
}

// The path without query / fragment; a segment of 12 or more characters with a digit in it, or of 40 or more, becomes "*".
inline std::string SafePath(const std::string& path) {
    const std::string p = path.substr(0, path.find_first_of("?#"));
    std::string out;
    for (size_t i = 0; i <= p.size();) {
        size_t end = p.find('/', i);
        if (end == std::string::npos) end = p.size();
        const std::string seg = p.substr(i, end - i);
        bool digit = false;
        for (char c : seg) digit |= std::isdigit(static_cast<unsigned char>(c)) != 0;
        out += (seg.size() >= 40 || (seg.size() >= 12 && digit)) ? "*" : seg;
        if (end < p.size()) out += '/';
        i = end + 1;
    }
    return out;
}

} // namespace macky::http_trace
