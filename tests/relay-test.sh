#!/usr/bin/env bash
# Integration test for the three processes talking to each other.
#
# The unit suite covers dispatch and framing without a socket. This covers what
# it structurally cannot: siphond actually listening, siphon-host actually
# relaying Chrome's wire format, and the CLI actually connecting -- with a
# private XDG_RUNTIME_DIR so it never touches a daemon the user is running.
#
#   tests/relay-test.sh [path-to-bin-dir]
set -uo pipefail

BIN="${1:-bin/Release}"
HERE="$(cd "$(dirname "$0")/.." && pwd)"
cd "$HERE"

for b in siphond siphon-host siphon; do
    [ -x "$BIN/$b" ] || { echo "missing $BIN/$b -- build first"; exit 2; }
done

RUNTIME="$(mktemp -d)"
export XDG_RUNTIME_DIR="$RUNTIME"
# The daemon restores its task list from $XDG_STATE_HOME. Without a private one
# it comes up holding the developer's real downloads -- and the "wait until the
# list says completed" loop below then matches one of *those* and declares
# victory before this test's download has started. (It did exactly that.)
export XDG_STATE_HOME="$RUNTIME/state"
SOCK="$RUNTIME/siphon/sock"

pass=0 fail=0
check() {  # check <description> <actual> <expected-substring>
    if [[ "$2" == *"$3"* ]]; then
        pass=$((pass + 1))
    else
        fail=$((fail + 1))
        echo "  FAIL $1"
        echo "       expected to contain: $3"
        echo "       got: $2"
    fi
}

cleanup() {
    [ -n "${DAEMON_PID:-}" ] && kill "$DAEMON_PID" 2>/dev/null
    wait "${DAEMON_PID:-}" 2>/dev/null
    rm -rf "$RUNTIME"
}
trap cleanup EXIT

# Frame one JSON message the way Chrome does -- native-endian u32 length, then
# the body -- feed it to siphon-host, and print the JSON that comes back.
relay() {
    python3 - "$BIN" "$@" <<'PY'
import json, struct, subprocess, sys
binpath, *msgs = sys.argv[1:]
payload = b"".join(
    struct.pack("=I", len(m.encode())) + m.encode() for m in msgs
)
p = subprocess.run([binpath + "/siphon-host", "chrome-extension://test/"],
                   input=payload, capture_output=True, timeout=15)
out, off = p.stdout, 0
if not out:
    print("NO_REPLY " + p.stderr.decode(errors="replace"))
    sys.exit(0)
while off + 4 <= len(out):
    n = struct.unpack("=I", out[off:off+4])[0]
    off += 4
    print(json.dumps(json.loads(out[off:off+n]), sort_keys=True))
    off += n
PY
}

echo "relay-test: XDG_RUNTIME_DIR=$RUNTIME"

# --- 1. the daemon must not be required to already be running for the relay to
# say something useful. The predecessor's answer to this was a notification
# reading "Please launch CheckDown first", which is the failure this whole
# architecture exists to remove -- but the relay still has to behave when the
# daemon genuinely cannot start.
out="$(relay '{"type":"ping","id":1}' 2>/dev/null)"
check "no daemon -> a parseable error, not silence" "$out" '"connected": false'
check "no daemon -> names the socket"               "$out" "$SOCK"

