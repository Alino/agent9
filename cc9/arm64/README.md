# cc9 runtime for Plan 9 arm64 (C only)

The pieces that build the C part of the cc9 runtime for Plan 9 arm64 with a
host clang, without the C++ runtime. Written to build CPython 3.14 (see
`python9/port/cc9-arm64`). Trial quality: built on macOS and run under
[hyper9](https://github.com/progrium/hyper9) on its hypervisor engine only.
Not run on real 9front.

| File | What it is |
|---|---|
| `n9syscall_arm64.s` | Plan 9 system-call stubs for arm64 |
| `setjmp_arm64.s` | `setjmp` and `longjmp` |
| `plan9_arm64.ld` | Linker script for a Plan 9 arm64 a.out image |
| `cstubs.c` | C stand-ins for what the C++ runtime provides, a hardware `fma`, and other arm64-layer helpers |
| `build-rt.sh` | Builds `libcc9c.a` from `../runtime` and the files above |
| `build-libm.sh` | Builds `libcc9m.a` from an openlibm source tree |
| `cc9a` | Compiles and links one C program: `cc9a out src.c...` |

## Building

Needs LLVM clang and `llvm-ar` (`CC9_LLVM`, default
`/opt/homebrew/opt/llvm/bin`) and an lld (`CC9_LLD`, default `zig ld.lld`).

```sh
./build-rt.sh                               # -> out/libcc9c.a
OPENLIBM=/path/to/openlibm ./build-libm.sh  # -> out/libcc9m.a   (openlibm 0.8.7 was used)
./cc9a hello hello.c                        # -> hello (a.out) and hello.elf
```

`CC9A_OUT` moves `out/` elsewhere.

## Notes

- `long double` is IEEE double (`-Xclang -mlong-double-64`), so openlibm's
  extended-precision files are skipped; `build-libm.sh` lists them.
- Everything is compiled `-ffp-contract=off`.
- `../host/elf2aout.py` writes the arm64 a.out header.
