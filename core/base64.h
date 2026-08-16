#pragma once
// Base64, because JSON has no way to carry bytes.
//
// Only needed since `blob:` and `data:` downloads travel *into* the daemon as
// content rather than as a URL to fetch. An array of JSON numbers would have
// worked and would have cost about four bytes of text per byte of file; base64
// costs a third, which is the difference between an 8 MiB chunk fitting in a
// frame and not.
//
// Strict on the way in: a decoder that skips whatever it does not recognise
// turns a truncated transfer into a shorter file rather than an error, and this
// one is deciding what lands on someone's disk.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace siphon {

std::string base64_encode(const void* data, size_t len);
inline std::string base64_encode(std::string_view text) {
    return base64_encode(text.data(), text.size());
}

// False on anything that is not well-formed base64 -- a bad character, a length
// that is not a multiple of four, padding in the middle. `out` is cleared first
// and is not to be trusted when this returns false.
bool base64_decode(std::string_view encoded, std::vector<uint8_t>& out);

}  // namespace siphon
