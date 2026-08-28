# What still needs a real browser

Everything else is automated. `tests/run-all.sh` covers the engine, the
protocol, the daemon, the relay, the extension's structure and the installer,
with no network and no browser.

This list is what genuinely cannot be proven without Chrome running the
extension, which is the only reason it is a manual list rather than a script.
Each item is here because it depends on browser behaviour that no local
stand-in reproduces.

## Setup

```sh
premake5 gmake && make -C build -j$(nproc) config=release
./install.sh
```

Then load the extension: `chrome://extensions` → Developer mode → **Load
unpacked** → `~/.local/share/siphon/extension`.

The id Chrome shows must be the one in `packaging/extension-id.txt`. A different
id means the pinned key did not survive, and the native host will refuse the
connection — `chrome://extensions` shows "Specified native messaging host not
found" or the port closes immediately.

Watch the daemon while testing: `journalctl --user -u siphond -f`, or run
`SIPHON_LOG=debug siphond` in a terminal after `systemctl --user stop
siphond.socket siphond.service`.

## The checks

1. **The port connects and holds.** Open the popup: it should say *connected*
   and print siphond's build. Leave the browser idle for two minutes, then open
   it again — still connected. This is what `minimum_chrome_version: 105` is
   for; on older Chrome the service worker dies after 30 idle seconds and the
   popup comes back empty.

2. **Progress is pushed, not polled.** Start a large download and watch the
   toolbar badge and the popup update roughly twice a second without the popup
   being reopened. The predecessor polled once a minute; if that behaviour is
   back, the subscription is not working.

3. **Interception fires.** Click a link to a large file. Chrome's own download
   shelf must *not* appear; the file shows up in the popup instead. Check
   `chrome://downloads` — the cancelled entry should have been erased rather
   than left looking like a failure.

4. **The captured context is real.** This is the one that matters most, and the
   only one that cannot be faked locally: log in to a site, then download
   something only a logged-in user can get. It must succeed. Then confirm the
   daemon logged header *names* only — `journalctl --user -u siphond | grep -i
   cookie` must never show a value.

5. **A single-use URL retreats correctly.** Find a download whose URL is signed
   and expires on first use (many file hosts and cloud storage links are). The
   daemon fails with 401 or 403 and the extension hands it back to Chrome, which
   finishes it. A notification says so. The failure mode this guards against is
   losing the download entirely.

6. **Redirects keep the session.** Download something from a site whose link is
   on the origin and whose bytes are on a CDN. It must succeed, and the CDN must
   not receive the session cookie — that is the jar doing per-request matching
   rather than a replayed `Cookie:` header following the redirect.

7. **A `blob:` link is refused politely.** Right-click a blob-backed media
   element and choose *Download with siphon*. It must explain that the link only
   exists inside the page, not fail silently or queue something that cannot work.

8. **Socket activation.** `systemctl --user stop siphond.service`, then open the
   popup. The daemon starts on its own and the popup says connected — nothing
   should ever tell the user to launch anything.

9. **Downloads outlive the browser.** Start a large download, quit Chrome
   entirely, wait, then `siphon list` from a terminal. It is still going. Reopen
   Chrome and the popup shows it again.

## The GUI

No automated suite. It is driven in a **nested compositor** rather than on the
live session, so synthetic clicks cannot land in whatever window happens to be
focused and a stuck modifier cannot escape into the desktop:

```sh
vc box start siphongui --size 1280x760 --hide 4
ln -sf "$XDG_RUNTIME_DIR/vc-siphongui" "$WORK/run/vc-siphongui"
env XDG_RUNTIME_DIR="$WORK/run" WAYLAND_DISPLAY=vc-siphongui \
    QT_QPA_PLATFORM=wayland ./bin/Release/siphon-gui &
vc in siphongui move 400 218 click left 2      # open a download window
vc shot siphongui siphon out.png
```

The Wayland socket has to be symlinked because siphond's socket path is derived
from `XDG_RUNTIME_DIR` too, and the app needs a private one for the daemon while
still finding the compositor.

Four traps, all of which cost time here:

- **`--hide 4`, always.** Without it the box is a 1400x900 window that appears on
  whatever workspace the user is looking at, and an app launched with an
  isolated `HOME` has no Qt theme config, so it comes up in default light. On a
  dark desktop that is a flashbang to the face. Hide it on a workspace nobody is
  on and screenshot it there.
- **`siphon-gui` is single-instance.** A second launch hands off to the running
  one and exits, so "kill and relaunch" silently keeps testing the old binary
  unless the first process actually died. Check with
  `pgrep -af '[b]in/Release/siphon-gui'`.
- **Isolating `XDG_RUNTIME_DIR` does not isolate the single-instance socket.**
  Qt puts `QLocalServer` sockets in `/tmp`, not the runtime directory, so a
  boxed launch still finds the session's running window and exits with status 0
  and an empty log — which looks exactly like a crash at startup. `pkill -x
  siphon-gui` first. The socket is `/tmp/siphon-gui-<uid>`.
- **`pkill -f` matches the invoking shell.** The bracket trick is not enough on
  its own when the same command also *launches* the binary, because the shell's
  argv then contains the unbracketed path as well. Kill in a separate command.

Worth looking at, because none of it is asserted anywhere:

- the progress column fills left to right, not bottom to top (Breeze draws a
  vertical bar for a hand-built `QStyleOptionProgressBar`, which is why the
  delegate paints it directly)
- the rate graph in a download window grows from the left and then scrolls
- the tray icon's ring tracks aggregate progress, and a completion notification
  actually appears
