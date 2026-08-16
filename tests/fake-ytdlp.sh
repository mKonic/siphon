#!/bin/sh
# A stand-in for yt-dlp, so the media engine can be tested without a network,
# without a media site, and without yt-dlp installed.
#
# The engine drives yt-dlp through a machine-readable contract -- three marker
# lines, a --paths/--output convention, SIGTERM leaving a .part behind -- and
# that contract is the thing worth testing. Testing it against the real yt-dlp
# would mean a test that fails when a video is taken down, which is a test of
# YouTube rather than of siphon.
#
# Behaviour comes from the query string of the URL, because Child::spawn hands
# the child the daemon's environment and nothing else: a test picks what this
# does by choosing what to ask for.
#
#   size=N     bytes to produce               (default 65536)
#   chunks=N   progress lines to emit          (default 4)
#   delay=S    seconds between chunks          (default 0.05)
#   name=S     base filename, no extension     (default video)
#   ext=S      extension it "ended up" in      (default mp4)
#   fail=MSG   print "ERROR: MSG" and exit 1 instead of downloading
#   nofile=1   exit 0 having never named a file
#   hang=1     ignore the work and sleep, for pause and cancel tests
set -u

dir="."
outtpl=""
url=""

# Only the options this stand-in actually honours are matched; the rest are
# skipped by arity, so an option added to media_command() shows up here as an
# argument-parsing failure rather than being silently ignored.
while [ $# -gt 0 ]; do
  case "$1" in
    --paths)   dir="${2#home:}"; shift 2 ;;
    --output)  outtpl="$2";      shift 2 ;;
    --format|--limit-rate|--add-header|--cookies|--progress-template|--print)
               shift 2 ;;
    --newline|--no-colors|--no-playlist|--continue|--no-simulate|--progress)
               shift ;;
    --)        shift; url="${1:-}"; break ;;
    *)         printf 'ERROR: fake-ytdlp got an option it does not know: %s\n' "$1" >&2
               exit 2 ;;
  esac
done

query=""
case "$url" in *\?*) query="${url#*\?}" ;; esac

get() {
  value=$(printf '%s' "$query" | tr '&' '\n' | sed -n "s/^$1=//p" | head -n 1)
  if [ -n "$value" ]; then printf '%s' "$value"; else printf '%s' "$2"; fi
}

size=$(get size 65536)
chunks=$(get chunks 4)
delay=$(get delay 0.05)
name=$(get name video)
ext=$(get ext mp4)
fail=$(get fail "")
nofile=$(get nofile "")
hang=$(get hang "")

# An explicit --output arrives as "NAME.%(ext)s"; the extension is still this
# program's to choose, exactly as it is yt-dlp's.
case "$outtpl" in
  "") ;;
  *".%(ext)s") name="${outtpl%.%\(ext\)s}" ;;
  *) name="$outtpl" ;;
esac

if [ -n "$fail" ]; then
  # Two lines, the useful one last: failure_reason() is supposed to pick the
  # last ERROR: rather than the first line it sees.
  printf 'WARNING: some format was unavailable\n' >&2
  printf 'ERROR: %s\n' "$fail" >&2
  exit 1
fi

mkdir -p "$dir" 2>/dev/null || true
file="$dir/$name.$ext"
part="$file.part"

# yt-dlp's %(filename)s carries the --paths directory, so this does too.
printf 'siphon-name\t%s\n' "$file"

if [ -n "$nofile" ]; then
  exit 0
fi

if [ -n "$hang" ]; then
  # Long enough that only a signal ends it. The .part is created first so a
  # pause test can see that stopping left something to resume from.
  : > "$part"
  while : ; do sleep 0.2; done
fi

# --continue is always passed, so an interrupted run has to pick up where it
# stopped rather than start the file again.
have=0
if [ -f "$part" ]; then
  have=$(wc -c < "$part" | tr -d ' ')
fi

step=$((size / chunks))
[ "$step" -lt 1 ] && step=1

while [ "$have" -lt "$size" ]; do
  take=$step
  if [ $((have + take)) -gt "$size" ]; then take=$((size - have)); fi
  head -c "$take" /dev/zero >> "$part"
  have=$((have + take))
  # total_bytes known, total_bytes_estimate NA -- the shape yt-dlp emits when a
  # server sent a Content-Length.
  printf 'siphon-progress\t%s\t%s\tNA\t%s\n' "$have" "$size" "524288.0"
  sleep "$delay"
done

mv "$part" "$file"
printf 'siphon-file\t%s\n' "$file"
exit 0
