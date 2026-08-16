#!/usr/bin/env bash
# Run the installer against a throwaway HOME and check where things landed.
#
# The installer is the part nobody tests and everybody runs. Its failure mode is
# a native messaging manifest pointing at a binary that is not there, which
# Chrome reports as "Specified native messaging host not found" and which looks
# exactly like an extension problem.
set -uo pipefail

HERE="$(cd "$(dirname "$0")/.." && pwd)"
cd "$HERE"

FAKE_HOME="$(mktemp -d)"
trap 'rm -rf "$FAKE_HOME"' EXIT

pass=0 fail=0
want() {  # want <description> <path>
    if [ -e "$2" ]; then pass=$((pass + 1)); else
        fail=$((fail + 1)); echo "  FAIL $1 ($2)"
    fi
}
check() { if [ "$1" = "0" ]; then pass=$((pass + 1)); else fail=$((fail + 1)); echo "  FAIL $2"; fi; }

# Pretend Chrome is installed so the host manifest has somewhere to go.
mkdir -p "$FAKE_HOME/.config/google-chrome"

env HOME="$FAKE_HOME" SIPHON_INSTALL_NO_SYSTEMD=1 ./scripts/install.sh >"$FAKE_HOME/log" 2>&1
check $? "install.sh exited non-zero -- see below"
[ "$fail" = 0 ] || sed 's/^/       /' "$FAKE_HOME/log"

want "siphond installed"     "$FAKE_HOME/.local/bin/siphond"
want "siphon installed"      "$FAKE_HOME/.local/bin/siphon"
want "siphon-host installed" "$FAKE_HOME/.local/bin/siphon-host"
want "socket unit"           "$FAKE_HOME/.config/systemd/user/siphond.socket"
want "service unit"          "$FAKE_HOME/.config/systemd/user/siphond.service"
want "extension copied"      "$FAKE_HOME/.local/share/siphon/extension/manifest.json"
want "host manifest"         "$FAKE_HOME/.config/google-chrome/NativeMessagingHosts/com.siphon.host.json"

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

# And the uninstall must take it back out.
env HOME="$FAKE_HOME" SIPHON_INSTALL_NO_SYSTEMD=1 ./scripts/install.sh --uninstall >>"$FAKE_HOME/log" 2>&1
for path in "$FAKE_HOME/.local/bin/siphond" "$FAKE_HOME/.config/systemd/user/siphond.socket" \
            "$HOST_JSON" "$FAKE_HOME/.local/bin/siphon-gui" "$DESKTOP" "$ICON"; do
    if [ -e "$path" ]; then
        fail=$((fail + 1)); echo "  FAIL uninstall left $path behind"
    else pass=$((pass + 1)); fi
done

total=$((pass + fail))
if [ "$fail" -eq 0 ]; then echo "PASS: $pass/$total checks passed"
else echo "FAIL: $((total - fail))/$total checks passed"; fi
exit $((fail > 0))
