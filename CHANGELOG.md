# Changelog

All notable changes to Pinlib are documented here.

## [0.1.0] - Unreleased

Initial standalone release, extracted from the OpenColorLab laboratory
repository.

### Included

- transactional LMDB storage for immutable, content-addressed artifacts;
- contiguous, chunked, span, linked, and absent payload placement;
- C ABI for publication, reads, inspection, locks, dependency maintenance, and GC;
- optional read-only SQLite inspection extension;
- CMake install and package exports;
- C ABI, persistence, SQLite, external-consumer, and real-media fixture tests;
- MIT licensing with retained LMDB third-party licensing.

### Boundary

Pinlib owns managed local artifact storage. Object identity, provenance,
catalogue membership, image semantics, colour handling, and product policy
remain the responsibility of the calling application.
