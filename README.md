# ERMFS — Ephemeral RAM Memory File System

**ERMFS** is a volatile, RAM-backed, compression-aware, dynamically resizing filesystem designed for execution and compilation environments that rely on piped or in-memory data streams.

## Features

- 📦 Fully in-RAM file storage
- 🔄 Auto-grow on write; no predefined file size limits
- 🗜️ Auto-compress files on close using gzip
- 🔓 Auto-decompress files on open, in-place
- 🧠 Zero-copy memory access with placement-style allocation
- 📂 Acts like a filesystem; lives like a cache demon

## Use Cases

- Running `gcc` with stdin-based compilation and auto-linking
- Temporary high-performance storage for build systems
- Experimental execution environments using `memfd_create` and `fexecve`
- RAM-only systems with dynamic allocation and transparent compression

## Status

> **Early Incantation** — actively architecting. Codex is the team lead. Tuesday is judging silently. Jeremy is a UNIX wizard.

## Build

Run `make` to build the static library `libermfs.a`. Run `make test` for the regression suite; use `make clean && make ERMFS_LOCKLESS=1 test` for the optional atomic mode build.

### Phase 3 concurrency status

The descriptor table now reserves and pins slots with CAS, publishes only initialized
entries, and prevents reclamation during active descriptor operations. Each descriptor
owns its offset. Registry entries use hash-based probing and pinned lookup in the
optional atomic mode; empty objects can be reclaimed safely when no other handle or
export references them.

The optional `ERMFS_LOCKLESS` implementation is **not yet a formally lock-free
filesystem**: per-path hash stripes serialize first creation and removal, mutable
file buffers use a per-file atomic gate, and close waits for already-active calls.
These are safety steps, not the final lock-free progress guarantee. Switch runtime
modes only while all filesystem calls are quiescent. The legacy direct buffer API
still requires callers to synchronize access to borrowed pointers.

Run the suite in both configurations, including concurrent descriptor close/stat,
shared-file operations, first creation, and registry recycling tests.

## License

🧙‍♂️ Sorcerer's License, v1.0 — Use at your own peril. May summon tempfiles.

