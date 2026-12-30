#!/bin/sh
# No allocation, no I/O, no globals: looks at what the compiled library holds and calls.
#   tools/check_symbols.sh gcc ../../src/core/a.c
set -e
cc=$1
shift
mkdir -p build
bad=0
for f in "$@"; do
    $cc -std=c99 -O2 -I../../src/core -c "$f" -o build/symbols.o
    # B, D, C and their like: data that can be written.
    if nm build/symbols.o | grep -E ' [BbDdCGgSs] '; then
        echo "$f keeps state of its own"
        bad=1
    fi
    # Only arithmetic, and copying memory, may come from outside.
    other=$(nm -u build/symbols.o | awk '{ print $2 }' |
        grep -vE '^(smol_time_.*|sqrt|exp|log|ceil|llround|fabs|fmin|fmax|memcpy|memmove|memset|_GLOBAL_OFFSET_TABLE_|__stack_chk_fail)$' || true)
    if [ -n "$other" ]; then
        echo "$f calls: $other"
        bad=1
    fi
    # And every name it gives away has the library's prefix.
    if nm -g --defined-only build/symbols.o | awk '{ print $3 }' | grep -v '^smol_time_'; then
        echo "$f gives away a name without the prefix"
        bad=1
    fi
done
[ "$bad" = 0 ] && echo "no state, no allocation, no I/O, and only smol_time_ names"
exit "$bad"