# --- 2. start the daemon
"$BIN/siphond" >"$RUNTIME/daemon.log" 2>&1 &
DAEMON_PID=$!
for _ in $(seq 1 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
[ -S "$SOCK" ] || { echo "  FAIL daemon never created $SOCK"; cat "$RUNTIME/daemon.log"; exit 1; }

# --- 3. the CLI
out="$("$BIN/siphon" ping 2>&1)"
check "cli ping reaches the daemon" "$out" "siphond"
check "cli ping reports the socket" "$out" "$SOCK"

# --- 4. one-shot relay: chrome.runtime.sendNativeMessage writes one message and
# closes the pipe immediately, so the entire reply is in flight when stdin hits
# EOF. A relay that exits on EOF loses it every single time. This is a
# regression test for exactly that -- it failed before the drain was added.
# Derived from the header, not written out here: both of these are meant to
# move, and a test that pins their literal values is a test that fails on every
# protocol change for no reason.
# Asked of the binary rather than scraped out of the header. Parsing C++ to
# find out what the C++ thinks is how a test ends up asserting against its own
# bad regex -- which is what happened here first: the feature count came back 0
# because the enum's lines end in comments, not commas.
VERSION_LINE="$("$BIN/siphond" --version)"   # "siphond X (build N, protocol 1.1.0, 6 features)"
PROTO_STR="$(sed -n 's/.*protocol \([0-9.]*\).*/\1/p' <<<"$VERSION_LINE")"
PROTO=$(( ${PROTO_STR%%.*} * 100
        + $(cut -d. -f2 <<<"$PROTO_STR") * 10
        + $(cut -d. -f3 <<<"$PROTO_STR") ))
FEATURES="$(sed -n 's/.*, \([0-9]*\) features.*/\1/p' <<<"$VERSION_LINE")"
[ -n "$FEATURES" ] && [ "$FEATURES" -gt 0 ] || {
    echo "  FAIL could not read the protocol/feature count from: $VERSION_LINE"
    fail=$((fail + 1))
}

out="$(relay "{\"type\":\"ping\",\"id\":42,\"client\":\"extension\",\"build\":10005,\"protocol\":$PROTO}")"
check "one-shot relay gets a reply at all" "$out" '"app": "siphond"'
check "one-shot relay echoes the id"       "$out" '"id": 42'
check "one-shot relay reports features"    "$out" "\"features\": $FEATURES"
# A client speaking the current protocol must not be told it is out of date.
if [[ "$out" == *mismatch* ]]; then
    fail=$((fail + 1)); echo "  FAIL a matching protocol still produced a mismatch"
    echo "       $out"
else pass=$((pass + 1)); fi

# ...and one speaking an older protocol must be told, by name.
out="$(relay '{"type":"ping","id":43,"client":"extension","build":10005,"protocol":100}')"
check "an old client is told which artifact to update" "$out" "Chrome extension"

# --- 5. persistent port: connectNative keeps stdin open and may pipeline. Every
# request must get its own reply frame, in order.
out="$(relay '{"type":"ping","id":1}' '{"type":"ping","id":2}' '{"type":"list","id":3}')"
check "pipelined reply 1" "$out" '"id": 1'
check "pipelined reply 2" "$out" '"id": 2'
check "list is answered over the relay" "$out" '"tasks"'
[ "$(printf '%s\n' "$out" | grep -c '^{')" -eq 3 ] \
    && pass=$((pass + 1)) \
    || { fail=$((fail + 1)); echo "  FAIL expected exactly 3 reply frames"; echo "$out"; }

# --- 6. junk must not take the daemon down. The peer may be a browser extension
# whose only view of the problem is the error string.
out="$(relay 'not json at all' '{"type":"ping","id":9}')"
check "malformed frame answers with a reason" "$out" 'invalid JSON'
check "daemon survives it and answers the next message" "$out" '"id": 9'

kill -0 "$DAEMON_PID" 2>/dev/null \
    && pass=$((pass + 1)) \
    || { fail=$((fail + 1)); echo "  FAIL daemon died during the run"; cat "$RUNTIME/daemon.log"; }

# --- 6b. the CLI drives a real download through the daemon.
# A python one-liner serves a file so the whole path -- CLI -> socket -> daemon
# -> engine -> disk -> CLI again -- is exercised with no mocking anywhere.
SERVE_DIR="$RUNTIME/serve"
mkdir -p "$SERVE_DIR" "$RUNTIME/out"
head -c 3000000 /dev/urandom > "$SERVE_DIR/payload.bin"
python3 -u -m http.server --directory "$SERVE_DIR" --bind 127.0.0.1 0 >"$RUNTIME/http.log" 2>&1 &
HTTP_PID=$!
for _ in $(seq 1 50); do
    PORT="$(sed -n 's/.*port \([0-9]*\).*/\1/p' "$RUNTIME/http.log" | head -1)"
    [ -n "$PORT" ] && break
    sleep 0.1
done

if [ -n "${PORT:-}" ]; then
    out="$("$BIN/siphon" add "http://127.0.0.1:$PORT/payload.bin" --dir "$RUNTIME/out" 2>&1)"
    check "cli add queues a task" "$out" "queued as task"

    # Poll `list` rather than sleeping: the download is real and its duration is
    # not something a test should be guessing at.
    for _ in $(seq 1 200); do
        listing="$("$BIN/siphon" list 2>&1)"
        [[ "$listing" == *completed* ]] && break
        [[ "$listing" == *failed* ]] && break
        sleep 0.1
    done
    check "the download completes" "$listing" "completed"
    check "list names the file" "$listing" "payload.bin"

    if cmp -s "$SERVE_DIR/payload.bin" "$RUNTIME/out/payload.bin"; then
        pass=$((pass + 1))
    else
        fail=$((fail + 1)); echo "  FAIL downloaded file differs from the served one"
    fi
    # The control file is the "incomplete" flag; a finished download has none.
    [ -e "$RUNTIME/out/payload.bin.siphon" ] \
        && { fail=$((fail + 1)); echo "  FAIL control file left behind after completion"; } \
        || pass=$((pass + 1))

    # And the same task is reachable over the browser's transport, which is the
    # thing the extension will actually use.
    out="$(relay '{"type":"list","id":77}')"
    check "list over the native-messaging relay" "$out" '"filename": "payload.bin"'
    check "relay list echoes the id" "$out" '"id": 77'

    # `credentials` is the one verb only the extension has a real reason to
    # send, so it is the one most likely to be wired up on the daemon side and
    # never actually cross the relay. Refusing a finished task is a fine way to
    # prove the frame arrives and the answer comes back.
    out="$(relay '{"type":"credentials","id":78,"task":999999,"headers":["Authorization: Bearer x"]}')"
    check "credentials crosses the relay"  "$out" '"id": 78'
    check "credentials refuses an unknown task" "$out" 'no task 999999'
else
    echo "  SKIP no local http server (python3 -m http.server unavailable)"
fi
[ -n "${HTTP_PID:-}" ] && kill "$HTTP_PID" 2>/dev/null

# --- 7. SIGTERM is a clean stop, and it removes the socket it created.
kill -TERM "$DAEMON_PID" 2>/dev/null
for _ in $(seq 1 50); do kill -0 "$DAEMON_PID" 2>/dev/null || break; sleep 0.1; done
kill -0 "$DAEMON_PID" 2>/dev/null \
    && { fail=$((fail + 1)); echo "  FAIL daemon ignored SIGTERM"; } \
    || pass=$((pass + 1))
[ -S "$SOCK" ] \
    && { fail=$((fail + 1)); echo "  FAIL socket left behind after a clean stop"; } \
    || pass=$((pass + 1))
DAEMON_PID=""

total=$((pass + fail))
if [ "$fail" -eq 0 ]; then
    echo "PASS: $pass/$total checks passed"
else
    echo "FAIL: $((total - fail))/$total checks passed"
fi
exit $((fail > 0))
