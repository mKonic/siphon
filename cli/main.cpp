// siphon -- the command-line client.
//
// A first-class client, not a debugging aid. Everything the browser extension
// can ask siphond to do is reachable from here, which is what keeps the daemon
// honest: a capability that is only usable through the extension is one whose
// protocol nobody has had to think about twice.

#include "core/categories.h"
#include "core/client.h"
#include "core/log.h"
#include "proto/siphon_proto.h"
#include "proto/siphon_version.h"

#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <format>
#include <string>
#include <vector>

using nlohmann::json;
namespace P = siphon::proto;
using namespace siphon;

namespace {

int usage(int code) {
    std::fprintf(code ? stderr : stdout,
        "usage: siphon <command> [args]\n"
        "\n"
        "  add <url> [options]   queue a download\n"
        "      --dir <path>         where to save it (default ~/Downloads)\n"
        "      --name <filename>    override the name the server suggests\n"
        "      --connections <n>    fixed count; omit to let siphond measure it\n"
        "      --header '<K: V>'    send this header; repeatable\n"
        "      --media              the URL is a page with a video or audio on\n"
        "                           it, not a direct link: hand it to yt-dlp\n"
        "      --format <spec>      what yt-dlp should pick, e.g. 'bv*+ba/b'\n"
        "                           (implies --media; omit for yt-dlp's default)\n"
        "      --mirror <url>       another place serving the same bytes;\n"
        "                           repeatable. Segments are spread across them\n"
        "                           and a mirror that keeps failing is dropped\n"
        "      --sha256 <hex>       verify the finished file against this;\n"
        "                           a file that does not match is deleted\n"
        "      --metalink           the URL is a Metalink document listing the\n"
        "                           real mirrors and hash, not the file itself\n"
        "  list                  show every task\n"
        "  watch                 follow progress until interrupted\n"
        "  pause <id>            stop a task, keeping what it has\n"
        "  resume <id>           continue a paused or failed task\n"
        "  cancel <id>           stop it and discard the partial file\n"
        "  remove <id>           forget a finished task\n"
        "  clear                 forget every finished task at once. Running,\n"
        "                        queued and paused ones are left alone\n"
        "  reveal <id>           show the file in the desktop's file manager\n"
        "  credentials <id> [options]\n"
        "                        re-supply the request context of a task that\n"
        "                        lost it across a restart (see `list`)\n"
        "      --header '<K: V>'    repeatable\n"
        "      --cookie '<domain> <name>=<value>'\n"
        "                           repeatable\n"
        "  limit [options]       show or change the daemon-wide limits\n"
        "      --rate <n>           bytes per second across all downloads,\n"
        "                           0 for none (suffixes: 500k, 2M)\n"
        "      --active <n>         how many downloads run at once\n"
        "  config [options]      show or change how siphond files downloads\n"
        "      --sort-by-type on|off\n"
        "                           put each download in a folder named for its\n"
        "                           kind (Video, Programs, Documents, ...)\n"
        "      --folder <kind>=<name>\n"
        "                           call that kind's folder something else;\n"
        "                           an empty name leaves it in the base\n"
        "                           directory. Repeatable, e.g. video=Films\n"
        "      --folder-default <kind>\n"
        "                           undo one, back to the built-in name\n"
        "      --ext <extension>=<kind>\n"
        "                           file that extension as a different kind,\n"
        "                           e.g. deb=documents. Repeatable\n"
        "      --ext-default <extension>\n"
        "                           undo one, back to the built-in table\n"
        "  ping                  check siphond is running; report both versions\n"
        "  version               print this client's version\n"
        "\n"
        "Set SIPHON_LOG=debug for protocol-level logging on stderr.\n");
    return code;
}

std::string human_bytes(int64_t n) {
    if (n < 0) return "?";
    static const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = (double)n;
    int u = 0;
    while (v >= 1024.0 && u < 4) { v /= 1024.0; ++u; }
    return u == 0 ? std::format("{} {}", (int64_t)v, units[u])
                  : std::format("{:.1f} {}", v, units[u]);
}

std::string human_rate(double bytes_per_sec) {
    if (bytes_per_sec <= 0) return "";
    return human_bytes((int64_t)bytes_per_sec) + "/s";
}

// A task line, one per row, aligned enough to scan a column at a time.
void print_task(const json& t) {
    const auto total = t.value("total", (int64_t)-1);
    const auto done = t.value("downloaded", (int64_t)0);
    const auto state = t.value("state", std::string("?"));

    std::string progress;
    if (total > 0)
        progress = std::format("{:5.1f}%  {} / {}", 100.0 * (double)done / (double)total,
                               human_bytes(done), human_bytes(total));
    else
        progress = human_bytes(done);

    std::printf("%4d  %-12s %-28s %s", t.value("id", 0), state.c_str(),
                t.value("filename", std::string("(pending)")).substr(0, 28).c_str(),
                progress.c_str());

    if (const auto rate = t.value("rate", 0.0); rate > 0)
        std::printf("  %s", human_rate(rate).c_str());
    if (const auto conns = t.value("connections", 0); conns > 0)
        std::printf("  [%d conn]", conns);
    std::printf("\n");
    if (t.value("needs_credentials", false))
        std::printf("      needs credentials -- it was restored without the session "
                    "it was added with\n");
    if (t.contains("error"))
        std::printf("      %s\n", t["error"].get<std::string>().c_str());
}

int print_version() {
    std::printf("siphon %s (build %d, protocol %s, %u features)\n",
                kVersionName, kBuild, P::version_string().c_str(),
                P::kFeatureCount);
    return 0;
}

// Every command but `version` needs a live daemon, and all of them want the
// same failure message when there is not one.
bool open_client(Client& client, std::string& error) {
    if (!client.connect("cli", error)) return false;
    if (!client.mismatch().empty())
        std::fprintf(stderr, "siphon: %s\n", client.mismatch().c_str());
    return true;
}

int cmd_ping() {
    Client client;
    std::string error;
    if (!open_client(client, error)) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }

