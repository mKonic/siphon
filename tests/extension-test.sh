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

# --- extension-relative URLs must go through runtime.getURL ----------------
# A bare "icons/icon128.png" in the service worker resolves against the worker's
# own location -- background/ -- so it asks for background/icons/icon128.png,
# which is not there. chrome.notifications then rejects the whole notification
# with "Unable to download all specified images": an uncaught rejection naming
# no file, no notification and no cause, while the notification simply never
# appears. Exactly the silent browser-side failure this suite exists for, and it
# shipped once.
python3 - "$EXT" <<'PYICON'
import pathlib, re, sys
worker = pathlib.Path(sys.argv[1]) / "background/service-worker.js"
problems = []
for match in re.finditer(r'iconUrl\s*:\s*(.+?)[,\n]', worker.read_text()):
    value = match.group(1).strip()
    if not value.startswith("chrome.runtime.getURL"):
        problems.append(f"iconUrl must be chrome.runtime.getURL(...), got {value}")
if problems:
    print("       " + "\n       ".join(problems))
    sys.exit(1)
PYICON
check $? "an extension-relative URL in the service worker would resolve under background/"

# --- the popup must patch its list, not rebuild it -------------------------
# It refreshes once a second while open. Clearing the <ul> and recreating every
# node made it flicker: the clear happened *before* the await for the task list,
# so the popup showed an empty list for the length of a round trip to the daemon
# and then refilled. It also threw away focus, hover and text selection on every
# tick. Neither shows up as an error anywhere -- it just looks broken.
python3 - "$EXT" <<'PYPOPUP'
import pathlib, re, sys
popup = (pathlib.Path(sys.argv[1]) / "popup/popup.js").read_text()
problems = []
if not re.search(r'\bfunction reconcile\b', popup):
    problems.append("no reconcile(): the list is expected to be patched by task id")
for m in re.finditer(r'^\s*(\w+)\.(?:textContent|innerHTML)\s*=\s*""', popup, re.M):
    # Clearing the actions span is fine -- it is rebuilt only when the verbs
    # change. Clearing the task list is the bug.
    if m.group(1) not in ("row.actions",) and "actions" not in m.group(1):
        problems.append(f"{m.group(1)} is cleared wholesale; patch the list instead")
if problems:
    print("       " + "\n       ".join(problems))
    sys.exit(1)
PYPOPUP
check $? "the popup rebuilds its task list instead of patching it, which flickers"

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

# --- reveal must be feature-gated, and must name a task and not a path ------
# The daemon opens a file manager on behalf of the browser, which is only safe
# because the path is the daemon's own record of what it wrote. A `reveal` frame
# carrying a path would move that decision into the extension, where a page can
# reach it. The gate is the other half: an older daemon would answer the verb
# with an error nobody sees, so the popup must not offer a clickable filename
# against one.
python3 - "$EXT" <<'PYREVEAL'
import pathlib, re, sys
ext = pathlib.Path(sys.argv[1])
worker = (ext / "background/service-worker.js").read_text()
problems = []

case = re.search(r'case "reveal":(.*?)\n        case ', worker, re.S)
if not case:
    problems.append("the worker has no reveal case")
else:
    # Comments first: the case says out loud that it sends a task and never a
    # path, and a check that reads the prose would fail on the explanation.
    body = re.sub(r"//.*", "", case.group(1))
    if "canReveal()" not in body:
        problems.append("reveal is not gated on canReveal()")
    if re.search(r'\bpath\b', body):
        problems.append("a reveal frame must carry a task id, never a path")
    if not re.search(r'type:\s*"reveal",\s*task:', body):
        problems.append("reveal must send {type, task}")

if problems:
    print("       " + "\n       ".join(problems))
    sys.exit(1)
PYREVEAL
check $? "the worker's reveal is ungated or sends a path"

# The popup only makes a filename clickable when the daemon said it can show it
# and the task has a file. A name that looks like a link and does nothing is
# worse than one that never looked like a link.
grep -q 'can.reveal && !!task.path' "$EXT/popup/popup.js"
check $? "the popup makes a filename clickable without checking the daemon and the path"

# --- clear all must not touch what is still downloading ---------------------
# It is the friendliest-sounding verb in the extension and it removes rows in
# bulk. The daemon decides what it clears, but the fallback for an older daemon
# is a loop here, and that loop must work from a list fetched now and must take
# only finished tasks -- a stale row saying "completed" is not a reason to
# remove a download that has since been resumed.
python3 - "$EXT" <<'PYCLEAR'
import pathlib, re, sys
ext = pathlib.Path(sys.argv[1])
worker = (ext / "background/service-worker.js").read_text()
popup = (ext / "popup/popup.js").read_text()
problems = []

fn = re.search(r"async function clearFinished\(\) \{(.*?)\n\}", worker, re.S)
if not fn:
    problems.append("the worker has no clearFinished()")
else:
    body = fn.group(1)
    if "daemonHasFeature(FEATURE.ClearFinished)" not in body:
        problems.append("clearFinished must ask the daemon for the verb first")
    if 'type: "list"' not in body:
        problems.append("the fallback must re-list rather than trust a drawn row")
    if "FINISHED_STATES.has" not in body:
        problems.append("the fallback must remove only finished tasks")

# The two halves each carry the list of finished states; they must be the same
# list, or the popup offers a Clear all that clears something else.
def states(text, name):
    m = re.search(name + r"\s*=\s*new Set\(\[(.*?)\]\)", text, re.S)
    return sorted(re.findall(r'"(\w+)"', m.group(1))) if m else None

a, b = states(worker, "FINISHED_STATES"), states(popup, "FINISHED")
if a is None or b is None:
    problems.append("one half does not name the finished states")
elif a != b:
    problems.append(f"finished states disagree: worker={a} popup={b}")

if problems:
    print("       " + "\n       ".join(problems))
    sys.exit(1)
PYCLEAR
check $? "clear all could remove a task that is not finished"

# The button has to be in the popup for any of that to be reachable.
grep -q 'id="clear-all"' "$EXT/popup/popup.html"
check $? "the popup has no Clear all button"
grep -q '\$("clear-all").addEventListener' "$EXT/popup/popup.js"
check $? "the Clear all button is not wired to anything"

# --- hiding something actually hides it -------------------------------------
# The popup shows and hides half of itself with the `hidden` property, and a CSS
# rule giving an element its own `display` beats the browser's
# `[hidden] { display: none }` without any error. That is how the Clear all
# header went on sitting there saying "0 finished" after clearing everything.
python3 - "$EXT/popup/popup.css" "$EXT/popup/popup.js" "$EXT/popup/popup.html" <<'PYHIDDEN'
import re, sys
css, js, html = (open(p).read() for p in sys.argv[1:4])
problems = []

# The blanket rule, which is what makes every other case safe.
if not re.search(r"\[hidden\]\s*{[^}]*display:\s*none\s*!important", css):
    problems.append("popup.css has no `[hidden] { display: none !important }` rule")

# The rule only earns its keep if something actually relies on it: the popup
# must still be hiding things from JavaScript for this to be the guard it is.
if not re.search(r'\$\("[\w-]+"\)\.hidden\s*=', js):
    problems.append("nothing in popup.js hides anything -- has this moved?")

if problems:
    print("       " + "\n       ".join(problems))
    sys.exit(1)
PYHIDDEN
check $? "an element the popup hides would stay on screen"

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
