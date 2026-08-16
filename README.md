# siphon

A fast, reliable download manager for Linux, with a Chrome extension.

## Features

- Downloads split across several connections, re-split in flight as connections finish
- Connection count measured per host rather than configured, with a learned ceiling
- A dropped connection is retried, not reported: a download fails only once retrying stops gaining bytes
- Resume after a pause, a crash or a reboot
- Refuses to resume a file that changed on the server instead of splicing two revisions
- Several mirrors per download, spread across sources, with a failing one dropped mid-flight
- Metalink 3 and 4, plus `Link: rel=duplicate` and `Digest: sha-256` from ordinary responses
- SHA-256 verification; a file that does not match its published digest is deleted
- Media pages handed to yt-dlp as a second kind of task, pausable and resumable like any other
- `blob:` and `data:` links saved by streaming the bytes out of the page
- Written in place: one `fallocate`, then `pwrite` at absolute offsets — no `.part` files, no merge pass
- Chrome extension replays the browser's real request: cookies, `Authorization`, `User-Agent`, `Referer`
- Cookies handed over as a jar, so a redirect to a CDN neither leaks nor drops the session
- Single-use links handed back to Chrome instead of failing
- Downloads live in a daemon and keep running with every window closed
- Desktop app: task list, per-download progress windows with a rate graph, tray icon, notifications
- Downloads filed into folders by kind — Video, Programs, Documents, Music, Compressed
- Speed limit and concurrent-download limit, applied across every client
- Full command-line client
- Header values are never logged; session credentials are never written to disk
- Started on demand by systemd socket activation, exits when idle

## Requirements

premake5, a C++23 compiler and libcurl. Qt6 (Widgets, DBus, Network) for the
desktop app — without it the rest still builds. yt-dlp, if you want media pages;
siphond reports whether it found one and the clients hide the option when it did
not.

## Compilation

```sh
premake5 gmake
make -C build -j$(nproc) config=release
```

Binaries land in `bin/Release/`. Use `config=debug` for a debug build.

## Installation

```sh
./scripts/install.sh              # binaries, host manifest, systemd units
./scripts/install.sh --uninstall
```

No root; everything under `$HOME`. Then load the extension once:
`chrome://extensions` → Developer mode → **Load unpacked** →
`~/.local/share/siphon/extension`.

## Usage

```sh
siphon add <url> [--dir D] [--connections N] [--header 'K: V']
siphon add <url> --media [--format 'bv*+ba/b']     # hand a page to yt-dlp
siphon add <url> --mirror <url> --sha256 <hex>     # several sources, verified
siphon add <url> --metalink                        # follow a .meta4 / .metalink
siphon list
siphon watch                  # follow progress
siphon pause|resume|cancel|remove <id>
siphon limit --rate 2M --active 3
siphon config --sort-by-type on
siphon credentials <id> --header 'K: V' --cookie '<domain> <name>=<value>'
siphon ping

siphon-gui [--tray] [url]
```

Downloads default to `~/Downloads`. Omitting `--connections` lets siphond
measure it. `siphon --help` lists the folder and extension overrides that
`config` accepts.

A `blob:` or `data:` link has no address siphond can fetch, so it is saved from
the browser: right-click it and choose **Download with siphon**.