    const json& d = client.daemon_info();
    std::printf("siphond   %s (build %d)\n",
                d.value("name", std::string("unknown")).c_str(), d.value("build", 0));
    std::printf("protocol  %s, %d features\n",
                P::version_string((uint16_t)d.value("protocol", 0)).c_str(),
                d.value("features", 0));
    std::printf("client    %s (build %d)\n", kVersionName, kBuild);
    std::printf("socket    %s\n", P::socket_path().c_str());

    // A mismatch is the whole reason ping reports two builds rather than
    // printing "ok", so it is an error exit, not a note.
    return client.mismatch().empty() ? 0 : 1;
}

int cmd_add(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "siphon: add needs a URL\n");
        return 2;
    }

    json req;
    req["type"] = P::msg::kAdd;
    req["url"] = argv[2];

    std::vector<std::string> headers;
    std::vector<std::string> mirrors;
    for (int i = 3; i < argc; ++i) {
        const std::string flag = argv[i];
        const bool has_value = i + 1 < argc;
        if (flag == "--dir" && has_value) req["save_dir"] = argv[++i];
        else if (flag == "--name" && has_value) req["filename"] = argv[++i];
        else if (flag == "--connections" && has_value) req["connections"] = std::atoi(argv[++i]);
        else if (flag == "--header" && has_value) headers.emplace_back(argv[++i]);
        // Explicit rather than sniffed from the URL: a video page and a direct
        // link are the same string shape, and only the person typing knows which
        // this is.
        else if (flag == "--mirror" && has_value) mirrors.push_back(argv[++i]);
        else if (flag == "--sha256" && has_value) req["sha256"] = argv[++i];
        else if (flag == "--metalink") req["metalink"] = true;
        else if (flag == "--media") req["kind"] = "media";
        // A format spec is meaningless to the HTTP engine, so asking for one is
        // an unambiguous statement of which engine is wanted. Making it imply
        // --media saves the error message that would otherwise be the only
        // possible outcome of giving one without the other.
        else if (flag == "--format" && has_value) {
            req["format"] = argv[++i];
            req["kind"] = "media";
        }
        else {
            std::fprintf(stderr, "siphon: unexpected argument '%s'\n", flag.c_str());
            return 2;
        }
    }
    if (!headers.empty()) req["headers"] = headers;
    if (!mirrors.empty()) req["mirrors"] = mirrors;

    Client client;
    std::string error;
    if (!open_client(client, error)) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }

    auto reply = client.request(std::move(req), error);
    if (!reply) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }
    if (!reply->value("ok", false)) {
        std::fprintf(stderr, "siphon: %s\n",
                     reply->value("error", std::string("add failed")).c_str());
        return 1;
    }
    std::printf("queued as task %d\n", reply->value("task", 0));
    return 0;
}

