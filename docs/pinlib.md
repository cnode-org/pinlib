# Pinlib

Pinlib is a small transactional store for immutable, content-addressed artifacts. It uses LMDB internally and exposes a C ABI.

You give Pinlib an opaque object key and bytes. Pinlib stores the artifact, publishes it atomically, and lets you inspect or read it later. The key may be an OCL object name, but Pinlib does not assign meaning to it.

## What Pinlib provides

- atomic publication of an artifact's header and payload;
- large payloads split into fixed-size chunks;
- caller-buffered range reads and progressive reads;
- per-object write locks and stale-lock recovery;
- material stored as a byte range of another artifact (`span`);
- material whose payload is another artifact's complete payload (`linked`);
- known artifacts whose payload is intentionally not local (`absent`);
- inspection, prefix scans, summaries, and corruption evidence;
- dependency tracking for span and linked artifacts;
- safe deletion, dependency-aware relinking, and GC planning/execution;
- an optional read-only SQLite inspection extension.

The final pin is the publication marker. A header, chunk, or lock left behind by an interrupted write is not a published artifact.

## What Pinlib does not provide

Pinlib does not decide:

- what an object key means;
- whether an object belongs in a catalogue or corpus;
- provenance, permissions, retention policy, or network custody;
- image, colour, document, or dataset semantics;
- compression, encoding, rendering, or conversion policy;
- temporary spool management outside an active write;
- a general-purpose LMDB key/value API.

Those decisions belong to the application using Pinlib. In OCL/Colordisk, Colordisk owns identity, provenance, image semantics, and product policy; Pinlib owns the managed local material store underneath it.

## The storage model

```text
opaque object key
        |
        v
  published pin ----> head bytes
        |
        +------------> payload chunks
        |
        +------------> optional source artifact/range
```

An artifact consists of a head and a payload. A contiguous artifact stores its payload in Pinlib chunks. A span or linked artifact stores its own head and refers to another published artifact for payload bytes. An absent artifact has a head and declared payload length but no local payload.

Pinlib currently uses four LMDB databases: `pins`, `head`, `chnk`, and `rvrs`. This is an implementation format, not an application-facing schema. The versioned details are documented in [Native pin format](native-pin-format.md).

## Minimal workflow

1. Open an environment.
2. Choose an opaque object key in the application layer.
3. Commit bytes through the single-shot or streaming API.
4. Close the environment when finished.
5. Reopen the same path to inspect and read the published artifact.

The object is not available to ordinary readers until publication succeeds. If a process stops during a write, stale-lock cleanup and GC can remove the unpublished sidecars after the lock lease expires.

## When Pinlib is a good fit

Pinlib is useful when an application needs a local, durable, deduplicated store of immutable artifacts with transactional publication and dependency-aware cleanup. Examples include media, build outputs, cached computations, documents, and dataset fragments.

It is not a good fit when you need arbitrary mutable records, SQL query semantics, distributed coordination, or application-level metadata management.

## Build

Requirements:

- CMake 3.20 or newer;
- a C++20 compiler;
- pthreads;
- SQLite3 only for the optional SQLite extension and its tests.

```sh
cmake -S . -B build
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Disable SQLite with:

```sh
cmake -S . -B build -DOCL_PINLIB_BUILD_SQLITE=OFF
```

## Repository layout

```text
include/ocl/pinlib/pinlib.h   public C ABI
src/pinlib.cpp                LMDB storage engine
src/pinlib_sqlite.cpp         optional SQLite inspection adapter
tests/                        native, C ABI, SQLite, and performance tests
vendor/liblmdb/               vendored LMDB
docs/native-pin-format.md     wire format and storage details
```
