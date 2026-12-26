#!/bin/sh
# Host test for 350d/autoiso.c. Needs gcc.
set -e
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
# autoiso.c includes "headers.h" from its own folder: build a copy next to
# the fake headers.h instead of the real one.
cp "$here/../../../350d/autoiso.c" "$here/../../../350d/autoiso.h" "$here/headers.h" "$here/test_autoiso.c" "$work/"
gcc -std=gnu89 -Wall -Wextra -Wno-unused-parameter -o "$work/test" "$work/test_autoiso.c" -lm
"$work/test"
