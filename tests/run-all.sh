#!/usr/bin/env bash
# Everything that can run without a browser.
#
# What cannot is in tests/README-e2e.md -- nine checks that need a real Chrome
# and are a manual list precisely because no local stand-in reproduces them.
set -uo pipefail

HERE="$(cd "$(dirname "$0")/.." && pwd)"
cd "$HERE"

BIN="bin/Release"
[ -x "$BIN/siphon-tests" ] || {
    echo "build first:  premake5 gmake && make -C build -j\$(nproc) config=release"
    exit 2
}

failed=0
run() {  # run <name> <command...>
    printf '\n=== %s ===\n' "$1"
    shift
    if "$@"; then :; else failed=1; fi
}

run "unit"        "$BIN/siphon-tests"
run "relay"       bash tests/relay-test.sh
run "extension"   bash tests/extension-test.sh
run "installer"   bash tests/install-test.sh

printf '\n'
if [ "$failed" = 0 ]; then
    echo "all suites passed"
else
    echo "SOMETHING FAILED -- see above"
fi
exit "$failed"
