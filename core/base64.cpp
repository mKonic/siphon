#include "core/base64.h"

#include <array>

namespace siphon {

namespace {

constexpr char kAlphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// 65 means padding, 64 means "not base64 at all". Built once rather than written
// out, so the table and the alphabet above cannot drift apart.
constexpr std::array<uint8_t, 256> kReverse = [] {
    std::array<uint8_t, 256> table{};
    for (auto& e : table) e = 64;
    for (uint8_t i = 0; i < 64; ++i) table[(uint8_t)kAlphabet[i]] = i;
    table[(uint8_t)'='] = 65;
    return table;
}();

}  // namespace

std::string base64_encode(const void* data, size_t len) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    std::string out;
    out.reserve((len + 2) / 3 * 4);

    size_t i = 0;
    for (; i + 3 <= len; i += 3) {
        const uint32_t n = (uint32_t(bytes[i]) << 16) | (uint32_t(bytes[i + 1]) << 8) |
                           uint32_t(bytes[i + 2]);
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += kAlphabet[(n >> 6) & 63];
        out += kAlphabet[n & 63];
    }
    if (i < len) {
        const size_t left = len - i;   // 1 or 2
        uint32_t n = uint32_t(bytes[i]) << 16;
        if (left == 2) n |= uint32_t(bytes[i + 1]) << 8;
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += left == 2 ? kAlphabet[(n >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

bool base64_decode(std::string_view encoded, std::vector<uint8_t>& out) {
    out.clear();
    // Not "skip whitespace and hope". The only producer is a client this
    // protocol defines, so anything unexpected is a bug or a corrupted frame,
    // and either way the honest answer is to refuse rather than to write a file
    // that is quietly missing a piece.
    if (encoded.size() % 4 != 0) return false;
    out.reserve(encoded.size() / 4 * 3);

    for (size_t i = 0; i < encoded.size(); i += 4) {
        uint8_t v[4];
        int padding = 0;
        for (int k = 0; k < 4; ++k) {
            const uint8_t decoded = kReverse[(uint8_t)encoded[i + k]];
            if (decoded == 64) return false;
            if (decoded == 65) {
                // Padding is only ever the last one or two characters of the
                // whole string; "AB=C" and "QUJD====" are both malformed.
                if (i + 4 != encoded.size() || k < 2) return false;
                ++padding;
                v[k] = 0;
            } else {
                if (padding) return false;   // a real character after padding
                v[k] = decoded;
            }
        }
        const uint32_t n = (uint32_t(v[0]) << 18) | (uint32_t(v[1]) << 12) |
                           (uint32_t(v[2]) << 6) | uint32_t(v[3]);
        out.push_back(uint8_t((n >> 16) & 0xff));
        if (padding < 2) out.push_back(uint8_t((n >> 8) & 0xff));
        if (padding < 1) out.push_back(uint8_t(n & 0xff));
    }
    return true;
}

}  // namespace siphon
