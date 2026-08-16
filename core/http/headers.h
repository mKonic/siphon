#pragma once
// Reading the few response headers that decide what happens on disk.
//
// All of this is pure string work with no I/O, which is deliberate: deciding
// what a file is called is the step where a server gets to influence a path on
// somebody's disk, and that decision should be testable without a socket.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace siphon::http {

// Case-insensitive lookup over a raw header block ("Name: value\r\n"...).
// Returns the last occurrence, which is what curl itself reports after a
// redirect chain has been collapsed.
std::optional<std::string> header_value(std::string_view headers, std::string_view name);

// Content-Disposition per RFC 6266.
//
// `filename*=UTF-8''na%C3%AFve.bin` wins over `filename="naive.bin"` when both
// are present -- that is the spec's rule, and it exists precisely because the
// plain form cannot carry non-ASCII, so servers that send both send the correct
// one in the extended parameter.
//
// Returns the raw name as the server stated it. It is NOT safe to use as a
// path: run it through safe_filename() first.
std::optional<std::string> filename_from_content_disposition(std::string_view value);

// The filename in a URL's path, percent-decoded, query and fragment removed.
std::optional<std::string> filename_from_url(std::string_view url);

// Reduce anything to a single, safe path component.
//
// A server-supplied filename is a server choosing where to write on your disk.
// `../../.bashrc` and `/etc/passwd` are the obvious cases; a bare `..`, an
// empty string, a name that is all dots, and an embedded NUL are the ones that
// get missed. Returns `fallback` when nothing usable survives.
std::string safe_filename(std::string_view raw, std::string_view fallback = "download");

// Parse `Content-Range: bytes 100-199/1234`. Returns false for `*/1234` (an
// unsatisfied-range response) and for any form this code does not understand,
// because guessing at a Content-Range is guessing at where bytes belong.
bool parse_content_range(std::string_view value, int64_t& first, int64_t& last,
                         int64_t& total);

// Percent-decoding, used by both filename paths. Invalid escapes are left
// alone rather than dropped -- a literal '%' in a filename is legal.
std::string percent_decode(std::string_view s);

}  // namespace siphon::http
