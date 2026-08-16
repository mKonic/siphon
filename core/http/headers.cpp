#include "core/http/headers.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <vector>

namespace siphon::http {
namespace {

bool iequal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i]))
            return false;
    return true;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' ||
                          s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Split "a; b=c; d="e"" on semicolons that are not inside a quoted string.
std::vector<std::string_view> split_params(std::string_view s) {
    std::vector<std::string_view> out;
    bool in_quotes = false;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '"' && (i == 0 || s[i - 1] != '\\')) in_quotes = !in_quotes;
        else if (s[i] == ';' && !in_quotes) {
            out.push_back(s.substr(start, i - start));
            start = i + 1;
        }
    }
    out.push_back(s.substr(start));
    return out;
}

std::string unquote(std::string_view s) {
    s = trim(s);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        std::string out;
        out.reserve(s.size() - 2);
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            if (s[i] == '\\' && i + 2 < s.size()) ++i;  // quoted-pair
            out += s[i];
        }
        return out;
    }
    return std::string(s);
}

}  // namespace

std::string percent_decode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hexval(s[i + 1]), lo = hexval(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

std::optional<std::string> header_value(std::string_view headers, std::string_view name) {
    std::optional<std::string> found;
    size_t pos = 0;
    while (pos < headers.size()) {
        size_t eol = headers.find('\n', pos);
        if (eol == std::string_view::npos) eol = headers.size();
        const std::string_view line = headers.substr(pos, eol - pos);
        const size_t colon = line.find(':');
        if (colon != std::string_view::npos && iequal(trim(line.substr(0, colon)), name))
            found = std::string(trim(line.substr(colon + 1)));
        pos = eol + 1;
    }
    return found;
}

std::optional<std::string> filename_from_content_disposition(std::string_view value) {
    std::optional<std::string> plain, extended;

    for (std::string_view part : split_params(value)) {
        part = trim(part);
        const size_t eq = part.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = trim(part.substr(0, eq));
        const std::string_view val = part.substr(eq + 1);

        if (iequal(key, "filename")) {
            plain = unquote(val);
        } else if (iequal(key, "filename*")) {
            // ext-value: charset'language'percent-encoded-bytes. The charset is
            // accepted and then ignored -- the bytes are passed through as-is,
            // which is right for UTF-8 and is at worst mojibake for the
            // vanishingly rare ISO-8859-1 case. Guessing wrong about an
            // encoding is not worth a transcoding dependency.
            const std::string raw = unquote(val);
            const size_t q1 = raw.find('\'');
            const size_t q2 = q1 == std::string::npos ? std::string::npos
                                                      : raw.find('\'', q1 + 1);
            extended = percent_decode(q2 == std::string::npos ? raw
                                                              : raw.substr(q2 + 1));
        }
    }
    // RFC 6266: the extended form wins when both are present.
    if (extended && !extended->empty()) return extended;
    if (plain && !plain->empty()) return plain;
    return std::nullopt;
}

std::optional<std::string> filename_from_url(std::string_view url) {
    // Strip fragment, then query -- in that order, since a fragment may contain
    // a '?' and is not part of the path either way.
    if (const size_t h = url.find('#'); h != std::string_view::npos)
        url = url.substr(0, h);
    if (const size_t q = url.find('?'); q != std::string_view::npos)
        url = url.substr(0, q);

    // Skip the scheme and authority so a URL with no path ("http://host") does
    // not yield "host" as a filename.
    if (const size_t s = url.find("//"); s != std::string_view::npos) {
        const size_t slash = url.find('/', s + 2);
        if (slash == std::string_view::npos) return std::nullopt;
        url = url.substr(slash);
    }

    while (!url.empty() && url.back() == '/') url.remove_suffix(1);
    const size_t slash = url.find_last_of('/');
    const std::string_view last = slash == std::string_view::npos ? url
                                                                 : url.substr(slash + 1);
    if (last.empty()) return std::nullopt;
    return percent_decode(last);
}

std::string safe_filename(std::string_view raw, std::string_view fallback) {
    std::string s(raw);

    // A NUL truncates the name for every C API downstream, so anything past one
    // is a name the caller never sees and must not be trusted to be inert.
    if (const size_t nul = s.find('\0'); nul != std::string::npos) s.resize(nul);

    // Keep only the last path component, treating both separators as such.
    // Doing this before any other filtering means `..%2f..%2fetc` -- already
    // decoded by the caller -- collapses the same way a literal one does.
    if (const size_t slash = s.find_last_of("/\\"); slash != std::string::npos)
        s = s.substr(slash + 1);

    // Control characters and a leading '-' (which turns a filename into an
    // option for anything the user later runs on it).
    std::string out;
    out.reserve(s.size());
    for (char c : s)
        if ((unsigned char)c >= 0x20 && c != 0x7f) out += c;
    while (!out.empty() && out.front() == '-') out.erase(out.begin());

    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());

    // "." and ".." survive everything above and are still not filenames.
    if (out.empty() || out == "." || out == "..")
        return std::string(fallback);

    // Most Linux filesystems cap a component at 255 bytes. Truncate from the
    // front of the name rather than the extension, since the extension is what
    // decides how the file opens.
    constexpr size_t kMaxComponent = 255;
    if (out.size() > kMaxComponent) {
        const size_t dot = out.find_last_of('.');
        std::string ext = (dot != std::string::npos && out.size() - dot <= 16)
                              ? out.substr(dot) : std::string();
        out = out.substr(0, kMaxComponent - ext.size()) + ext;
    }
    return out;
}

bool parse_content_range(std::string_view value, int64_t& first, int64_t& last,
                         int64_t& total) {
    value = trim(value);
    if (!value.starts_with("bytes")) return false;
    value.remove_prefix(5);
    value = trim(value);

    const size_t dash = value.find('-');
    const size_t slash = value.find('/');
    if (dash == std::string_view::npos || slash == std::string_view::npos ||
        dash > slash)
        return false;

    const std::string a(trim(value.substr(0, dash)));
    const std::string b(trim(value.substr(dash + 1, slash - dash - 1)));
    const std::string t(trim(value.substr(slash + 1)));
    if (a.empty() || b.empty()) return false;

    char* end = nullptr;
    first = std::strtoll(a.c_str(), &end, 10);
    if (*end) return false;
    last = std::strtoll(b.c_str(), &end, 10);
    if (*end) return false;

    // "*" means the server does not know the total. That is legal and it is
    // also unusable for planning segments, so it is reported as unknown rather
    // than as a number.
    if (t == "*") {
        total = -1;
    } else {
        total = std::strtoll(t.c_str(), &end, 10);
        if (*end) return false;
    }
    return last >= first && first >= 0;
}

}  // namespace siphon::http
