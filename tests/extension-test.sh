#!/usr/bin/env bash
# Structural checks on the extension.
#
# The browser half fails silently in ways the C++ half does not. A missing
# `extraHeaders` still runs -- it just quietly never sees a Cookie, and every
# authenticated download 403s with no clue why. A manifest that names an icon
# that is not there loads fine until Chrome shows a blank square. None of that
# throws, so none of it turns up without a check like this.
#
# What is genuinely browser-only -- that interception fires, that a cancelled
# download can be handed back -- is not here. That needs a real Chrome, and it
# is the short list at the bottom of tests/README-e2e.md.
set -uo pipefail

HERE="$(cd "$(dirname "$0")/.." && pwd)"
cd "$HERE"
EXT="extension"

pass=0 fail=0
ok()   { pass=$((pass + 1)); }
bad()  { fail=$((fail + 1)); echo "  FAIL $1"; }
check(){ if [ "$1" = "0" ]; then ok; else bad "$2"; fi; }

# --- every referenced file exists ------------------------------------------
python3 - "$EXT" <<'PY'
import json, pathlib, sys
ext = pathlib.Path(sys.argv[1])
m = json.loads((ext / "manifest.json").read_text())
missing = []

def want(rel):
    if rel and not (ext / rel).exists():
        missing.append(rel)

want(m.get("background", {}).get("service_worker"))
want(m.get("action", {}).get("default_popup"))
for group in ("icons", m.get("action", {}).get("default_icon", {})):
    icons = m.get("icons", {}) if group == "icons" else group
    for rel in icons.values():
        want(rel)

# The popup's own references, which the manifest knows nothing about.
popup = m.get("action", {}).get("default_popup")
if popup:
    html = (ext / popup).read_text()
    import re
    for rel in re.findall(r'(?:src|href)="([^"]+)"', html):
        if not rel.startswith(("http:", "https:", "data:")):
            want(str(pathlib.PurePath(popup).parent / rel))

if missing:
    print("MISSING " + " ".join(sorted(set(missing))))
    sys.exit(1)
sys.exit(0)
PY
check $? "the manifest or popup references files that are not there"

# --- manifest shape ---------------------------------------------------------
python3 - "$EXT" <<'PY'
import json, pathlib, sys
m = json.loads((pathlib.Path(sys.argv[1]) / "manifest.json").read_text())
problems = []

if m.get("manifest_version") != 3:
    problems.append("not manifest v3")

# Each of these is load-bearing, and losing one degrades silently rather than
# erroring:
#   webRequest + host_permissions -> the captured request context
#   cookies                       -> the jar for the fallback path
#   nativeMessaging               -> any contact with siphond at all
#   downloads                     -> interception
for perm in ("downloads", "nativeMessaging", "webRequest", "cookies", "storage"):
    if perm not in m.get("permissions", []):
        problems.append(f"missing permission: {perm}")
if "<all_urls>" not in m.get("host_permissions", []):
    problems.append("webRequest cannot see a request without host permission for it")

# connectNative keeps the service worker alive from Chrome 105. On anything
# older the port dies after 30 idle seconds and progress stops arriving.
if int(str(m.get("minimum_chrome_version", "0")).split(".")[0]) < 105:
    problems.append("minimum_chrome_version must be >= 105 for a native port to hold the worker open")

# Pinning the key is what pins the extension id, which is what lets the native
# messaging manifest name it. Without it the id follows the directory path.
if not m.get("key"):
    problems.append("no pinned key: the extension id would change when the folder moves")

# Chrome's rules for the version field, which pack-extension.sh has to respect.
parts = str(m.get("version", "")).split(".")
if not (1 <= len(parts) <= 4) or not all(p.isdigit() and int(p) <= 65535 for p in parts):
    problems.append(f"version {m.get('version')!r} is not 1-4 integers each <= 65535")
if all(p == "0" for p in parts):
    problems.append("an all-zero version is rejected by Chrome")

if problems:
    print("\n       ".join(problems))
    sys.exit(1)
sys.exit(0)
PY
check $? "manifest.json"

# --- the id in the manifest is the id the host manifest names ---------------
python3 - "$EXT" packaging/extension-id.txt <<'PY'
import base64, hashlib, json, pathlib, sys
m = json.loads((pathlib.Path(sys.argv[1]) / "manifest.json").read_text())
der = base64.b64decode(m["key"])
digest = hashlib.sha256(der).hexdigest()[:32]
computed = "".join(chr(ord('a') + int(c, 16)) for c in digest)
declared = pathlib.Path(sys.argv[2]).read_text().strip()
if computed != declared:
    print(f"key gives {computed}, packaging/extension-id.txt says {declared}")
    sys.exit(1)
sys.exit(0)
PY
check $? "the pinned key and packaging/extension-id.txt disagree -- the native host would refuse the extension"

WORKER="$EXT/background/service-worker.js"

# --- the silent-failure traps ----------------------------------------------
# Without extraHeaders Chrome withholds Cookie and Authorization (since Chrome
# 72). The listener still fires, the capture still looks populated, and every
# authenticated download 403s for no visible reason. This is the single most
# important line in the extension.
grep -q '"extraHeaders"' "$WORKER"
check $? "onSendHeaders without extraHeaders: Cookie and Authorization would be withheld"
grep -q 'onSendHeaders' "$WORKER"
check $? "no onSendHeaders listener: nothing would capture the request context"

