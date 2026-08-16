#include "core/metalink.h"

#include "core/base64.h"
#include "core/log.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <format>

namespace siphon {

namespace {

std::string lowered(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace((unsigned char)s.front())) s.remove_prefix(1);
    while (!s.empty() && std::isspace((unsigned char)s.back())) s.remove_suffix(1);
    return s;
}

// The five XML predefined entities and numeric references. Nothing else: a
// document that defines its own entities is doing something this parser has no
// business carrying out.
std::string unescape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        if (text[i] != '&') { out += text[i++]; continue; }
        const auto semi = text.find(';', i);
        if (semi == std::string_view::npos || semi - i > 10) { out += text[i++]; continue; }
        const auto name = text.substr(i + 1, semi - i - 1);
        if (name == "amp") out += '&';
        else if (name == "lt") out += '<';
        else if (name == "gt") out += '>';
        else if (name == "quot") out += '"';
        else if (name == "apos") out += '\'';
        else if (name.size() > 1 && name[0] == '#') {
            unsigned value = 0;
            const bool hex = name[1] == 'x' || name[1] == 'X';
            const auto digits = name.substr(hex ? 2 : 1);
            const auto* end = digits.data() + digits.size();
            if (std::from_chars(digits.data(), end, value, hex ? 16 : 10).ptr == end &&
                value < 0x80)
                out += (char)value;
            // Anything above ASCII is left alone rather than half-encoded: these
            // fields are URLs and filenames, and a mangled one is worse than a
            // literal reference nobody will mistake for a name.
        }
        else { out += text.substr(i, semi - i + 1); i = semi + 1; continue; }
        i = semi + 1;
    }
    return out;
}

// One element as the scanner sees it.
struct Tag {
    std::string name;              // lowercased, namespace prefix dropped
    std::string attributes;        // the raw text between the name and the '>'
    bool closing = false;
    bool self_closing = false;
    size_t content_begin = 0;      // just past the '>'
};

// Find the next tag at or after `from`. False at end of document.
bool next_tag(std::string_view xml, size_t from, Tag& out, size_t& tag_begin) {
    for (;;) {
        const auto lt = xml.find('<', from);
        if (lt == std::string_view::npos) return false;

        // Comments, declarations, processing instructions and CDATA are skipped
        // whole. A '>' inside a comment would otherwise end a tag early.
        if (xml.compare(lt, 4, "<!--") == 0) {
            const auto end = xml.find("-->", lt + 4);
            if (end == std::string_view::npos) return false;
            from = end + 3;
            continue;
        }
        if (xml.compare(lt, 9, "<![CDATA[") == 0) {
            const auto end = xml.find("]]>", lt + 9);
            if (end == std::string_view::npos) return false;
            from = end + 3;
            continue;
        }
        if (lt + 1 < xml.size() && (xml[lt + 1] == '?' || xml[lt + 1] == '!')) {
            const auto end = xml.find('>', lt);
            if (end == std::string_view::npos) return false;
            from = end + 1;
            continue;
        }

        const auto gt = xml.find('>', lt);
        if (gt == std::string_view::npos) return false;

        std::string_view body = xml.substr(lt + 1, gt - lt - 1);
        out = Tag{};
        if (!body.empty() && body.front() == '/') {
            out.closing = true;
            body.remove_prefix(1);
        }
        if (!body.empty() && body.back() == '/') {
            out.self_closing = true;
            body.remove_suffix(1);
        }
        body = trim(body);

        size_t space = 0;
        while (space < body.size() && !std::isspace((unsigned char)body[space])) ++space;
        std::string_view name = body.substr(0, space);
        // Namespace prefixes are dropped rather than resolved: the only
        // documents this reads put everything in one namespace anyway, and
        // matching on the local name accepts both formats with one set of names.
        if (const auto colon = name.rfind(':'); colon != std::string_view::npos)
            name = name.substr(colon + 1);

        out.name = lowered(name);
        out.attributes = std::string(trim(body.substr(space)));
        out.content_begin = gt + 1;
        tag_begin = lt;
        return true;
    }
}

