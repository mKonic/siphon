# siphon

A download manager: a daemon that does the fetching, a Chrome extension that
hands it what the browser was about to download, a desktop app, and a command
line.

![The desktop app](docs/gui.png)

C++23, premake5, libcurl. Qt6 for the desktop app, which is optional. Nothing
else is vendored.

Linux is what builds and runs today. Everything the operating system has an
opinion about is already split into a `_posix.cpp`/`_win32.cpp` pair behind a
shared header, and premake picks the half — so the Windows halves are in the
tree, but they are scaffolding rather than a build you can run yet.

## What it does

- **Several connections per download, re-split in flight.** A segment is not a
  fixed carve-up decided at the start: when one connection finishes, its
  neighbour's remaining range is split and handed over, so the last connection
  standing is never the one holding all the work.
- **The connection count is measured, not configured.** siphond ramps up while
  more connections keep paying and stops when they stop, remembers the ceiling
  per host, and obeys a `429` over anything you typed. `--connections N` is
  there when you want to overrule it.
- **A dropped connection is retried, not reported.** A download fails once
  retrying stops gaining bytes, not the first time a socket dies.
- **Resume after a pause, a crash, or a reboot,** from a sidecar segment map —
  and a refusal to resume a file that changed on the server rather than splicing
  two revisions together.
- **Mirrors.** Several sources per download with segments spread across them and
  a failing one dropped mid-flight; Metalink 3 and 4, plus `Link: rel=duplicate`
  and `Digest: sha-256` picked out of ordinary responses. SHA-256 is verified and
  a file that does not match its published digest is deleted.
- **The browser's real request, replayed.** Cookies as a jar, `Authorization`,
  `User-Agent`, `Referer` — so a redirect to a CDN neither leaks the session nor
  drops it, and a single-use link that cannot be replayed is handed back to
  Chrome instead of failing.
- **Media pages** handed to yt-dlp as a second kind of task, pausable and
  resumable like any other. `blob:` and `data:` links are saved by streaming the
  bytes out of the page, since there is no address a daemon could fetch.
- **Written in place.** One `fallocate`, then `pwrite` at absolute offsets: no
  `.part` file, no merge pass, no second copy of a large download on the disk.
- **Filed by kind** into Video, Programs, Documents, Music and Compressed, with
  the folder names and the extension table both overridable.
- **One daemon, several clients.** Downloads keep running with every window
  closed, and a change made in one client shows up in the others.

## The extension

<img src="docs/popup.png" alt="The extension popup" width="380">

It takes over Chrome's downloads, and the popup is the whole interface: paste a
URL, or watch what the browser handed over. Clicking a download's name opens its
folder with the file selected. **Clear all** removes the finished ones —
anything still downloading, queued or paused stays, and no file is deleted.

<img src="docs/popup-cleared.png" alt="After Clear all" width="380">

Load it once, unpacked, from `~/.local/share/siphon/extension`
(`chrome://extensions` → Developer mode → **Load unpacked**). It reaches siphond
through `siphon-host`, a native-messaging relay that links neither the engine nor
curl and does nothing but carry frames in both directions.

## The desktop app

Double-clicking a download opens its own window: the segment and connection
count as they change, and a graph of the rate.

<img src="docs/download.png" alt="A download's own window" width="440">

`siphon-gui --tray` starts it in the system tray instead of a window.

## Repository layout

| Path | What |
|------|------|
| `core/` | The engine, as a static library: the HTTP transfer, the segment map, the connection tuner, resume, hashing, cookies, Metalink, the output file |
| `daemon/` | `siphond` — the task manager, the request surface, the progress broadcaster |
| `cli/` | `siphon`, the command-line client |
| `gui/` | `siphon-gui`, the Qt6 desktop app |
| `host/` | `siphon-host`, the Chrome native-messaging relay |
| `extension/` | The MV3 extension: service worker, popup, manifest |
| `proto/` | `siphon_proto.h` — the wire protocol, header-only, compiled into every peer |
| `tests/` | The unit suite and the shell suites for the relay, the extension and the installer |
| `packaging/` | systemd units, the desktop entry, the PKGBUILD |
| `scripts/` | Version stamping, moc, extension packing |

