# siphon

A download manager: a daemon that does the downloading, a Chrome extension, a
desktop app, and a command line.

![The desktop app](docs/gui.png)

## Features

- Multi-connection downloads, re-split in flight
- Connection count measured per host, not configured
- Resume after a pause, a crash or a reboot
- Retries a dropped connection instead of failing the download
- Several mirrors per download, with a failing one dropped mid-flight
- Metalink 3 and 4, and SHA-256 verification
- Replays the browser's cookies, `Authorization`, `User-Agent` and `Referer`
- Media pages through yt-dlp, plus `blob:` and `data:` links
- Written in place: no `.part` file, no merge pass
- Downloads sorted into folders by file type
- Speed and concurrency limits shared across every client
- Downloads keep running with every window closed
- Extension, desktop app and CLI are all first-class clients

## Install

```sh
git clone https://github.com/mKonic/siphon
cd siphon
./install.sh
```

Then load the extension: `chrome://extensions` → Developer mode → **Load
unpacked** → `~/.local/share/siphon/extension`.

On Arch, `cd packaging && makepkg -si` builds a package instead.

Needs a C++23 compiler, premake5 and libcurl. Qt6 (desktop app) and yt-dlp
(media pages) are optional. Linux only for now.

## Usage

```sh
siphon add <url>                       # queue a download
siphon add <url> --media               # hand a page to yt-dlp
siphon add <url> --metalink            # follow a .meta4 / .metalink
siphon list                            # every task
siphon watch                           # follow progress
siphon pause|resume|cancel|remove <id>
siphon reveal <id>                     # show the file in the file manager
siphon clear                           # forget every finished task
siphon limit --rate 2M --active 3
siphon config --sort-by-type on

siphon-gui [--tray] [url]              # the desktop app
```

Downloads go to `~/Downloads`. `siphon --help` lists the rest.

## Extension

<img src="docs/popup.png" alt="The extension popup" width="380">

Paste a URL, or let siphon take over what Chrome was about to download. Click a
name to open its folder with the file selected. **Clear all** removes the
finished downloads and leaves the running ones alone.

## Desktop app

<img src="docs/download.png" alt="A download's own window" width="420">

Double-click a download for its own window, with a rate graph and the live
connection count. `--tray` starts in the system tray.

## Build

```sh
premake5 gmake
make -C build -j8 config=release
tests/run-all.sh
```

## License

GPL-3.0-or-later. See [COPYING](COPYING).
