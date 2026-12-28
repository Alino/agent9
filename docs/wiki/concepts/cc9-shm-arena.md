---
title: cc9 shm arena — one segment for a family of processes
created: 2026-12-28
updated: 2026-12-28
type: concept
tags: [plan9, ipc, arch, done]
---

# cc9 shm arena — one segment for a family of processes

A Plan 9 process has 10 segment slots (NSEG), and five are left for shared memory. With
a pool per process, a browser's UI process runs out after a handful of page processes,
and from then on every page is blank. See also [[browser-webview-plan9]] and
[[plan9-namespaces-for-agents]].

Set `CC9_SHM_ARENA=<name>` for the whole family and `cc9/runtime/shm9.c` carves all
pools, 256 MB each, from one demand-paged segment `#g/<name>`: 63 chunks, one attach.
Without the variable nothing changes.

- Each process keeps a ledger of the references it holds. When it dies without closing,
  the next process that claims a chunk takes those references back.
- The name keeps the memory alive. Whoever chose it removes `#g/<name>` at the end; the
  `ladybird` launcher does that, and also clears names of browsers that are gone.
- Large buffers that stay unused for two seconds give their pages back with segfree(2).

Gate: `cc9/test/arena_gate.c`. Run the shm gates one at a time: they share the
system-wide limit on `#g` segments.