// An attribute's value, or empty. Handles both quote styles.
std::string attribute(std::string_view attributes, std::string_view want) {
    const std::string lower = lowered(attributes);
    size_t at = 0;
    while ((at = lower.find(std::string(want), at)) != std::string::npos) {
        // A whole attribute name, not a suffix of another one: `pri=` must not
        // match inside `nopri=`.
        const bool starts_clean = at == 0 || std::isspace((unsigned char)lower[at - 1]);
        size_t after = at + want.size();
        while (after < lower.size() && std::isspace((unsigned char)lower[after])) ++after;
        if (!starts_clean || after >= lower.size() || lower[after] != '=') {
            at += want.size();
            continue;
        }
        ++after;
        while (after < lower.size() && std::isspace((unsigned char)lower[after])) ++after;
        if (after >= lower.size()) return {};

        const char quote = lower[after];
        if (quote != '"' && quote != '\'') {
            const auto end = lower.find_first_of(" \t\r\n", after);
            return unescape(attributes.substr(after, end == std::string::npos
                                                         ? std::string::npos
                                                         : end - after));
        }
        const auto end = lower.find(quote, after + 1);
        if (end == std::string::npos) return {};
        return unescape(attributes.substr(after + 1, end - after - 1));
    }
    return {};
}

int64_t to_int64(std::string_view text, int64_t fallback) {
    text = trim(text);
    int64_t value = 0;
    const auto* end = text.data() + text.size();
    if (std::from_chars(text.data(), end, value).ptr == end && value >= 0) return value;
    return fallback;
}

bool is_hex(std::string_view s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return std::isxdigit(c);
    });
}

}  // namespace

bool parse_metalink(std::string_view xml, MetalinkFile& out, std::string& error) {
    out = MetalinkFile{};
    if (xml.find("<metalink") == std::string_view::npos &&
        xml.find(":metalink") == std::string_view::npos) {
        error = "that is not a Metalink document";
        return false;
    }

    MetalinkFile current;
    bool in_file = false;
    // Metalink 3 nests URLs in <resources>; Metalink 4 puts <url> directly under
    // <file>. Tracking depth is unnecessary -- both only ever mean one thing.
    std::string pending_hash_type;

    size_t at = 0;
    Tag tag;
    size_t tag_begin = 0;
    while (next_tag(xml, at, tag, tag_begin)) {
        at = tag.content_begin;

        // The text of an element, for the ones that carry their value as text
        // rather than as an attribute.
        const auto text_of = [&]() -> std::string {
            if (tag.self_closing) return {};
            const auto close = xml.find('<', tag.content_begin);
            if (close == std::string_view::npos) return {};
            return unescape(
                trim(xml.substr(tag.content_begin, close - tag.content_begin)));
        };

        if (tag.name == "file") {
            if (tag.closing) {
                // Keep the first entry that is actually usable, and stop there.
                if (!current.urls.empty()) {
                    std::stable_sort(current.urls.begin(), current.urls.end(),
                                     [](const MetalinkUrl& a, const MetalinkUrl& b) {
                                         return a.priority < b.priority;
                                     });
                    out = std::move(current);
                    return true;
                }
                current = MetalinkFile{};
                in_file = false;
                continue;
            }
            in_file = true;
            current = MetalinkFile{};
            // Metalink 4 spells it `name`; Metalink 3 also used `name`.
            current.name = attribute(tag.attributes, "name");
            continue;
        }
        if (!in_file || tag.closing) continue;

        if (tag.name == "size") {
            current.size = to_int64(text_of(), -1);
        } else if (tag.name == "hash") {
            // Metalink 4: type="sha-256". Metalink 3: type="sha256".
            const auto type = lowered(attribute(tag.attributes, "type"));
            const auto value = lowered(text_of());
            if ((type == "sha-256" || type == "sha256") && value.size() == 64 &&
                is_hex(value))
                current.sha256 = value;
            else if (!type.empty() && current.sha256.empty())
                pending_hash_type = type;
        } else if (tag.name == "url") {
            MetalinkUrl u;
            u.url = trim(text_of());
            // Metalink 3 put the address in the text; Metalink 4 does too, but
            // some producers use an attribute. Accept either.
            if (u.url.empty()) u.url = trim(attribute(tag.attributes, "href"));
            if (u.url.empty()) continue;
            // Only what this daemon can fetch. A metalink is a list of places to
            // get a file from, and ftp:// or a local path is not one of them.
            if (!u.url.starts_with("http://") && !u.url.starts_with("https://")) continue;

            const auto pri = attribute(tag.attributes, "priority");
            const auto pref = attribute(tag.attributes, "preference");
            if (!pri.empty()) {
                u.priority = (int)to_int64(pri, 999999);
            } else if (!pref.empty()) {
                // Metalink 3's `preference` runs the other way: 100 is best.
                u.priority = 100 - (int)to_int64(pref, 0);
            }
            u.location = attribute(tag.attributes, "location");
            current.urls.push_back(std::move(u));
        }
    }

    if (!current.urls.empty()) {
        std::stable_sort(current.urls.begin(), current.urls.end(),
                         [](const MetalinkUrl& a, const MetalinkUrl& b) {
                             return a.priority < b.priority;
                         });
        out = std::move(current);
        return true;
    }

    error = pending_hash_type.empty()
                ? "that Metalink lists no URL this daemon can fetch"
                : std::format("that Metalink lists no usable URL (its only digest "
                              "was {}, which is not verified)", pending_hash_type);
    return false;
}

