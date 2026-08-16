#pragma once
// Metalink: a file that says "this download is available from these places, and
// here is its hash".
//
// Two formats are in the wild. RFC 5854 (.meta4, `<metalink>` in the
// urn:ietf:params:xml:ns:metalink namespace) is the standard one; Metalink 3
// (.metalink, the older http://www.metalinker.org/ schema) is what most existing
// mirror lists are still published as. They differ mostly in where the URLs sit,
// so both are read here rather than only the tidy one.
//
// The parser is a scanner, not an XML implementation. That is a deliberate limit
// and worth being honest about: it handles elements, attributes, text and the
// five predefined entities, and it ignores namespace prefixes rather than
// resolving them. What it will not do is anything a document can use to make a
// parser do work on its behalf -- no DTDs, no entity definitions, no external
// references -- because this input arrives from the network and the job is to
// extract four fields from it, not to be correct about XML.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace siphon {

struct MetalinkUrl {
    std::string url;
    // Metalink's `priority`: lower is better, 1 is best. Absent becomes a value
    // worse than any stated one, so mirrors that said nothing sort after
    // mirrors that did.
    int priority = 999999;
    std::string location;   // ISO country code, when given. Informational.
};

struct MetalinkFile {
    std::string name;              // as published; still to be sanitised
    int64_t size = -1;
    std::string sha256;            // lowercase hex, empty when none was usable
    std::vector<MetalinkUrl> urls; // best first
};

// Parse the first file entry with at least one usable URL. A Metalink may
// describe many files; this daemon's task is one file, and picking the first is
// the only choice that does not need a UI.
bool parse_metalink(std::string_view xml, MetalinkFile& out, std::string& error);

// Mirrors advertised by an ordinary HTTP response: RFC 6249's
// `Link: <https://mirror/f>; rel=duplicate; pri=1`. Free extra sources on
// servers that publish them, with no separate file to fetch.
std::vector<MetalinkUrl> mirrors_from_link_headers(std::string_view headers);

// RFC 3230 `Digest: sha-256=<base64>`, and the newer RFC 9530
// `Repr-Digest: sha-256=:<base64>:`. Returns lowercase hex, or empty when there
// is no SHA-256 in there -- md5 and sha-1 are ignored rather than checked,
// because a digest that can be forged tells the user the file was verified.
std::string sha256_from_digest_header(std::string_view headers);

// Whether a response looks like a Metalink document rather than the file. Both
// the content type and the extension, because plenty of mirrors serve .metalink
// as application/octet-stream.
bool looks_like_metalink(std::string_view content_type, std::string_view filename);

}  // namespace siphon
