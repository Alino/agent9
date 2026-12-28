---
title: cc9 poll layer — who owns which fd
created: 2026-12-28
updated: 2026-12-28
type: concept
tags: [plan9, ipc, cross-compile, done]
---

# cc9 poll layer — who owns which fd

Rules for `cc9/runtime/poll.c`. Breaking one shows up as a hang or as a pipe that
closes by itself, usually far from the cause. See also [[build-toolchain]] and
[[browser-webview-plan9]].

- **`SOCK_NONBLOCK` must reach the fd table.** curl passes it to `socket()` and never
  calls `fcntl`. A flag that is accepted and dropped leaves the socket blocking.
- **The reader and the writer thread each use a private dup** (`rfd`, `wfd`), never the
  application's number. After `close()` that number can belong to something else.
- **Close a private dup and forget its number in one step, under `tab_lock`.** `fork()`
  takes the same lock while the table is copied. Otherwise a child closes a number that
  has just been given to a new pipe.
- **`close()` does not wait for the peer.** The writer finishes the ring in the
  background; the peer sees EOF after the last byte.
- **Datagram sockets bypass the write ring.** It is a byte stream and would merge packets.

Gates: `nonblock_gate`, `pollring_gate`, `pollfork_gate`, `pollstress_gate`. They need a
loopback address: `ip/ipconfig loopback /dev/null 127.1`.
