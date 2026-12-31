#!/bin/sh
# Static analysis (item 79): clang --analyze over the kernel, the C library
# and the programs, each file with the flags it is built with. Any warning
# that tests/analyze-known.txt does not list is a failure.
#   tests/analyze.sh [FILE...]          (make analyze: everything)
# The Makefile passes ANALYZE_CFLAGS (for src/), ANALYZE_USER_CFLAGS
# and ANALYZE_TLS_CFLAGS (for user/tls/).
cd "$(dirname "$0")/.." || exit 2
if [ -z "$ANALYZE_CFLAGS" ] || [ -z "$ANALYZE_USER_CFLAGS" ]; then
    exec make -s analyze ANALYZE_FILES="$*"
fi
[ $# -gt 0 ] || set -- $(find src kernel modules user -name '*.c' | sort)
out=$(mktemp -d) || exit 2
trap 'rm -rf "$out"' EXIT

# One file: its warnings go to a file of their own, so that analyses that
# run at once do not mix. clang's exit code says if it could read the file.
export ANALYZE_CFLAGS ANALYZE_USER_CFLAGS ANALYZE_TLS_CFLAGS out
printf '%s\n' "$@" | xargs -P "$(nproc)" -I{} sh -c '
    case $1 in src/*|kernel/*|modules/*) flags=$ANALYZE_CFLAGS ;; user/tls/*) flags=$ANALYZE_TLS_CFLAGS ;; *) flags=$ANALYZE_USER_CFLAGS ;; esac
    log=$out/$(echo "$1" | tr / _)
    clang --analyze --analyzer-output text $flags "$1" > "$log" 2>&1 || echo "$1: clang failed" >> "$log.failed"
' sh {}

if ls "$out"/*.failed > /dev/null 2>&1; then
    cat "$out"/*.failed "$out"/*
    exit 1
fi
# "FILE: MESSAGE", with no line number: the known ones stay known when the
# lines around them move.
cat "$out"/* | sed -n 's/^\([^:]*\):[0-9]*:[0-9]*: warning: /\1: /p' | sort -u > "$out/found"
grep -v '^#' tests/analyze-known.txt | grep . | sort -u > "$out/known"
comm -23 "$out/found" "$out/known" > "$out/new"
if [ -s "$out/new" ]; then
    echo "clang --analyze found something new:"
    cat "$out/new"
    echo
    cut -d: -f1 "$out/new" | sort -u | while read -r file; do cat "$out/$(echo "$file" | tr / _)"; done
    echo "Fix it, or add its line to tests/analyze-known.txt if it is a false alarm."
    exit 1
fi
echo "clang --analyze: $# files, nothing new ($(wc -l < "$out/known") known false alarms)"
