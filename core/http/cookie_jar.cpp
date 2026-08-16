#include "core/http/cookie_jar.h"

#include "core/log.h"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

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

    // $XDG_RUNTIME_DIR is a tmpfs only this user can enter and is wiped at
    // logout -- the right place for a file full of session cookies. /tmp is the
    // fallback and is world-readable, so the 0600 below is what has to hold
    // there.
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    const auto dir = std::filesystem::path(runtime && *runtime ? runtime : "/tmp") /
                     std::format("siphon-{}", ::getuid());
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return std::unexpected(std::format("cannot create {}: {}", dir.string(),
                                               ec.message()));
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, ec);

    auto path = dir / std::format("cookies-{}-{}.txt", ::getpid(),
                                  std::chrono::steady_clock::now().time_since_epoch().count());

    // O_EXCL so this cannot be talked into writing through a symlink somebody
    // else planted, and 0600 set at creation rather than after -- a chmod after
    // the fact leaves a window where the file is readable.
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return std::unexpected(std::format("cannot create the cookie jar: {}",
                                           std::strerror(errno)));

    const std::string body = to_netscape(cookies);
    size_t written = 0;
    while (written < body.size()) {
        const ssize_t n = ::write(fd, body.data() + written, body.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            const std::string err = std::format("cannot write the cookie jar: {}",
                                                std::strerror(errno));
            ::close(fd);
            std::filesystem::remove(path, ec);
            return std::unexpected(err);
        }
        written += (size_t)n;
    }
    ::close(fd);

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