std::vector<MetalinkUrl> mirrors_from_link_headers(std::string_view headers) {
    std::vector<MetalinkUrl> out;

    size_t at = 0;
    while (at < headers.size()) {
        auto line_end = headers.find('\n', at);
        if (line_end == std::string_view::npos) line_end = headers.size();
        auto line = trim(headers.substr(at, line_end - at));
        at = line_end + 1;

        if (line.size() < 5 || lowered(line.substr(0, 5)) != "link:") continue;
        line.remove_prefix(5);

        // One header may carry several comma-separated links. Splitting on
        // commas is only safe outside the angle brackets, and a URL may contain
        // one, so the scan tracks them.
        size_t start = 0;
        int depth = 0;
        for (size_t i = 0; i <= line.size(); ++i) {
            if (i < line.size() && line[i] == '<') { ++depth; continue; }
            if (i < line.size() && line[i] == '>') { --depth; continue; }
            if (i != line.size() && !(line[i] == ',' && depth == 0)) continue;

            const auto entry = trim(line.substr(start, i - start));
            start = i + 1;
            if (entry.empty()) continue;

            const auto open = entry.find('<');
            const auto close = entry.find('>', open == std::string_view::npos ? 0 : open);
            if (open == std::string_view::npos || close == std::string_view::npos) continue;

            const auto params = entry.substr(close + 1);
            // rel=duplicate is the whole point: rel=describedby points at the
            // metalink *about* the file, which is not another copy of it.
            const auto rel = lowered(std::string(params));
            if (rel.find("rel=duplicate") == std::string::npos &&
                rel.find("rel=\"duplicate\"") == std::string::npos)
                continue;

            MetalinkUrl u;
            u.url = std::string(trim(entry.substr(open + 1, close - open - 1)));
            if (!u.url.starts_with("http://") && !u.url.starts_with("https://")) continue;

            if (const auto pri = rel.find("pri="); pri != std::string::npos)
                u.priority = (int)to_int64(std::string_view(rel).substr(pri + 4), 999999);
            out.push_back(std::move(u));
        }
    }

    std::stable_sort(out.begin(), out.end(),
                     [](const MetalinkUrl& a, const MetalinkUrl& b) {
                         return a.priority < b.priority;
                     });
    return out;
}

std::string sha256_from_digest_header(std::string_view headers) {
    size_t at = 0;
    while (at < headers.size()) {
        auto line_end = headers.find('\n', at);
        if (line_end == std::string_view::npos) line_end = headers.size();
        auto line = trim(headers.substr(at, line_end - at));
        at = line_end + 1;

        const auto colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        const auto name = lowered(line.substr(0, colon));
        if (name != "digest" && name != "repr-digest" && name != "content-digest")
            continue;

        auto value = trim(line.substr(colon + 1));
        // "sha-256=BASE64" (RFC 3230) or "sha-256=:BASE64:" (RFC 9530), possibly
        // one of several comma-separated algorithms.
        size_t start = 0;
        for (size_t i = 0; i <= value.size(); ++i) {
            if (i != value.size() && value[i] != ',') continue;
            auto entry = trim(value.substr(start, i - start));
            start = i + 1;

            const auto eq = entry.find('=');
            if (eq == std::string_view::npos) continue;
            if (lowered(entry.substr(0, eq)) != "sha-256") continue;

            auto encoded = trim(entry.substr(eq + 1));
            if (encoded.size() >= 2 && encoded.front() == ':' && encoded.back() == ':')
                encoded = encoded.substr(1, encoded.size() - 2);

            std::vector<uint8_t> raw;
            if (!base64_decode(encoded, raw) || raw.size() != 32) continue;
            std::string hex;
            hex.reserve(64);
            for (uint8_t b : raw) hex += std::format("{:02x}", b);
            return hex;
        }
    }
    return {};
}

bool looks_like_metalink(std::string_view content_type, std::string_view filename) {
    const auto type = lowered(content_type);
    if (type.find("application/metalink") != std::string::npos) return true;
    const auto name = lowered(filename);
    return name.ends_with(".metalink") || name.ends_with(".meta4");
}

}  // namespace siphon