# Replaying the browser's Accept-Encoding would undo the engine's insistence on
# identity, and a compressed range response makes byte offsets meaningless.
grep -q '"accept-encoding"' "$WORKER"
check $? "accept-encoding must be stripped from replayed headers"

# connectNative, not sendNativeMessage: the one-shot form spawns a process per
# message and cannot receive a push, which is what the polling badge in the
# predecessor was working around.
# Comment lines are stripped first -- the worker *explains* why it does not use
# sendNativeMessage, and a grep that cannot tell prose from code fails on the
# explanation. (It did, the first time this ran.)
CODE="$(grep -vE '^[[:space:]]*(//|\*|/\*)' "$WORKER")"

grep -q 'connectNative' <<<"$CODE"
check $? "the worker must use connectNative"
if grep -q 'sendNativeMessage' <<<"$CODE"; then
    bad "sendNativeMessage is the one-shot form and cannot receive pushed progress"
else ok; fi

# The capture holds session cookies and bearer tokens. It must never be
# persisted, and chrome.storage is the only way it could be.
if grep -E 'storage\.(local|sync)\.set' <<<"$CODE" | grep -qi 'captur'; then
    bad "the captured request context must never be written to storage"
else ok; fi

# pack-extension.sh rewrites this exact line; if it is reformatted the stamp
# silently stops happening and every build reports build 0.
grep -qE '^const BUILD = [0-9]+;$' "$WORKER"
check $? "the service worker needs a literal 'const BUILD = <n>;' line for pack-extension.sh to stamp"

# The protocol constant is compared for exact equality by the daemon, so the two
# must be edited together.
PROTO_H="$(sed -n 's/.*kVersionMajor = \([0-9]*\).*/\1/p' proto/siphon_proto.h)"
PROTO_MIN="$(sed -n 's/.*kVersionMinor = \([0-9]*\).*/\1/p' proto/siphon_proto.h)"
PROTO_PATCH="$(sed -n 's/.*kVersionPatch = \([0-9]*\).*/\1/p' proto/siphon_proto.h)"
EXPECTED=$((PROTO_H * 100 + PROTO_MIN * 10 + PROTO_PATCH))
ACTUAL="$(sed -n 's/^const PROTOCOL = \([0-9]*\);.*/\1/p' "$WORKER")"
if [ "$EXPECTED" = "$ACTUAL" ]; then ok; else
    bad "the worker says protocol $ACTUAL, proto/siphon_proto.h says $EXPECTED"
fi

# The feature enum is append-only and a client asks "is feature N supported"
# against a reported count, so the JS copy must agree with the header on both
# the names and their order. Getting one wrong does not fail: it asks about a
# different capability and believes the answer.
python3 - "$WORKER" proto/siphon_proto.h <<'PY'
import re, sys
worker, header = (open(p).read() for p in sys.argv[1:3])

block = re.search(r"enum class Feature\s*:\s*uint32_t\s*\{(.*?)\}", header, re.S).group(1)
cpp = []
for line in block.splitlines():
    line = re.sub(r"//.*", "", line).strip().rstrip(",")
    if not line:
        continue
    name = line.split("=")[0].strip()
    if name == "Count":
        break
    cpp.append(name)

js_block = re.search(r"const FEATURE = \{(.*?)\};", worker, re.S).group(1)
js = dict(re.findall(r"(\w+)\s*:\s*(\d+)", js_block))

expected = {name: i for i, name in enumerate(cpp)}
if js != {k: str(v) for k, v in expected.items()}:
    print(f"MISMATCH header={expected} worker={js}")
    sys.exit(1)
sys.exit(0)
PY
check $? "the worker's FEATURE map disagrees with enum class Feature in proto/siphon_proto.h"

# The restored-credentials path must be gated on the feature, not on the
# protocol version -- an older daemon that speaks 1.2.0 without the verb would
# otherwise get a frame it answers with an error the user never sees.
if grep -q "refreshRestoredCredentials" "$WORKER"; then
    grep -A6 "^async function refreshRestoredCredentials" "$WORKER" \
        | grep -q "daemonHasFeature(FEATURE.CredentialRefresh)"
    check $? "refreshRestoredCredentials must return early unless the daemon reports CredentialRefresh"
else
    bad "the worker never re-supplies credentials to restored tasks"
fi

# Those credentials must come from the live cookie jar, not from the capture
# store. A capture is at most five minutes old and the daemon may have been down
# for a week, so replaying one would hand back a session that has since expired.
grep -A20 "^async function refreshRestoredCredentials" "$WORKER" | grep -q "cookiesFor("
check $? "refreshRestoredCredentials must read live cookies, not the capture store"

# --- javascript actually parses --------------------------------------------
if command -v node >/dev/null 2>&1; then
    for f in "$WORKER" "$EXT/popup/popup.js"; do
        node --check "$f" >/dev/null 2>&1
        check $? "$f does not parse"
    done
else
    echo "  SKIP node not installed, cannot syntax-check the JavaScript"
fi

total=$((pass + fail))
if [ "$fail" -eq 0 ]; then
    echo "PASS: $pass/$total checks passed"
else
    echo "FAIL: $((total - fail))/$total checks passed"
fi
exit $((fail > 0))
