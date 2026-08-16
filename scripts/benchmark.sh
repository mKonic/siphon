#!/usr/bin/env bash
# Measure siphon against curl, honestly.
#
# The claim this project rests on is that several ranged connections beat one,
# and the reason is mechanical: per-connection rate limits are near-universal on
# CDNs and file hosts, so N connections get roughly N times the throughput.
#
# That claim is only true where the limit exists. So this runs both cases:
#
#   throttled    a server that rate-limits each connection, like a real CDN
#   unthrottled  a server that does not, like a machine on your own LAN
#
# On the second one siphon should be *at most even* with curl. That is the
# honest result and it is printed rather than hidden, because a benchmark that
# only shows the flattering case is not a measurement.
set -uo pipefail

HERE="$(cd "$(dirname "$0")/.." && pwd)"
cd "$HERE"

BIN="bin/Release"
SIZE_MB="${SIZE_MB:-64}"
RATE_KB="${RATE_KB:-2048}"     # per connection, when throttling
CONNECTIONS="${CONNECTIONS:-8}"

[ -x "$BIN/siphond" ] || { echo "build first"; exit 2; }
command -v curl >/dev/null || { echo "curl is not installed"; exit 2; }

WORK="$(mktemp -d)"
export XDG_RUNTIME_DIR="$WORK/run"
export XDG_STATE_HOME="$WORK/state"
mkdir -p "$WORK/run" "$WORK/state" "$WORK/out"
trap 'kill ${SERVER_PID:-} ${DAEMON_PID:-} 2>/dev/null; rm -rf "$WORK"' EXIT

head -c "$((SIZE_MB * 1024 * 1024))" /dev/urandom > "$WORK/payload.bin"

# A range-aware HTTP server with an optional per-connection rate limit. Written
# out here rather than reusing the test server because a benchmark should be
# readable on its own -- the thing being measured must not be in doubt.
cat > "$WORK/server.py" <<'PY'
import http.server, os, re, socketserver, sys, threading, time

PATH, RATE = sys.argv[1], int(sys.argv[2])   # RATE in bytes/sec, 0 = unlimited
SIZE = os.path.getsize(PATH)
CHUNK = 64 * 1024

class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass

    def _range(self):
        header = self.headers.get("Range", "")
        m = re.match(r"bytes=(\d*)-(\d*)$", header)
        if not m: return None
        first = int(m.group(1)) if m.group(1) else 0
        last = int(m.group(2)) if m.group(2) else SIZE - 1
        return (first, min(last, SIZE - 1)) if first <= last < SIZE else None

    def do_HEAD(self): self._serve(body=False)
    def do_GET(self):  self._serve(body=True)

    def _serve(self, body):
        rng = self._range()
        first, last = rng if rng else (0, SIZE - 1)
        length = last - first + 1
        self.send_response(206 if rng else 200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(length))
        self.send_header("ETag", '"bench"')
        if rng:
            self.send_header("Content-Range", f"bytes {first}-{last}/{SIZE}")
        self.end_headers()
        if not body: return

        # The rate limit is applied per connection, which is the whole point --
        # it is what a CDN does and what makes parallel connections pay.
        started, sent = time.monotonic(), 0
        with open(PATH, "rb") as f:
            f.seek(first)
            while sent < length:
                data = f.read(min(CHUNK, length - sent))
                if not data: break
                try: self.wfile.write(data)
                except (BrokenPipeError, ConnectionResetError): return
                sent += len(data)
                if RATE:
                    due = started + sent / RATE
                    now = time.monotonic()
                    if due > now: time.sleep(due - now)

