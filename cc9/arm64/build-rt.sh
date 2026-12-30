#!/bin/bash
# Build the C part of agent9's cc9 runtime for Plan 9 arm64 (no C++ runtime):
#   $CC9A_OUT/libcc9c.a   (default: out/ beside this script)
# usage: build-rt.sh        (run from anywhere)
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
CC9="$HERE/.."
OUT="${CC9A_OUT:-$HERE/out}"
LLVM="${CC9_LLVM:-/opt/homebrew/opt/llvm/bin}"
INC="$CC9/runtime/include"
O="$OUT/rt"; rm -rf "$O"; mkdir -p "$O"
base=(--target=aarch64-unknown-none -Xclang -mlong-double-64 -fsigned-char -ffp-contract=off -nostdlib -funwind-tables -fno-pic -femulated-tls -mno-outline-atomics -D__plan9__)
fail=0
cc() { # cc out flags... src
  local out="$1"; shift
  "$LLVM/clang" "${base[@]}" -isystem "$INC" "$@" -o "$O/$out" 2> "$O/$out.err" || { echo "FAIL $out"; head -30 "$O/$out.err"; fail=1; }
  [ -s "$O/$out.err" ] || rm -f "$O/$out.err"
}
cc n9syscall.o -c "$HERE/n9syscall_arm64.s"
cc setjmp.o -c "$HERE/setjmp_arm64.s"
for f in n9libc n9wrap xlocale stdio printf wchar fs poll shm9 netcompat net9 fenv; do
  cc $f.o -O2 -fno-builtin -c "$CC9/runtime/$f.c"
done
for f in posix_llvm pthread; do cc $f.o -fno-builtin -c "$CC9/runtime/$f.c"; done
for f in complex_builtins int128; do cc $f.o -O2 -c "$CC9/runtime/$f.c"; done
cc crt0.o -c "$CC9/runtime/crt0.c"
cc cstubs.o -O2 -c "$HERE/cstubs.c"
[ $fail = 0 ] || exit 1
rm -f "$OUT/libcc9c.a"
"$LLVM/llvm-ar" rcs "$OUT/libcc9c.a" "$O"/*.o
echo "built $OUT/libcc9c.a ($(ls "$O"/*.o | wc -l | tr -d ' ') objects); warnings: $(cat "$O"/*.err 2>/dev/null | grep -c warning)"
