#!/usr/bin/env bash
# Stamp the extension's version from git and, optionally, zip it up.
#
#   scripts/pack-extension.sh                 stamp a copy and zip it
#   scripts/pack-extension.sh --stamp-only D  stamp the copy already at D
#
# The version is never hand-edited. It comes from scripts/version.sh like every
# other artifact, because the daemon and the extension ship separately and the
# whole point of the build number is to say which of the two is stale.
#
# Chrome's "version" field takes one to four integers, each at most 65535 -- it
# cannot hold `git describe`. So it gets the numeric form and "version_name"
# gets the describe string, exactly the way Android splits versionCode from
# versionName.
set -euo pipefail

HERE="$(cd "$(dirname "$0")/.." && pwd)"
cd "$HERE"

BUILD="$(./scripts/version.sh code)"
NAME="$(./scripts/version.sh name)"
MANIFEST_VERSION="$(./scripts/version.sh manifest)"

stamp() {
    local dir="$1"
    python3 - "$dir" "$MANIFEST_VERSION" "$NAME" "$BUILD" <<'PY'
import json, pathlib, re, sys
directory, version, version_name, build = sys.argv[1:5]

manifest = pathlib.Path(directory) / "manifest.json"
data = json.loads(manifest.read_text())
data["version"] = version
data["version_name"] = version_name
manifest.write_text(json.dumps(data, indent=2) + "\n")

# The service worker reports the same build number to the daemon, so a mismatch
# message can name which half to update. Rewriting the constant keeps a single
# source without a build step for the JavaScript.
worker = pathlib.Path(directory) / "background/service-worker.js"
text = worker.read_text()
patched, n = re.subn(r"^const BUILD = \d+;$", f"const BUILD = {build};",
                     text, count=1, flags=re.MULTILINE)
if n != 1:
    sys.exit("pack-extension: could not find `const BUILD = ...` in the service worker")
worker.write_text(patched)
print(f"{directory}: version {version}, version_name {version_name}, build {build}")
PY
}

if [ "${1:-}" = "--stamp-only" ]; then
    [ -n "${2:-}" ] || { echo "usage: $0 --stamp-only <dir>" >&2; exit 2; }
    stamp "$2"
    exit 0
fi

OUT="build/extension"
rm -rf "$OUT"
mkdir -p "$(dirname "$OUT")"
cp -r extension "$OUT"
stamp "$OUT"

ZIP="build/siphon-extension-$NAME.zip"
rm -f "$ZIP"
( cd "$OUT" && zip -qr "../$(basename "$ZIP")" . )
echo "packed $ZIP"
