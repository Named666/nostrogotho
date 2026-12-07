#!/usr/bin/env bash
set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT" || exit 1

NOB="$ROOT/nob"
if [ ! -x "$NOB" ]; then
    if ! gcc -std=c99 -Wall -Wextra -Wpedantic nob.c -o nob; then
        exit 1
    fi
fi

rm -f test_*.sqlite test_*.sqlite-shm test_*.sqlite-wal test_*.sqlite-journal
rm -f build/main build/main.exe

BEFORE=$(mktemp)
AFTER=$(mktemp)
trap 'rm -f "$BEFORE" "$AFTER"' EXIT

find . -type f -name '*.sqlite*' -not -path './.git/*' -print | sort > "$BEFORE"

./nob -test
status=$?

find . -type f -name '*.sqlite*' -not -path './.git/*' -print | sort > "$AFTER"

leaked=$(comm -13 "$BEFORE" "$AFTER")
if [ -n "$leaked" ]; then
    printf 'TEST DB LEAKS:\n%s\n' "$leaked" >&2
fi

if [ "$status" -ne 0 ]; then
    exit "$status"
fi
if [ -n "$leaked" ]; then
    exit 1
fi
exit 0