class Server(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True

with Server(("127.0.0.1", 0), Handler) as httpd:
    print(httpd.server_address[1], flush=True)
    httpd.serve_forever()
PY

secs() { printf '%.1f' "$1"; }
mbps() { python3 -c "print(f'{$1 / 1024 / 1024 / $2:.1f}')"; }

run_case() {  # run_case <label> <rate-bytes-per-sec>
    local label="$1" rate="$2"

    python3 -u "$WORK/server.py" "$WORK/payload.bin" "$rate" > "$WORK/port" 2>/dev/null &
    SERVER_PID=$!
    local port=""
    for _ in $(seq 1 100); do
        port="$(head -1 "$WORK/port" 2>/dev/null)"
        [ -n "$port" ] && break
        sleep 0.1
    done
    [ -n "$port" ] || { echo "  server did not start"; return 1; }
    local url="http://127.0.0.1:$port/payload.bin"

    # curl, one connection -- the browser's situation.
    local t0 t1 curl_secs
    t0=$(date +%s.%N)
    curl -s -o "$WORK/out/curl.bin" "$url"
    t1=$(date +%s.%N)
    curl_secs=$(python3 -c "print($t1 - $t0)")

    # siphon, several.
    #
    # A fresh state directory per case. Sharing one means the second run's
    # daemon restores the first run's *completed* task, and the wait loop below
    # matches it and stops before this download has started -- which showed up
    # here as "siphon produced the wrong bytes" and was nothing of the sort.
    rm -rf "$WORK/out/siphon" "$WORK/state"
    mkdir -p "$WORK/out/siphon" "$WORK/state"
    "$BIN/siphond" >"$WORK/daemon.log" 2>&1 &
    DAEMON_PID=$!
    for _ in $(seq 1 50); do [ -S "$XDG_RUNTIME_DIR/siphon/sock" ] && break; sleep 0.1; done

    t0=$(date +%s.%N)
    local added task
    added="$("$BIN/siphon" add "$url" --dir "$WORK/out/siphon" --connections "$CONNECTIONS")"
    task="$(sed -n 's/queued as task \([0-9]*\)/\1/p' <<<"$added")"
    [ -n "$task" ] || { echo "  could not read a task id from: $added"; return 1; }

    # Wait on *this* task rather than on the word "completed" appearing
    # anywhere, for the same reason.
    for _ in $(seq 1 6000); do
        local line; line="$("$BIN/siphon" list 2>/dev/null | awk -v id="$task" '$1 == id')"
        [[ "$line" == *completed* ]] && break
        [[ "$line" == *failed* ]] && { echo "  siphon failed: $line"; break; }
        sleep 0.02
    done
    t1=$(date +%s.%N)
    local siphon_secs; siphon_secs=$(python3 -c "print($t1 - $t0)")

    kill "$DAEMON_PID" 2>/dev/null; wait "$DAEMON_PID" 2>/dev/null; DAEMON_PID=""
    kill "$SERVER_PID" 2>/dev/null; wait "$SERVER_PID" 2>/dev/null; SERVER_PID=""

    # Correctness first: a fast wrong answer is not a result.
    if ! cmp -s "$WORK/payload.bin" "$WORK/out/siphon/payload.bin"; then
        echo "  $label: SIPHON PRODUCED THE WRONG BYTES -- ignore the timings"
        return 1
    fi

    local bytes=$((SIZE_MB * 1024 * 1024))
    printf '  %-12s curl %6ss (%7s MiB/s)   siphon %6ss (%7s MiB/s)   %sx\n' \
        "$label" \
        "$(secs "$curl_secs")" "$(mbps "$bytes" "$curl_secs")" \
        "$(secs "$siphon_secs")" "$(mbps "$bytes" "$siphon_secs")" \
        "$(python3 -c "print(f'{$curl_secs / max($siphon_secs, 0.001):.1f}')")"

    # siphon pays a fixed cost curl does not: a socket round trip to queue the
    # task, a probe request to find out whether ranges work, and the poll
    # interval this script watches with. That cost is roughly constant, so on a
    # transfer that curl finishes in well under a second it *is* the whole
    # measurement -- and reporting a ratio without saying so would be a way of
    # lying with a true number.
    if python3 -c "import sys; sys.exit(0 if $curl_secs < 1.0 else 1)"; then
        printf '  %-12s (curl finished in under a second: the siphon figure here is\n' ""
        printf '  %-12s  mostly its fixed startup cost, not its throughput)\n' ""
    fi
}

echo "siphon benchmark -- ${SIZE_MB} MiB, ${CONNECTIONS} connections"
echo
run_case "throttled"   $((RATE_KB * 1024))
run_case "unthrottled" 0
echo
echo "throttled is the case that matters: nearly every CDN and file host limits"
echo "per connection, which is why the browser's single stream is slow. On an"
echo "unthrottled local server there is nothing to win and siphon should merely"
echo "keep up -- if it does, the parallelism is costing nothing when it cannot help."