int cmd_list() {
    Client client;
    std::string error;
    if (!open_client(client, error)) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }

    json req;
    req["type"] = P::msg::kList;
    auto reply = client.request(std::move(req), error);
    if (!reply) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }

    const auto& tasks = (*reply)["tasks"];
    if (!tasks.is_array() || tasks.empty()) {
        std::printf("no downloads\n");
        return 0;
    }
    std::printf("  id  state        file                         progress\n");
    for (const auto& t : tasks) print_task(t);
    return 0;
}

// "2M" -> 2097152. A limit is the one number a person types by hand, and
// making them count zeroes is a way of getting it wrong by a factor of 1000.
int64_t parse_rate(const std::string& text, bool& ok) {
    ok = false;
    if (text.empty()) return 0;
    size_t end = 0;
    const double value = std::stod(text, &end);
    if (value < 0) return 0;
    int64_t multiplier = 1;
    if (end < text.size()) {
        switch (std::tolower((unsigned char)text[end])) {
            case 'k': multiplier = 1024; break;
            case 'm': multiplier = 1024 * 1024; break;
            case 'g': multiplier = 1024LL * 1024 * 1024; break;
            default: return 0;   // ok stays false
        }
    }
    ok = true;
    return (int64_t)(value * (double)multiplier);
}

int cmd_limit(int argc, char** argv) {
    json req;
    req["type"] = P::msg::kLimit;

    for (int i = 2; i < argc; ++i) {
        const std::string flag = argv[i];
        const bool has_value = i + 1 < argc;
        if (flag == "--rate" && has_value) {
            bool ok = false;
            const int64_t rate = parse_rate(argv[++i], ok);
            if (!ok) {
                std::fprintf(stderr, "siphon: cannot read '%s' as a rate "
                                     "(try 500k, 2M, or 0)\n", argv[i]);
                return 2;
            }
            req["bytes_per_sec"] = rate;
        } else if (flag == "--active" && has_value) {
            req["max_active"] = std::atoi(argv[++i]);
        } else {
            std::fprintf(stderr, "siphon: unexpected argument '%s'\n", flag.c_str());
            return 2;
        }
    }

    Client client;
    std::string error;
    if (!open_client(client, error)) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }
    auto reply = client.request(std::move(req), error);
    if (!reply) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }
    if (!reply->value("ok", false)) {
        std::fprintf(stderr, "siphon: %s\n",
                     reply->value("error", std::string("failed")).c_str());
        return 1;
    }
    const auto rate = reply->value("bytes_per_sec", (int64_t)0);
    std::printf("rate    %s\n", rate > 0 ? human_rate((double)rate).c_str() : "unlimited");
    std::printf("active  %d at a time\n", reply->value("max_active", 0));
    return 0;
}

