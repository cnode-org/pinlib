# Native Pin Format

This document defines the on-disk format and storage rules used by Pinlib's
native LMDB backend. It is a reference for implementers and maintainers. Most
applications should use the C API in `include/ocl/pinlib/pinlib.h` instead of
reading LMDB records directly.

## 1. Mental model

An artifact has an opaque object key, a head, and a payload.

```text
object key
    |
    v
published pin ----> head bytes
    |
    +--------------> payload chunks
    |
    +--------------> optional source artifact/range
```

The pin is the publication marker. A head, chunk, or lock without a published
pin is provisional storage, not an available artifact.

Pinlib stores four kinds of payload placement:

| Kind | Meaning |
|---|---|
| `contiguous` | Payload is stored as chunks belonging to this object. |
| `span` | Payload is one range inside another artifact's payload. |
| `linked` | Payload is the complete payload of another artifact. |
| `absent` | Payload is known but intentionally not resident here. |

The object key is opaque to Pinlib. Applications decide its syntax, meaning,
provenance, and catalogue policy.

## 2. Core invariants

1. A published pin is the only availability marker.
2. Publication of a complete artifact is atomic.
3. A lock is a temporary write claim, not an artifact.
4. `head` contains the artifact's own header bytes.
5. `chnk` contains only directly stored payload bytes.
6. `span` and `linked` artifacts must keep their source artifact alive.
7. The reverse index is derived; the target pin remains authoritative.
8. Corrupt or incomplete records must fail closed rather than being served.
9. Readers receive copied bytes, not pointers into an LMDB transaction.
10. All integers in the native format are unsigned big-endian.

## 3. LMDB layout

Every native environment uses these physical named databases:

| DBI | Key | Value | Purpose |
|---|---|---|---|
| `pins` | object key | `NativePin` | Published pins. |
| `pins` | `lock\0` + object key | `NativeLock` | Write claims. |
| `head` | object key | header bytes | Artifact head. |
| `chnk` | object key + `\0` + chunk number | payload bytes | Direct payload chunks. |
| `rvrs` | source object key | target object key | Derived reverse dependencies. |

The object key is encoded as NUL-separated atoms in LMDB keys. The public API
accepts the application's ordinary object-key string; callers should not build
physical LMDB keys themselves.

`rvrs` uses duplicate values. An entry means that the target currently claims a
`span` or `linked` dependency on the source. The target pin is authoritative if
the index and pin disagree. Pinlib can audit and rebuild this index.

## 4. Pin value

A pin value is:

```text
NativePin = PinPrefixV1 + PinBody
```

The fixed prefix is 48 bytes:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 3 | ASCII `PIN` |
| 3 | 1 | Header version, currently `1` |
| 4 | 1 | State |
| 5 | 1 | Aggregation |
| 6 | 2 | Flags, currently zero |
| 8 | 8 | Created time, milliseconds |
| 16 | 8 | Updated time, milliseconds |
| 24 | 8 | Expiry time, milliseconds; zero means no expiry |
| 32 | 8 | Logical byte length |
| 40 | 4 | Head length |
| 44 | 4 | Chunk count |

The body is a MessagePack map. Version 1 writers use an empty map unless a
Pinlib-owned body field is required by the operation. Unknown or malformed
body data is not trusted.

### State values

| Value | Name | Meaning |
|---:|---|---|
| 0 | `available` | Published pin may be read subject to inspection. |
| 1 | `evicting` | Marked for removal. |
| 2 | `released` | No longer retained as available material. |
| 3 | `corrupt` | Pin is known to be invalid. |

Other values are invalid.

### Lengths

```text
byte_length    = head_length + payload_length
```

For `contiguous`, `chunk_count` is the number of payload chunks. For `span`,
`linked`, and `absent`, it is zero. A pin with `byte_length < head_length` is
invalid.

## 5. Aggregation bodies

### Contiguous

The payload is stored under the object's `chnk` keys. A zero-length payload has
zero chunks. A non-empty payload has one or more chunks.

### Span

The body identifies a source object, an offset, and a length. The offset is in
the source payload, excluding the source head. The source must be published and
the requested range must fit within its payload.

The target's logical bytes are:

```text
target head + source payload[offset : offset + length]
```

### Linked

The body identifies a source object. The target uses its own head and the
source's complete payload. A linked source cannot create an unbounded chain or
a cycle; Pinlib validates the supported dependency depth.

### Absent

