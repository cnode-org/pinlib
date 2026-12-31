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

## Boundary and standalone use

Pinlib is a storage primitive, not a general LMDB wrapper and not a colour or image
library. A caller supplies an opaque object key and the material associated with it;
Pinlib provides transactional publication, immutable reads, chunking, range-backed and
linked material, lock/recovery handling, dependency bookkeeping, integrity inspection,
and garbage-collection planning.

The caller remains responsible for object identity, naming, provenance, metadata,
domain policy, and deciding when an object belongs in its catalogue. In OCL/Colordisk,
those responsibilities belong above Pinlib. Other applications can use the same
storage contract for arbitrary content-addressed artifacts such as cached results,
media, documents, or dataset fragments.

The SQLite module is an optional inspection adapter. Its `material` vocabulary is a
convenience surface and does not define the core Pinlib storage contract.

Pinlib is released under the MIT License. The vendored LMDB sources retain their
original copyright and license notices in `vendor/liblmdb/`.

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

Install the library and CMake package with:

```sh
cmake --install build --prefix /path/to/prefix
```

Installed CMake consumers can use the exported targets with:

```cmake
find_package(ocl_pinlib CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE OCL::ocl_pinlib)
```

To disable the optional SQLite module:

```sh
cmake -S . -B build -DOCL_PINLIB_BUILD_SQLITE=OFF
```

## Supported build environments

Pinlib requires CMake 3.20 or newer, a C++20 compiler, pthreads, and a
C11-compatible C compiler for the public header and vendored LMDB. SQLite3 is
required only when the optional SQLite module is enabled.

The project currently verifies these environments:

| Environment | Toolchain | Coverage |
|---|---|---|
| Ubuntu GitHub runner | GCC | Build and test |
| macOS GitHub runner | Apple Clang | Build and test |
| Ubuntu GitHub runner | Clang | AddressSanitizer and UndefinedBehaviorSanitizer builds |
| Debian development host | GCC and system SQLite3 | Build, install, consumer, and test checks |

Other platforms and compilers may work, but are not currently part of the
verified support matrix. The C ABI is intended to be consumable from C or C++;
the native implementation itself requires C++20.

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
- [C API contract](docs/c-api.md)

## Status

Pinlib is extracted from the OpenColorLab laboratory repository. The current implementation is an OCL-native storage engine and its object/header vocabulary is versioned by the accompanying specifications.
