#!/bin/bash
# Build openlibm for Plan 9 arm64 with the cc9 runtime headers: $CC9A_OUT/libcc9m.a.
# $OPENLIBM is an openlibm source tree (0.8.7 was used; default: openlibm/ beside this script).
# long double is 64-bit here (-Xclang -mlong-double-64), so only src/ is built
# and the files that need an extended format are skipped (they fail to compile
# and are listed).
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
CC9="$HERE/.."; OL="${OPENLIBM:-$HERE/openlibm}"
OUT="${CC9A_OUT:-$HERE/out}"
[ -d "$OL/src" ] || { echo "no openlibm source at $OL (set OPENLIBM)"; exit 1; }
LLVM="${CC9_LLVM:-/opt/homebrew/opt/llvm/bin}"
O="$OUT/libm"; rm -rf "$O"; mkdir -p "$O"
cflags=(--target=aarch64-unknown-none -Xclang -mlong-double-64 -fsigned-char -ffp-contract=off -nostdlib -fno-pic -isystem "$CC9/runtime/include" -I "$OL" -I "$OL/src" -I "$OL/include" -D__BSD_VISIBLE -O2 -w)
skipped=""
for f in "$OL"/src/*.c; do
  b=$(basename "$f" .c)
  "$LLVM/clang" "${cflags[@]}" -c "$f" -o "$O/$b.o" 2>"$O/$b.err" || { skipped="$skipped $b"; rm -f "$O/$b.o"; }
done
rm -f "$OUT/libcc9m.a"
"$LLVM/llvm-ar" rcs "$OUT/libcc9m.a" "$O"/*.o
echo "built $OUT/libcc9m.a ($(ls "$O"/*.o | wc -l | tr -d ' ') objects)"; echo "skipped:$skipped"
