#!/usr/bin/env bash
# Run the installer against a throwaway HOME and check where things landed.
#
# The installer is the part nobody tests and everybody runs. Its failure mode is
# a native messaging manifest pointing at a binary that is not there, which
# Chrome reports as "Specified native messaging host not found" and which looks
# exactly like an extension problem.
#
# Three shapes are exercised, because they write different things:
#   linked    the default; the prefix gets symlinks into bin/Release
#   --copy    independent files, so the clone is disposable
#   --destdir a staged package tree, which must touch no $HOME at all and must
#             contain no path pointing back into the build machine
set -uo pipefail

HERE="$(cd "$(dirname "$0")/.." && pwd)"
cd "$HERE"

FAKE_HOME="$(mktemp -d)"
STAGE="$(mktemp -d)"
BEFORE="$(mktemp -d)"
trap 'rm -rf "$FAKE_HOME" "$STAGE" "$BEFORE"' EXIT

# What the clone's extension/ looks like before anything runs, so "the install
# did not touch it" can be checked without depending on the tree being committed.
cp -r extension "$BEFORE/extension"

pass=0 fail=0
want() {  # want <description> <path>
    if [ -e "$2" ]; then pass=$((pass + 1)); else
        fail=$((fail + 1)); echo "  FAIL $1 ($2)"
    fi
}
check() { if [ "$1" = "0" ]; then pass=$((pass + 1)); else fail=$((fail + 1)); echo "  FAIL $2"; fi; }

# --skip-build everywhere: run-all.sh already refuses to start without a build,
# and re-running premake and make four times would make this suite the slowest
# thing in the tree by a wide margin.
install_run() { env HOME="$FAKE_HOME" SIPHON_INSTALL_NO_SYSTEMD=1 \
                    ./install.sh --skip-build --skip-tests "$@"; }

# Pretend Chrome is installed so the host manifest has somewhere to go.
mkdir -p "$FAKE_HOME/.config/google-chrome"

# --- the default: a linked install ----------------------------------------

install_run >"$FAKE_HOME/log" 2>&1
check $? "install.sh exited non-zero -- see below"
[ "$fail" = 0 ] || sed 's/^/       /' "$FAKE_HOME/log"

want "siphond installed"     "$FAKE_HOME/.local/bin/siphond"
want "siphon installed"      "$FAKE_HOME/.local/bin/siphon"
want "siphon-host installed" "$FAKE_HOME/.local/bin/siphon-host"
want "socket unit"           "$FAKE_HOME/.config/systemd/user/siphond.socket"
want "service unit"          "$FAKE_HOME/.config/systemd/user/siphond.service"
want "extension copied"      "$FAKE_HOME/.local/share/siphon/extension/manifest.json"
want "host manifest"         "$FAKE_HOME/.config/google-chrome/NativeMessagingHosts/com.siphon.host.json"

# Linked means linked. A copy here would mean `git pull && make` silently keeps
# running the binary from whenever the installer was last run.
[ -L "$FAKE_HOME/.local/bin/siphond" ]
check $? "the default install should symlink into bin/Release, but siphond is a real file"

# ...except the extension, which is always a copy: stamping the build number
# into a symlinked tree would rewrite the clone's own manifest.json, and
# `git describe --dirty` -- where the next build number comes from -- would
# then report every later build as dirty.
[ ! -L "$FAKE_HOME/.local/share/siphon/extension" ]
check $? "the extension must be copied, never linked (stamping would dirty the clone)"

# Compared against a snapshot taken before the install rather than against git:
# the property is "installing does not touch the clone", which has to hold with
# uncommitted edits in the tree too -- and that is exactly when someone is most
# likely to be running this.
diff -r "$BEFORE/extension" "$HERE/extension" >/dev/null 2>&1
check $? "installing modified the clone's extension/ -- the stamp leaked out of the copy"

# The unit ships with %h/.local/bin hardcoded. An install to any other prefix
# has to rewrite it, or systemd starts a binary that is not there and says only
# "No such file or directory".
UNIT="$FAKE_HOME/.config/systemd/user/siphond.service"
grep -q "^ExecStart=$FAKE_HOME/.local/bin/siphond$" "$UNIT"
check $? "the service unit's ExecStart was not rewritten to the install prefix"

