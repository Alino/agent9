# AI Contributions — agent9 (the `cc9-runtime-fixes` branch of this fork)

*About AI slop.* Fair enough: a machine wrote this file and the changes on this branch that it describes. Call it instant ramen: it's fast, it's cheap, it's genuinely edible, and nobody should pretend it simmered on a stove all afternoon. The honest answer isn't a claim about quality. It's the record below: what the person directing the work asked for, what the model wrote, what the model got wrong, and which of those mistakes a test run caught rather than luck. That includes the defects in AI-written code that running CPython's regression suite on the port found, written down in the same detail as the wins. Bon appétit, but mind the sodium content.

Tracks what AI helpers contributed on this fork's branches versus the people directing them. It doesn't cover upstream's history.

## Human maintainers

agent9 is Alex Sadovsky's project (`Alino/agent9`): the cc9 runtime, the python9 port, and their design are upstream's. This fork was made from a one-commit clone at `9ffdb9c`, so this file can't say how upstream's own history divides between people and tools.

The work on this branch was directed by the fork's owner, called the contributor below. They chose the goals and corrected the course; their words are quoted where recorded.

## Contributions

### 2026-12-30 — pipe speed: two slowdowns found by benchmark, read-ahead made a choice (Claude Fable 5.2)

**What the contributor asked for.** "Can we mitigate the pipe throughput issue by only changing behavior when a pipe is shared?", then "yes, run the benchmark", then "find why blocking small-message reads got slower, then restore the busy reader performance". The benchmark was the AI's suggestion, in place of guessing at a slowdown nobody had measured.

**What the AI did.** About 60 lines in 4 files:

- `cc9/runtime/fs.c`: a blocking `read` of a pipe made one `stat` after every short read, to see what else was queued; one `stat` now covers up to eight reads.
- `cc9/runtime/poll.c`: whether a pipe's reader thread reads ahead is the program's choice. Off by default (read on demand, as this branch had it); on for a program run with `CC9_POLL_RING`, or with `CC9_PIPE_READAHEAD=1`. Reads out of the ring copy in two blocks, where upstream's loop copied a byte at a time with a division each.
- `cc9/runtime/net9.c`: descriptors that were never sockets skip the socket table's lock and scan.
- `cc9/README.md`: a paragraph on the switch.

"Only when the pipe is shared" was not built: the runtime cannot tell, since a pipe made before a fork is open in the child whether or not the child goes on to read it.

**How it was checked.** A benchmark written for this (a child writes a pipe, the parent reads; not in this tree), on Linux amd64 under hyper9 with KVM, medians of three runs against five of upstream's runtime at `9ffdb9c`:

| Case | Upstream | Before | Now | Now, `CC9_POLL_RING` |
|---|---|---|---|---|
| 64-byte messages, blocking read | 30,500 /s | 18,900 /s | 30,800 /s | 31,200 /s |
| Writer held up, reader busy 2 s | 0.62 s (with ring) | 2.03 s | 2.03 s | 0.73 s |
| Bulk, event loop, 64 KB writes | 50 MB/s | 204 MB/s | 205 MB/s | 168 MB/s |
| 64-byte messages, event loop | 3,100 /s | 9,200 /s | 9,890 /s | 3,270 /s |

Upstream's suite passes 11 of 11 and `pollring_gate` 6 of 6. CPython's regression suite: arm64 on macOS 407 files pass and the same 24 fail; amd64 on Linux 402 pass and 29 fail or crash. Not tested: a pipe that two processes read, with read-ahead switched on; that is upstream's behaviour and is expected to lose messages still. Upstream's runtime failed one benchmark case outright (4 KB writes, default ring: end of file after 0 of 64 MB, five runs of five); not investigated.

**Defects in the AI's work, and how each was caught.**

- The `stat` per short read, added earlier on this branch, made small blocking reads 38% slower than upstream. The benchmark caught it.
- The earlier work asked the socket table about every descriptor polled or read, at two system calls and a 1,024-entry scan each time. With read-ahead on, that made small messages about 25% slower than upstream. The benchmark caught it.
- The earlier work removed read-ahead for every program, which held a writer up for as long as its reader was busy (2.03 s against 0.62 s). The contributor asked for the mitigation; with the switch it is 0.73 s, and the remaining gap was not chased.
- `CC9_POLL_RING` is inherited, so a program that reads a shared pipe and is started by one that sets it gets read-ahead, and the lost messages with it. Known, not addressed.
- Unexplained: `test_functools` on amd64 died once with a segmentation fault in a threaded test during the loaded full run, and passed 15 runs afterwards. It may or may not be this change.

