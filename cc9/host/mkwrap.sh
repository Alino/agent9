#!/bin/sh
# mkwrap.sh: make a directory of LLVM tools for building cc9 on Linux.
#
#   cc9/host/mkwrap.sh /path/to/llvm/bin /path/to/wrap
#   export CC9_LLVM=/path/to/wrap
#
# The cc9 scripts compile for a bare-metal target (x86_64-unknown-none,
# aarch64-unknown-none) and take every header from cc9/runtime/include. On
# macOS that is all clang looks at. On Linux clang also searches /usr/include
# and /usr/local/include, and then its own <limits.h> includes glibc's, and
# the build stops in glibc's headers. -nostdlibinc drops those two directories
# and keeps clang's own (stddef.h, stdarg.h, the intrinsics).
#
# The wrap directory holds links to every tool in the LLVM directory, with
# clang and clang++ replaced by scripts that add the flag. The scripts name the
# real compiler by path, so the directory can be moved, and made again at any
# time.
set -eu
[ $# = 2 ] || { echo "usage: $0 LLVM_BIN_DIR WRAP_DIR" >&2; exit 2; }
real=$(cd "$1" && pwd)
[ -x "$real/clang" ] || { echo "$0: no clang in $real" >&2; exit 1; }
mkdir -p "$2"
wrap=$(cd "$2" && pwd)
[ "$wrap" != "$real" ] || { echo "$0: the wrap directory must not be the LLVM directory" >&2; exit 1; }
for t in "$real"/*; do
	ln -sf "$t" "$wrap/"
done
for c in clang clang++; do
	[ -x "$real/$c" ] || continue
	rm -f "$wrap/$c"
	printf '#!/bin/sh\nexec "%s/%s" -nostdlibinc "$@"\n' "$real" "$c" > "$wrap/$c"
	chmod +x "$wrap/$c"
done
echo "$wrap: clang and clang++ add -nostdlibinc; set CC9_LLVM=$wrap"
