#include "core/http/cookie_jar.h"

#include "core/log.h"
#include "core/platform/platform.h"

#include <chrono>
#include <format>
#include <utility>

namespace siphon::http {
namespace {

// A tab or a newline in a value would add a field or a line to the file, which
// is how a cookie value gets to invent a cookie for another domain. The browser
// should never produce one; that is exactly why it is worth stripping rather
// than trusting.
std::string sanitise(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s)
        if (c != '\t' && c != '\n' && c != '\r') out += c;
    return out;
}

}  // namespace

std::string to_netscape(const std::vector<Cookie>& cookies) {
    std::string out =
        "# Netscape HTTP Cookie File\n"
        "# Written by siphon. Session credentials -- do not share.\n";

    for (const auto& c : cookies) {
        if (c.name.empty() || c.domain.empty()) continue;
        // chrome.cookies reports a leading dot for a cookie that applies to
        // subdomains, which is the same convention this format uses.
        const bool subdomains = c.domain.starts_with(".");
        out += std::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
                           sanitise(c.domain),
                           subdomains ? "TRUE" : "FALSE",
                           c.path.empty() ? "/" : sanitise(c.path),
                           c.secure ? "TRUE" : "FALSE",
                           c.expires > 0 ? c.expires : 0,
                           sanitise(c.name),
                           sanitise(c.value));
    }
    return out;
}

CookieJar::~CookieJar() { discard(); }

CookieJar::CookieJar(CookieJar&& other) noexcept
    : m_path(std::move(other.m_path)) {
    other.m_path.clear();
}

CookieJar& CookieJar::operator=(CookieJar&& other) noexcept {
    if (this != &other) {
        discard();
        m_path = std::move(other.m_path);
        other.m_path.clear();
    }
    return *this;
}

std::expected<void, std::string> CookieJar::write(const std::vector<Cookie>& cookies) {
    discard();
    if (cookies.empty()) return {};

    // A directory only this user can enter, holding files only this user can
    // read. Both halves are needed: on Linux the fallback when there is no
    // $XDG_RUNTIME_DIR is /tmp, which is world-readable, so the file mode is
    // what has to hold there; on Windows neither is inherited and both are set
    // explicitly. See core/platform/platform.h.
    const auto dir = plat::runtime_dir();
    if (auto made = plat::create_private_dir(dir); !made)
        return std::unexpected(made.error());

    // The name only has to be unique within this user's directory. It is not a
    // secret and is not treated as one -- what protects the contents is the
    // directory and the mode, not an unguessable name.
    auto path = dir / std::format("cookies-{}-{}.txt", plat::process_id(),
                                  std::chrono::steady_clock::now().time_since_epoch().count());

    if (auto wrote = plat::create_private_file(path, to_netscape(cookies)); !wrote)
        return std::unexpected(std::format("cannot create the cookie jar: {}",
                                           wrote.error()));

    m_path = std::move(path);
    // Count only. The whole point of this type is that the values never reach a
    // log, and a debug line quoting one would outlive the session it belongs to.
    LOG_DEBUG("wrote {} cookies to a private jar", cookies.size());
    return {};
}

void CookieJar::discard() {
    if (m_path.empty()) return;
    std::error_code ec;
    std::filesystem::remove(m_path, ec);
    m_path.clear();
}

}  // namespace siphon::http
