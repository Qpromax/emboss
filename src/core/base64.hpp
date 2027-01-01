#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace emboss {

inline constexpr char kBase64Table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// Appends the base64 form of data without building an intermediate string.
inline void base64_encode_append(std::string& out, const uint8_t* data, size_t len) {
    const size_t oldSize = out.size();
    out.resize(oldSize + ((len + 2) / 3) * 4);
    char* p = out.data() + oldSize;
    size_t i = 0;
    while (i + 3 <= len) {
        const uint32_t v = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8) |
                           uint32_t(data[i + 2]);
        *p++ = kBase64Table[(v >> 18) & 63];
        *p++ = kBase64Table[(v >> 12) & 63];
        *p++ = kBase64Table[(v >> 6) & 63];
        *p++ = kBase64Table[v & 63];
        i += 3;
    }
    if (i < len) {
        uint32_t v = uint32_t(data[i]) << 16;
        if (i + 1 < len) v |= uint32_t(data[i + 1]) << 8;
        *p++ = kBase64Table[(v >> 18) & 63];
        *p++ = kBase64Table[(v >> 12) & 63];
        *p++ = (i + 1 < len) ? kBase64Table[(v >> 6) & 63] : '=';
        *p++ = '=';
    }
}

inline std::string base64_encode(const uint8_t* data, size_t len) {
    std::string out;
    base64_encode_append(out, data, len);
    return out;
}

inline std::string base64_encode(std::string_view s) {
    return base64_encode(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

}  // namespace emboss