### 2026-12-30 — the tree builds on Linux, and `fma` on amd64 (Claude Fable 5.2)

**What the contributor asked for.** "build and test the amd64 branch on yellowfin" (a Linux amd64 host), then "address ... a compiler wrapper". Later: "Split the run time fixes from the Python 3.14 port", which is why this branch holds only `cc9/`; the CPython 3.14 port is on `py314-port`, stacked on this one.

**What the AI did.** About 85 lines in 5 files:

- `cc9/host/mkwrap.sh` (new, 34 lines): a directory of LLVM tools whose `clang` adds `-nostdlibinc`, for Linux, where clang otherwise reads glibc's headers. `regen-libcxx.sh` runs without ninja and with either sed. A paragraph in `cc9/README.md`.
- `cc9/runtime/fma.c` (new, 33 lines), built by `build-libm.sh`: `fma` for amd64, over openlibm's, correcting the sign of an underflowed result. Not asked for; CPython's `test_math` on amd64 showed the defect. `fmal` is not corrected.

**How it was checked.** On a Linux amd64 host under hyper9, with the LLVM 22.1.8 release binaries and only this tree's scripts: wrapper, libc++ headers, runtime and libm built, and upstream's suite (`cc9/test/suite`) passed 11 of 11. The `fma` case was checked from the CPython 3.14 build of the other branch. The split itself only moved files between branches: this branch's `cc9/` is byte for byte the tree those checks ran on, but upstream's own `python9` (CPython 3.11) was never built against it.

### 2026-12-30 — amd64 link failure fixed, found by building on Linux (Claude Fable 5.2)

**What the contributor asked for.** "rerun the regression suite on the fresh build; build and test the amd64 branch on yellowfin", then "Commit, push".

**What the AI did.** About 115 lines changed in 6 files:

- `cc9/runtime/n9wrap.c` (new, 83 lines, moved from `cc9/arm64/cstubs.c`): the C wrappers over eight system calls (path-length check, process-wide working directory, `semacquire` retried across notes), now built for both architectures.
- `cc9/test/n9syscall.s`: the amd64 thunks for those eight calls renamed `n9raw_*`, as the arm64 ones already were. `cc9/host/build-runtime.sh` and `cc9/arm64/build-rt.sh` compile the new file.
- `cc9/test/pollring_gate.c`: test 6 skips its ring-size check when `FIONREAD` is reporting the kernel's queue.

**How it was checked.** On a Linux amd64 host with LLVM 22.1.8, upstream's `build-runtime.sh` and `build-libm.sh` (C and C++ runtime), from upstream's commit `9ffdb9c` and from this branch, both run under hyper9: upstream's suite (`cc9/test/suite`, 11 programs) passes 11 of 11 on both, and the 41 C programs in `cc9/test` exit the same on both except `ttygate`, which run without an argument now exits 2 where upstream exits 1 (its real exit code). On arm64, CPython's regression suite on a build from this tree: 407 test files pass and 24 fail, the same 24 as before this branch's last three commits. CPython was not built for amd64. The Linux build needed `-nostdlibinc` added to clang from outside the tree; upstream's scripts aren't changed for that.

**Defects in the AI's work, and how each was caught.**

