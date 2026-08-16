#pragma once
// SHA-256, for verifying a download against a digest someone published.
//
// Written out rather than linked, because the alternative is making libcrypto a
// declared dependency of a program that otherwise needs curl and nothing else.
// curl happens to pull OpenSSL in on this machine; it does not everywhere, and a
// build that breaks on a distro where curl was built against GnuTLS would be a
// strange price to pay for two hundred lines.
//
// Only SHA-256. Metalink files in the wild still carry MD5 and SHA-1, and this
// deliberately refuses to check either: a digest that can be forged is worse
// than no digest, because it tells the user the file was verified.

#include <array>
#include <cstdint>
#include <filesystem>
#include <expected>
#include <string>
#include <string_view>

namespace siphon::hash {

class Sha256 {
public:
    Sha256() { reset(); }
    void reset();
    void update(const void* data, size_t len);
    // Lowercase hex. The object is finished afterwards and must be reset before
    // it is used again.
    std::string hex();

private:
    void compress(const uint8_t block[64]);

    std::array<uint32_t, 8> m_state{};
    std::array<uint8_t, 64> m_buffer{};
    size_t m_buffered = 0;
    uint64_t m_length = 0;   // in bits
};

std::string sha256_hex(const void* data, size_t len);
inline std::string sha256_hex(std::string_view text) {
    return sha256_hex(text.data(), text.size());
}

// Read a file and hash it. Streaming, so a 10 GB download costs a buffer rather
// than its own size in memory.
std::expected<std::string, std::string> sha256_file(const std::filesystem::path& path);

// True when two hex digests are the same, ignoring case and surrounding space.
// Not constant-time on purpose: this compares a public checksum against a file
// the user already has, and there is no secret here to leak the timing of.
bool digest_matches(std::string_view expected, std::string_view actual);

}  // namespace siphon::hash
