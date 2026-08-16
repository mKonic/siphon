#pragma once
// Cookies from the browser, in the form libcurl can reason about.
//
// The obvious thing is to take the browser's `Cookie:` header and replay it
// verbatim. That works right up until the download redirects -- which is the
// normal case, because the link is on the site and the bytes are on a CDN --
// and then it does one of two wrong things: either the header follows the
// redirect and the session cookie is handed to a third-party host that should
// never see it, or it is dropped and the download 403s.
//
// A jar fixes both, because libcurl then does what a browser does: match domain
// and path per cookie, per request. The extension sends structured cookies, the
// daemon writes them out, and libcurl decides who gets what.
//
// The file is the reason this type owns a lifetime. It holds session cookies in
// cleartext, so it is created 0600 in a private directory and deleted when the
// download that needed it is done -- never left in /tmp for the next person who
// runs `ls`.

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace siphon::http {

struct Cookie {
    std::string name;
    std::string value;
    std::string domain;
    std::string path = "/";
    bool secure = false;
    bool http_only = false;
    int64_t expires = 0;   // unix seconds; 0 means a session cookie
};

// One line per cookie in Netscape format, the thing curl and yt-dlp both read:
//
//   domain  include_subdomains  path  secure  expiry  name  value
//
// A leading dot on the domain is how that format spells "and subdomains", which
// is what chrome.cookies reports for a domain cookie.
std::string to_netscape(const std::vector<Cookie>& cookies);

class CookieJar {
public:
    CookieJar() = default;
    ~CookieJar();
    CookieJar(CookieJar&&) noexcept;
    CookieJar& operator=(CookieJar&&) noexcept;
    CookieJar(const CookieJar&) = delete;
    CookieJar& operator=(const CookieJar&) = delete;

    // Write the cookies to a private file. Empty input is not an error and
    // produces no file -- a download with no cookies should not be handed an
    // empty jar to think about.
    std::expected<void, std::string> write(const std::vector<Cookie>& cookies);

    const std::filesystem::path& path() const { return m_path; }
    bool empty() const { return m_path.empty(); }
    void discard();

private:
    std::filesystem::path m_path;
};

}  // namespace siphon::http
