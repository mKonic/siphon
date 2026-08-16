#include "core/hash/sha256.h"

#include <bit>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <format>
#include <vector>

namespace siphon::hash {

namespace {

// FIPS 180-4: the first thirty-two bits of the fractional parts of the cube
// roots of the first sixty-four primes.
constexpr uint32_t kK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

constexpr uint32_t rotr(uint32_t x, int n) { return std::rotr(x, n); }

}  // namespace

void Sha256::reset() {
    m_state = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
               0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    m_buffered = 0;
    m_length = 0;
}

void Sha256::compress(const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t(block[i * 4]) << 24) | (uint32_t(block[i * 4 + 1]) << 16) |
               (uint32_t(block[i * 4 + 2]) << 8) | uint32_t(block[i * 4 + 3]);
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = m_state[0], b = m_state[1], c = m_state[2], d = m_state[3];
    uint32_t e = m_state[4], f = m_state[5], g = m_state[6], h = m_state[7];

    for (int i = 0; i < 64; ++i) {
        const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = h + S1 + ch + kK[i] + w[i];
        const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    m_state[0] += a; m_state[1] += b; m_state[2] += c; m_state[3] += d;
    m_state[4] += e; m_state[5] += f; m_state[6] += g; m_state[7] += h;
}

void Sha256::update(const void* data, size_t len) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    m_length += uint64_t(len) * 8;

    if (m_buffered) {
        const size_t need = 64 - m_buffered;
        const size_t take = len < need ? len : need;
        std::memcpy(m_buffer.data() + m_buffered, bytes, take);
        m_buffered += take;
        bytes += take;
        len -= take;
        if (m_buffered < 64) return;
        compress(m_buffer.data());
        m_buffered = 0;
    }
    while (len >= 64) {
        compress(bytes);
        bytes += 64;
        len -= 64;
    }
    if (len) {
        std::memcpy(m_buffer.data(), bytes, len);
        m_buffered = len;
    }
}

std::string Sha256::hex() {
    // A 0x80 byte, zeroes, then the length in bits as a big-endian 64. The
    // length was accumulated in update(), so it must be saved before the padding
    // adds to it.
    const uint64_t bits = m_length;
    const uint8_t one = 0x80;
    update(&one, 1);
    const uint8_t zero = 0;
    while (m_buffered != 56) update(&zero, 1);

    uint8_t tail[8];
    for (int i = 0; i < 8; ++i) tail[i] = uint8_t((bits >> (56 - i * 8)) & 0xff);
    update(tail, 8);

    std::string out;
    out.reserve(64);
    for (uint32_t word : m_state) out += std::format("{:08x}", word);
    return out;
}

std::string sha256_hex(const void* data, size_t len) {
    Sha256 h;
    h.update(data, len);
    return h.hex();
}

std::expected<std::string, std::string> sha256_file(const std::filesystem::path& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return std::unexpected(std::format("cannot open {}: {}", path.string(),
                                               std::strerror(errno)));

    Sha256 h;
    std::vector<uint8_t> buffer(1 << 20);
    for (;;) {
        const size_t got = std::fread(buffer.data(), 1, buffer.size(), f);
        if (got) h.update(buffer.data(), got);
        if (got < buffer.size()) {
            const bool bad = std::ferror(f) != 0;
            std::fclose(f);
            if (bad) return std::unexpected(std::format("cannot read {}", path.string()));
            break;
        }
    }
    return h.hex();
}

bool digest_matches(std::string_view expected, std::string_view actual) {
    const auto trim = [](std::string_view s) {
        while (!s.empty() && std::isspace((unsigned char)s.front())) s.remove_prefix(1);
        while (!s.empty() && std::isspace((unsigned char)s.back())) s.remove_suffix(1);
        return s;
    };
    expected = trim(expected);
    actual = trim(actual);
    if (expected.size() != actual.size() || expected.empty()) return false;
    for (size_t i = 0; i < expected.size(); ++i)
        if (std::tolower((unsigned char)expected[i]) !=
            std::tolower((unsigned char)actual[i]))
            return false;
    return true;
}

}  // namespace siphon::hash