Nothing above the platform seam contains an `#ifdef _WIN32`: a file the
operating system has an opinion about is split in two and named for the half,
and the one exception is `proto/siphon_proto.h`, which has to stay header-only
so `siphon-host` can link almost nothing.

## Building

```sh
premake5 gmake
make -C build -j8 config=release
```

Binaries land in `bin/Release/`; `config=debug` for a debug build. Needs a C++23
compiler and libcurl. Qt6 (Widgets, DBus, Network) is looked for at configure
time and the desktop app is skipped without it. yt-dlp is looked up at run time,
so installing it later takes effect with no rebuild — siphond reports whether it
found one and the clients hide the option when it did not.

## Installing

```sh
./install.sh                 # build, test, then install into ~/.local
./install.sh --copy          # independent copies, so the clone is disposable
./install.sh --system        # /usr/local
./install.sh --uninstall
```

The default is a linked install: the prefix gets symlinks into this clone's
`bin/Release`, so `git pull && make -C build config=release` takes effect with no
reinstall — and moving the clone breaks it. `--copy` puts real copies under the
prefix instead. `--destdir DIR` stages a package rather than installing one.

It asks for no privilege, because siphon needs none: it is a per-user tool that
writes to one user's Downloads directory and holds one user's session cookies.

On Arch, `cd packaging && makepkg -si` builds a package instead, so pacman owns
the files. It installs the system-wide native-messaging manifests for Chrome and
Chromium; Brave, Edge and Vivaldi read per-user directories, so those still want
`./install.sh` run as the browsing user.

## Usage

```sh
siphon add <url> [--dir D] [--connections N] [--header 'K: V']
siphon add <url> --media [--format 'bv*+ba/b']     # hand a page to yt-dlp
siphon add <url> --mirror <url> --sha256 <hex>     # several sources, verified
siphon add <url> --metalink                        # follow a .meta4 / .metalink
siphon list
siphon watch                                       # follow progress
siphon pause|resume|cancel|remove <id>
siphon reveal <id>                                 # show the file in the file manager
siphon clear                                       # forget every finished task
siphon limit --rate 2M --active 3
siphon config --sort-by-type on
siphon credentials <id> --header 'K: V' --cookie '<domain> <name>=<value>'
siphon ping

siphon-gui [--tray] [url]
```

Downloads default to `~/Downloads`. Omitting `--connections` lets siphond measure
it. `siphon --help` lists the folder and extension overrides `config` accepts.

| Variable | Effect |
|---|---|
| `SIPHON_LOG` | `error`, `warn`, `info` (default), `debug`, `trace`. `debug` logs the protocol. |
| `SIPHON_YTDLP` | The yt-dlp to run. Otherwise the one on `PATH`. |

siphond is started on demand by systemd socket activation and exits when idle;
nothing has to be running for `siphon add` to work. Header values are never
logged, and session credentials are never written to disk — a task restored from
the state file says it needs its context re-supplied rather than retrying
without it.

## Versions

Every binary answers `--version`. The build number is `10000 + commits on HEAD`
and the name is `git describe --tags --always --dirty`, both produced by
`scripts/version.sh` and generated into a header before every build. Releasing is
tagging: `git tag v1.1` is the whole ceremony. A build made without git says
`unknown` rather than inventing a number.

Compatibility is a separate axis and hand-bumped: `kVersion` in
`proto/siphon_proto.h` is the wire format, compared for exact equality, and the
feature count beside it is what a client asks against — "is feature N supported"
rather than "is the version at least X", so a new optional capability does not
force a wire break. A mismatch names the artifact that is behind, never a
protocol number.

## Tests

```sh
tests/run-all.sh              # everything that needs no browser
bin/Release/siphon-tests      # the unit suite alone
bin/Release/siphon-tests manager   # one area; --list names them
```

The unit suite runs a real HTTP server in-process, so ranges, redirects,
truncated responses, gzip-on-a-range and a server that lies about its length are
all exercised against the actual engine rather than a mock. The shell suites
cover the relay, the extension's structure and the installer.
`tests/README-e2e.md` is the short list of things that genuinely need a browser.

## Licence

GPL-3.0-or-later. `COPYING` is the licence.