// `siphon credentials <id> --header ... --cookie ...`
//
// The CLI cannot read the browser's session, so this is not the path most
// people will use -- the extension re-supplies its own capture automatically.
// It exists because a verb only the extension can reach is one whose protocol
// nobody has had to think about twice, and because someone holding a token
// from `curl -v` should be able to hand it over without a browser at all.
int cmd_credentials(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "siphon: credentials needs a task id (see `siphon list`)\n");
        return 2;
    }

    json req;
    req["type"] = P::msg::kCredentials;
    req["task"] = std::atoi(argv[2]);

    std::vector<std::string> headers;
    json cookies = json::array();
    for (int i = 3; i < argc; ++i) {
        const std::string flag = argv[i];
        const bool has_value = i + 1 < argc;
        if (flag == "--header" && has_value) {
            headers.emplace_back(argv[++i]);
        } else if (flag == "--cookie" && has_value) {
            const std::string spec = argv[++i];
            const auto space = spec.find(' ');
            const auto equals = spec.find('=', space == std::string::npos ? 0 : space);
            if (space == std::string::npos || equals == std::string::npos) {
                std::fprintf(stderr,
                    "siphon: --cookie wants '<domain> <name>=<value>', got '%s'\n",
                    spec.c_str());
                return 2;
            }
            json c;
            c["domain"] = spec.substr(0, space);
            c["name"] = spec.substr(space + 1, equals - space - 1);
            c["value"] = spec.substr(equals + 1);
            c["path"] = "/";
            cookies.push_back(std::move(c));
        } else {
            std::fprintf(stderr, "siphon: unexpected argument '%s'\n", flag.c_str());
            return 2;
        }
    }
    if (headers.empty() && cookies.empty()) {
        std::fprintf(stderr, "siphon: credentials needs at least one --header "
                             "or --cookie\n");
        return 2;
    }
    if (!headers.empty()) req["headers"] = headers;
    if (!cookies.empty()) req["cookies"] = std::move(cookies);

    Client client;
    std::string error;
    if (!open_client(client, error)) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }
    auto reply = client.request(std::move(req), error);
    if (!reply) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }
    if (!reply->value("ok", false)) {
        std::fprintf(stderr, "siphon: %s\n",
                     reply->value("error", std::string("failed")).c_str());
        return 1;
    }

    const int task = reply->value("task", 0);
    if (reply->value("needs_credentials", false)) {
        // Accepted, but nothing in it can authenticate anything -- say so rather
        // than let the user find out at the next 401.
        std::printf("task %d: context replaced, but it still has no credential "
                    "(no cookies and no Authorization header)\n", task);
        return 1;
    }
    std::printf("task %d: credentials supplied -- `siphon resume %d`\n", task, task);
    return 0;
}

// `--folder video=Films` and `--ext deb=documents` share a shape, and a `=`
// missing from either is the same mistake with the same fix.
bool split_assignment(const std::string& flag, const std::string& text,
                      std::string& key, std::string& value) {
    const auto eq = text.find('=');
    if (eq == std::string::npos || eq == 0) {
        std::fprintf(stderr, "siphon: %s wants <name>=<value>, got '%s'\n",
                     flag.c_str(), text.c_str());
        return false;
    }
    key = text.substr(0, eq);
    value = text.substr(eq + 1);
    return true;
}

int cmd_config(int argc, char** argv) {
    json req;
    req["type"] = P::msg::kConfig;

    for (int i = 2; i < argc; ++i) {
        const std::string flag = argv[i];
        const bool has_value = i + 1 < argc;
        if (flag == "--sort-by-type" && has_value) {
            const std::string value = argv[++i];
            if (value == "on" || value == "true" || value == "1") req["sort_by_type"] = true;
            else if (value == "off" || value == "false" || value == "0") req["sort_by_type"] = false;
            else {
                std::fprintf(stderr, "siphon: --sort-by-type wants on or off, "
                                     "got '%s'\n", value.c_str());
                return 2;
            }
        } else if ((flag == "--folder" || flag == "--ext") && has_value) {
            std::string key, value;
            if (!split_assignment(flag, argv[++i], key, value)) return 2;
            // The daemon is what validates these -- it is the half that has to
            // create the directory, and a second copy of the rules here would be
            // a second thing to keep in step with it. The CLI's job is to get
            // the strings onto the wire unmangled.
            req[flag == "--folder" ? "folders" : "extensions"][key] = value;
        } else if ((flag == "--folder-default" || flag == "--ext-default") && has_value) {
            // null is how the wire spells "drop this override"; an empty string
            // is a different instruction ("no folder for this kind") and the two
            // must not be spelled the same way.
            req[flag == "--folder-default" ? "folders" : "extensions"][argv[++i]] = nullptr;
        } else {
            std::fprintf(stderr, "siphon: unexpected argument '%s'\n", flag.c_str());
            return 2;
        }
    }

    Client client;
    std::string error;
    if (!open_client(client, error)) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }
    auto reply = client.request(std::move(req), error);
    if (!reply) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }
    if (!reply->value("ok", false)) {
        std::fprintf(stderr, "siphon: %s\n",
                     reply->value("error", std::string("failed")).c_str());
        return 1;
    }
    std::printf("sort-by-type  %s\n",
                reply->value("sort_by_type", false) ? "on" : "off");

    // The daemon sends its overrides; the defaults come from the same core this
    // binary links, so what is printed is what the daemon would actually do.
    CategoryRules rules;
    std::string why;
    if (!rules.merge_json(*reply, why)) {
        std::fprintf(stderr, "siphon: siphond sent category rules this build "
                             "cannot read (%s)\n", why.c_str());
        return 1;
    }

    for (const auto& [category, folder] : rules.effective_folders())
        std::printf("folder        %-11s %s\n", category_name(category),
                    folder.empty() ? "(the download directory)" : folder.c_str());
    for (const auto& [ext, category] : rules.extensions())
        std::printf("extension     .%-10s %s\n", ext.c_str(), category_name(category));
    return 0;
}