The pin and head exist, and the payload length is known, but the payload is not
resident in this environment. Inspection reports `source_absent`. This is an
intentional state, not an interrupted write and not a GC candidate merely for
being absent.

## 6. Locks and publication

A lock is stored in `pins` under `lock\0` plus the object key. Its fixed prefix
contains:

| Field | Meaning |
|---|---|
| magic/version | `LCK`, version `1` |
| flags | Currently zero |
| created time | Milliseconds |
| expiry time | Milliseconds; must be later than creation |
| lock ID | Caller-provided fencing value, at least 16 bytes |

The writer must prove ownership of the lock immediately before publication.
An active lock blocks another writer. An expired lock may be replaced. A
writer whose lease expires must fail rather than publish.

For a normal contiguous commit:

1. acquire or replace an expired lock;
2. write the head and payload chunks;
3. verify the lock still belongs to the writer;
4. write the available pin;
5. remove the lock in the same publication transaction.

If a process stops earlier, the lock and sidecars may remain. They are not
published material. Stale-lock planning/cleanup and GC remove them according to
their leases and the applicable plan.

## 7. API choices

| API family | Use it when | Placement |
|---|---|---|
| blob commit | Complete payload is already in memory. | `contiguous` |
| material write | Payload arrives as a stream and its length is discovered while writing. | `contiguous` |
| chunked write | Caller deliberately controls chunk layout and knows the length. | `contiguous` |
| span publish | Payload is a range of an existing artifact. | `span` |
| linked publish | Payload equals another artifact's complete payload. | `linked` |
| absent publish | Identity and length are known but bytes are deliberately elsewhere. | `absent` |

The blob and material-write APIs are the normal application paths. The chunked
API is lower-level and is mainly useful when the caller already has exact chunk
facts.

All option and result structs are versioned with `version` and `size`. Callers
must initialize those fields to the ABI version and `sizeof` the struct they
provide. Unsupported versions, undersized structs, invalid lengths, malformed
keys, and invalid dependency facts are rejected.

## 8. Reading

The one-shot range-read API and the progressive read handle expose the same
logical byte stream:

```text
head bytes followed by payload bytes
```

Reads may return less than the requested buffer size. The result reports the
logical length, current offset, bytes copied, and whether the read is complete.

Payload reads of an `absent` artifact fail as incomplete with reason
`source_absent`. Reads of a valid head remain available.

Native LMDB memory is transaction-owned. Pinlib copies returned bytes into
caller-owned buffers before the read transaction ends.

## 9. Dependencies, deletion, and relinking

Publishing a span or linked artifact creates a reverse-index entry from source
to target in the same transaction as the target pin.

A source with live dependants cannot be deleted or collected. Deletion may:

- delete one artifact when no live dependant protects it;
- delete a dependency closure when the caller explicitly requests it and all
  safety checks pass;
- relink linked dependants to a compatible replacement source.

The reverse index is checked against authoritative pins during audit, deletion,
GC, and relinking. Stale entries may be pruned; malformed or unsafe dependency
facts fail closed.

## 10. Inspection and maintenance

Inspection classifies storage evidence without deciding application policy. It
can report missing pins, invalid prefixes, missing heads, missing chunks,
length mismatches, invalid sources, out-of-range spans, expiry, and absent
payloads.

Pinlib provides read-only scans and summaries, stale-lock planning and cleanup,
reverse-index audit/rebuild, GC planning, and GC execution. GC may remove
expired, released, corrupt, incomplete, or orphaned managed state when the plan
allows it. It must not remove a live dependency or caller-owned files.

GC execution is plan-checked and idempotent: if the current records no longer
match the plan, the operation skips rather than deleting by stale facts.

## 11. Chunk policy

Version 1 uses:

```text
chunk size = 8,388,592 bytes
```

This is 8 MiB minus LMDB's 16-byte overflow-page header for the page sizes
Pinlib targets. Full chunks use that size; the final chunk stores its actual
length. Empty payloads have zero chunks.

The chunk size is a format constant and is not stored in each pin.

## 12. Compatibility surface

The public compatibility surface is:

- the C declarations in `include/ocl/pinlib/pinlib.h`;
- the versioned prefix and lock encodings above;
- the four aggregation meanings;
- the publication, lock, dependency, and read invariants in this document.

Applications should not depend on private C++ types, LMDB transaction layout,
MessagePack body fields not documented by an ABI version, or internal helper
functions. Format changes require a new supported version or an explicit
migration path.