HOST_JSON="$FAKE_HOME/.config/google-chrome/NativeMessagingHosts/com.siphon.host.json"
if [ -f "$HOST_JSON" ]; then
    # The trap: a manifest whose `path` does not exist. Chrome's error for that
    # names the host, not the missing file, and sends people looking at the
    # extension instead.
    python3 - "$HOST_JSON" "$FAKE_HOME" packaging/extension-id.txt <<'PY'
import json, pathlib, sys
m = json.loads(pathlib.Path(sys.argv[1]).read_text())
home, id_file = sys.argv[2], pathlib.Path(sys.argv[3]).read_text().strip()
problems = []
if m.get("type") != "stdio":
    problems.append("type must be stdio")
if m.get("name") != "com.siphon.host":
    problems.append(f"name is {m.get('name')!r}, must match the filename")
if not pathlib.Path(m.get("path", "")).is_file():
    problems.append(f"path points at nothing: {m.get('path')}")
origins = m.get("allowed_origins", [])
if origins != [f"chrome-extension://{id_file}/"]:
    problems.append(f"allowed_origins is {origins}, expected the pinned id {id_file}")
# Chrome rejects a wildcard here outright, so one in the file means no host at all.
if any("*" in o for o in origins):
    problems.append("allowed_origins cannot contain a wildcard")
if problems:
    print("       " + "\n       ".join(problems))
    sys.exit(1)
PY
    check $? "the native messaging manifest is wrong"

    # The extension the installer copied must be the one the manifest names.
    python3 - "$FAKE_HOME/.local/share/siphon/extension/manifest.json" packaging/extension-id.txt <<'PY'
import base64, hashlib, json, pathlib, sys
m = json.loads(pathlib.Path(sys.argv[1]).read_text())
digest = hashlib.sha256(base64.b64decode(m["key"])).hexdigest()[:32]
got = "".join(chr(ord('a') + int(c, 16)) for c in digest)
want = pathlib.Path(sys.argv[2]).read_text().strip()
sys.exit(0 if got == want else 1)
PY
    check $? "the installed extension's id is not the one the host manifest allows"

    # The copy must carry this build's number, not whatever was committed. That
    # number is the entire mechanism behind "which of your two halves is stale".
    python3 - "$FAKE_HOME/.local/share/siphon/extension/manifest.json" \
              "$(./scripts/version.sh manifest)" <<'PY'
import json, pathlib, sys
m = json.loads(pathlib.Path(sys.argv[1]).read_text())
sys.exit(0 if m.get("version") == sys.argv[2] else 1)
PY
    check $? "the installed extension was not stamped with this build's version"
fi

# The installed binary must actually run from where it landed.
"$FAKE_HOME/.local/bin/siphon" version >/dev/null 2>&1
check $? "the installed siphon does not run"

# --- the desktop app -------------------------------------------------------
# Skipped rather than failed when the GUI was not built: premake drops that
# project when Qt6 is absent, and a headless machine installing everything else
# is a supported outcome, not a broken one.
DESKTOP="$FAKE_HOME/.local/share/applications/siphon.desktop"
ICON="$FAKE_HOME/.local/share/icons/hicolor/128x128/apps/siphon.png"
if [ ! -x bin/Release/siphon-gui ]; then
    echo "  SKIP siphon-gui was not built (no Qt6), so the desktop entry is not checked"
else
    [ -x "$FAKE_HOME/.local/bin/siphon-gui" ]
    check $? "siphon-gui was built but not installed"

    [ -f "$DESKTOP" ]
    check $? "no .desktop entry, so the app never appears in a launcher"

    # An entry naming an icon that is not there gets a blank square in the
    # launcher and no error anywhere -- exactly the kind of silent failure this
    # suite exists for. The icon is drawn in code, so something has to write it.
    [ -s "$ICON" ]
    check $? "the .desktop entry names an icon that was never written"

    python3 - "$DESKTOP" "$FAKE_HOME" <<'PY2'
import configparser, os, sys
parser = configparser.ConfigParser(interpolation=None, strict=False)
parser.read(sys.argv[1])
entry = parser["Desktop Entry"]
problems = []

exec_line = entry.get("Exec", "")
binary = exec_line.split()[0] if exec_line else ""
if not binary or not os.access(binary, os.X_OK):
    problems.append(f"Exec points at something that is not executable: {binary!r}")
if entry.get("Type") != "Application":
    problems.append("Type must be Application")
if not entry.get("Icon"):
    problems.append("no Icon")