int cmd_task_verb(const char* verb, int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "siphon: %s needs a task id (see `siphon list`)\n", verb);
        return 2;
    }

    Client client;
    std::string error;
    if (!open_client(client, error)) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }

    json req;
    req["type"] = verb;
    req["task"] = std::atoi(argv[2]);
    auto reply = client.request(std::move(req), error);
    if (!reply) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }
    if (!reply->value("ok", false)) {
        std::fprintf(stderr, "siphon: %s\n",
                     reply->value("error", std::string("failed")).c_str());
        return 1;
    }
    std::printf("task %d: %s\n", reply->value("task", 0), verb);
    return 0;
}

int cmd_clear() {
    Client client;
    std::string error;
    if (!open_client(client, error)) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }

    json req;
    req["type"] = P::msg::kClear;
    auto reply = client.request(std::move(req), error);
    if (!reply) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }
    if (!reply->value("ok", false)) {
        std::fprintf(stderr, "siphon: %s\n",
                     reply->value("error", std::string("failed")).c_str());
        return 1;
    }

    const auto removed = reply->value("removed", std::vector<int>{});
    // Naming a count of nothing as "cleared 0 tasks" reads like a failure. Say
    // what was true instead: there was nothing to clear.
    if (removed.empty()) {
        std::printf("nothing finished to clear\n");
        return 0;
    }
    std::printf("cleared %zu task%s\n", removed.size(),
                removed.size() == 1 ? "" : "s");
    return 0;
}

int cmd_watch() {
    Client client;
    std::string error;
    if (!open_client(client, error)) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }

    client.on_event([](const json& message) {
        const auto type = message.value("type", std::string());
        if (type == P::msg::kProgress) {
            for (const auto& t : message["tasks"]) print_task(t);
        } else if (type == P::msg::kTaskState) {
            std::printf("task %d: %s%s\n", message.value("id", 0),
                        message.value("state", std::string("?")).c_str(),
                        message.contains("error")
                            ? ("  " + message["error"].get<std::string>()).c_str()
                            : "");
        }
        std::fflush(stdout);
    });

    json req;
    req["type"] = P::msg::kSubscribe;
    if (!client.request(std::move(req), error)) {
        std::fprintf(stderr, "siphon: %s\n", error.c_str());
        return 1;
    }

    // Pushes arrive unprompted from here on. Ctrl-C is the exit; there is
    // nothing to clean up, because the daemon drops the subscription when the
    // socket closes.
    while (client.pump(error)) {}
    std::fprintf(stderr, "siphon: %s\n", error.c_str());
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return usage(2);

    const std::string cmd = argv[1];
    if (cmd == "-h" || cmd == "--help" || cmd == "help") return usage(0);
    if (cmd == "-V" || cmd == "--version" || cmd == "version") return print_version();
    if (cmd == "ping") return cmd_ping();
    if (cmd == "add") return cmd_add(argc, argv);
    if (cmd == "list") return cmd_list();
    if (cmd == "watch") return cmd_watch();
    if (cmd == "limit") return cmd_limit(argc, argv);
    if (cmd == "credentials") return cmd_credentials(argc, argv);
    if (cmd == "config") return cmd_config(argc, argv);
    if (cmd == "clear") return cmd_clear();
    if (cmd == "pause" || cmd == "resume" || cmd == "cancel" ||
        cmd == "remove" || cmd == "reveal")
        return cmd_task_verb(cmd.c_str(), argc, argv);

    std::fprintf(stderr, "siphon: unknown command '%s'\n\n", cmd.c_str());
    return usage(2);
}