- The branch as first pushed didn't link for amd64: the runtime called `n9raw_semacquire`, which only the arm64 thunks defined. The first commit's message said amd64 was unbuilt; the amd64 build the contributor asked for caught it.
- The pipe change in the first commit (a pipe's reader no longer reads ahead) broke `pollring_gate` test 6, which measured that read-ahead. The gate run caught it. The change also takes back a throughput optimisation upstream added on purpose; that trade-off hasn't been put to upstream.

### 2026-12-30 — arm64 support files, so the fork builds on its own (Claude Fable 5.2)

**What the contributor asked for.** "yes, add the arm64 support files to the fork", after the AI pointed out that the commit below couldn't build for arm64 without files kept outside this tree.

**What the AI did.** Moved in the files it had written for the entry below, about 390 lines in one new directory on this branch (the other, `python9/port/cc9-arm64/`, about 1,730 lines, is on `py314-port`):

- `cc9/arm64/` (~390 lines): system-call stubs, `setjmp`, the linker script, C stand-ins for the C++ runtime, and scripts that build the C runtime and openlibm.

The scripts' paths were rewritten to find things inside this tree or through `CC9A_OUT`, `PY9_SRC`, `PY9_DEPS` and `OPENLIBM`, and each directory has a README.

**How it was checked.** One full build from this tree into an empty output directory: the runtime, openlibm, OpenSSL, then CPython from a freshly unpacked 3.14.11 source with the patch applied. The interpreter ran under hyper9 and imported `ssl`, `sqlite3`, `ctypes`, `decimal`, `bz2`, `lzma`, `multiprocessing` and `termios`. The regression suite wasn't run on this build. The frozen-module headers were copied from an earlier native build, as the README describes, not regenerated.

**Defects in the AI's work, and how each was caught.**

- `build-openssl.sh` exited 1 after a successful build (its last command was a `grep` for errors that found none), which stopped the test build before Python. The test build caught it; the script now exits on whether the libraries exist.

### 2026-12-30 — cc9's C runtime ported to arm64 and fixed against CPython 3.14's test suite (Claude Fable 5.2)

**What the contributor asked for.** "Trial approach 1 to building an arm64 python 3 for 9front/hyper9", then "Change the target to Python 3.14, and continue until it works." Later: "Can you address signal/alarm issues by layering on top of notes?", "fix the hanging test_subprocess files", "Fix failing tests", and "Fix the h9 and runtime bugs". The contributor reported two of the defects below themselves ("missing termios", "Delete key does not delete in the repl"). This commit is their request: "fork agent9 and commit the runtime changes there".

**What the AI did.** About 4,080 lines added and 410 removed in 20 files, all C runtime except two:

- `cc9/runtime/posix_llvm.c` (~1,560 added): POSIX signals and `alarm` carried by notes, fork and wait through one helper thread, exit status in the exit string, file locks, a one-entry user and group database, console `termios`.
- `cc9/runtime/net9.c`, `netcompat.c`, `poll.c` (~1,370 added): listening sockets polled through an acceptor thread, `EAGAIN` on non-blocking `accept`, close tearing a connection down, half-close, a 1,024-socket table, socket options read back, `socketpair`, unconnected UDP, and a pipe poll that doesn't read ahead of other processes.
- `cc9/runtime/fs.c` (~650 added): `EPIPE`, `EBADF` and `ENAMETOOLONG` where the runtime gave other errors, `utime` with a null argument, which descriptors count as a terminal, the window size.
- `cc9/runtime/crt0.c`, `pthread.c`, `n9libc.c` (~370 added): arm64 start-up, the forking thread's identity kept in the child, a process-wide working directory.
- `printf.c`, `stdio.c`, `wchar.c`, `fenv.c`, `shm9.c` and six headers (~120 added): `%zd` as 64 bits, `strftime` overflow, arm64 floating-point environment.
- `cc9/host/elf2aout.py` (4 added): arm64 a.out output. (`python9/port/cc9/config.c`, 8 lines added in the same work, is on `py314-port`.)

The other arm64 pieces written in the same work were not in that commit and were added later: the system-call stubs, `setjmp` and the linker script are in `cc9/arm64/` (the entry above), and the CPython 3.14 build script is on `py314-port`.

**How it was checked.** Built for Plan 9 arm64 only, with host clang, and run under hyper9 on a Mac's hypervisor. CPython 3.14.11's regression suite on the resulting interpreter: 406 test files pass and 25 fail (run 21 of the work). The last two changes (`isatty` for a duplicated console, `tcgetattr`'s control characters) were checked by typing into the REPL through a pseudo-terminal, and the suite wasn't rerun after them. **Not built or run at the time: the amd64 build upstream ships, the C++ runtime, and anything on real 9front.** These files are shared with those builds, and the amd64 build did turn out not to link (the entries above, where amd64 and the C++ runtime were then built and run). Real 9front is still untried.

**Defects in the AI's work, and how each was caught.**

- Four faults in the AI's own pipe and poll layer (lost messages on a shared pipe, a helper thread reading ahead, end of file reported late, a child's stale poll entries) were found by CPython's tests, some only after several wrong theories.
- `isatty` accepted only descriptors 0 to 2, so the line-editing REPL, which works on duplicates, failed with `ENOTTY`. The contributor caught it by running the REPL.
- `tcgetattr` reported every control character as 0, so the Delete key did nothing in the REPL. The contributor caught it by typing.
- Still open: `isatty` says yes for `/dev/cons` whatever is behind it, so a program started with no terminal still believes it has one. Found when the REPL looped on end of file; worked around outside this tree, not fixed here.
- The change is one commit, not split by topic: the pieces are interleaved in `posix_llvm.c`, and the AI didn't separate them.
