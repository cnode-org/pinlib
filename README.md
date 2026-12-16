# Pinlib

Pinlib is a transactional native material store for immutable, content-addressed byte objects.

It provides a small C ABI and a C++ implementation over LMDB for:

- exact material publication with locks and fail-closed recovery;
- contiguous, span, linked and absent payload aggregation;
- chunked writes and caller-buffered range reads;
- snapshot-backed progressive reads;
- material inspection and prefix scans;
- reverse dependency auditing and rebuilding;
- bounded closure deletion and linked-dependant relinking;
- stale-lock planning, garbage-collection planning and execution;
- optional SQLite inspection through a loadable extension.

Pinlib owns managed local material storage. It does not decide corpus membership, source custody, image semantics, colour conversion, render policy or application state.

## Build

Requirements:

- CMake 3.20 or newer;
- a C++20 compiler;
- pthreads;
- SQLite3 for the optional SQLite extension and tests.

```sh
cmake -S . -B build
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

To disable the optional SQLite module:

```sh
cmake -S . -B build -DOCL_PINLIB_BUILD_SQLITE=OFF
```

## Layout

```text
include/ocl/pinlib/pinlib.h   public C ABI
src/pinlib.cpp                native LMDB storage engine
src/pinlib_sqlite.cpp         optional SQLite virtual table
tests/                        conformance, SQLite and performance tests
vendor/liblmdb/               vendored LMDB implementation
docs/                         storage and format specifications
```

## Storage model

```text
object
  -> material lock
  -> head bytes
  -> payload chunks or an aggregation reference
  -> published pin
```

The LMDB environment uses the physical databases `pins`, `head`, `chnk` and `rvrs`. A published pin is the lifecycle and placement record for one exact material object. Payload bytes may be stored contiguously, resolved through one source range, linked to another complete material object, or intentionally absent.

The native format and ownership boundary are documented in:

- [Pinlib specification](docs/pinlib.md)
- [Native pin format](docs/native-pin-format.md)

## Status

Pinlib is extracted from the OpenColorLab laboratory repository. The current implementation is an OCL-native storage engine and its object/header vocabulary is versioned by the accompanying specifications.