# The name a Wayland compositor matches the window against. Getting it wrong
# means the launcher shows a second, iconless entry while the app is running.
if entry.get("StartupWMClass") != "siphon-gui":
    problems.append("StartupWMClass must match the binary name for the window to "
                    "be associated with this entry")
if problems:
    print("       " + "\n       ".join(problems))
    sys.exit(1)
PY2
    check $? "the .desktop entry is wrong"
fi

# --- and the uninstall must take it back out -------------------------------

install_run --uninstall >>"$FAKE_HOME/log" 2>&1
for path in "$FAKE_HOME/.local/bin/siphond" "$FAKE_HOME/.config/systemd/user/siphond.socket" \
            "$FAKE_HOME/.config/systemd/user/siphond.service" \
            "$HOST_JSON" "$FAKE_HOME/.local/share/siphon/extension" \
            "$FAKE_HOME/.local/bin/siphon-gui" "$DESKTOP" "$ICON"; do
    if [ -e "$path" ] || [ -L "$path" ]; then
        fail=$((fail + 1)); echo "  FAIL uninstall left $path behind"
    else pass=$((pass + 1)); fi
done

# --- --copy ----------------------------------------------------------------

install_run --copy >>"$FAKE_HOME/log" 2>&1
check $? "install.sh --copy exited non-zero"

[ -f "$FAKE_HOME/.local/bin/siphond" ] && [ ! -L "$FAKE_HOME/.local/bin/siphond" ]
check $? "--copy installed a symlink; the clone would still be load-bearing"

# A copied install has to survive the clone going away, which is the only thing
# it buys over the linked one. Comparing bytes is the closest check that does
# not involve moving the tree.
cmp -s "$FAKE_HOME/.local/bin/siphond" bin/Release/siphond
check $? "--copy installed something other than the built binary"

install_run --copy --uninstall >>"$FAKE_HOME/log" 2>&1
[ ! -e "$FAKE_HOME/.local/bin/siphond" ]
check $? "uninstall did not remove a --copy install"

# --- --destdir: a staged package tree --------------------------------------

env HOME="$FAKE_HOME" ./install.sh --skip-build --skip-tests \
    --destdir "$STAGE" --prefix /usr >>"$FAKE_HOME/log" 2>&1
check $? "install.sh --destdir exited non-zero"

want "staged siphond"       "$STAGE/usr/bin/siphond"
want "staged host"          "$STAGE/usr/bin/siphon-host"
want "staged extension"     "$STAGE/usr/share/siphon/extension/manifest.json"
want "staged unit"          "$STAGE/etc/systemd/user/siphond.service"
want "staged chrome host"   "$STAGE/etc/opt/chrome/native-messaging-hosts/com.siphon.host.json"
want "staged chromium host" "$STAGE/etc/chromium/native-messaging-hosts/com.siphon.host.json"

# A package must not carry anything from the machine that built it. Both traps
# are real: a symlink into the build tree dangles on the user's machine, and a
# generated file naming $pkgdir points at a directory that will not exist.
[ ! -L "$STAGE/usr/bin/siphond" ]
check $? "--destdir staged a symlink into the build tree"

grep -q "^ExecStart=/usr/bin/siphond$" "$STAGE/etc/systemd/user/siphond.service"
check $? "the staged unit's ExecStart does not name the installed path"

if grep -rqF "$STAGE" "$STAGE/etc" "$STAGE/usr/share/applications" 2>/dev/null; then
    fail=$((fail + 1)); echo "  FAIL staged files contain the build machine's pkgdir path"
    grep -rlF "$STAGE" "$STAGE/etc" "$STAGE/usr/share/applications" 2>/dev/null | sed 's/^/       /'
else pass=$((pass + 1)); fi

# Nothing may have leaked into a home directory. This is what --destdir is for.
if [ -e "$FAKE_HOME/.local/bin/siphond" ] || \
   [ -e "$FAKE_HOME/.config/google-chrome/NativeMessagingHosts/com.siphon.host.json" ]; then
    fail=$((fail + 1)); echo "  FAIL --destdir wrote into \$HOME"
else pass=$((pass + 1)); fi

total=$((pass + fail))
if [ "$fail" -eq 0 ]; then echo "PASS: $pass/$total checks passed"
else echo "FAIL: $((total - fail))/$total checks passed"; fi
exit $((fail > 0))
