---
date: 2026-08-12
status: accepted
basis: 0030
implementation: partial
amended: 2026-08-30
---

# Native Pin Format

This specification defines the native Pinlib LMDB pin format for the canonical
C++ Pinlib storage engine.

New LMDB material-store work belongs in native C++ Pinlib and should be consumed
by other runtimes through the C ABI.

## Scope

This format applies to LMDB material pins only. Pinlib does not expose sink APIs
on the local material path.

The C++ implementation in `cpp/pinlib` covers the native C ABI and version 1
fixed-prefix format,
consistency checks, LMDB environment open/close, native pin prefix lookup from
the `pins` DBI, and material inspection across logical `pins`, `head`, `chnk`,
and `rvrs` addresses. It also exposes cursor scans over `pins`, a dry-run GC
planner, a material-store summary ABI, caller-buffered committed material range
reads, and snapshot-backed material read handles for lazy decoder callbacks.
Native lock value encode/decode and stale-lock planning over `pins:lock` are
also implemented. The write path implements single-shot commits, streaming
material write handles that discover payload length before pin publication,
stale-lock cleanup execution, one-item GC execution, and single-transaction
material deletion from caller-supplied aggregation facts. It also has an optional
SQLite loadable extension exposing read-only material facts as virtual-table
rows. Pin body and lock body MessagePack decoding and multi-item/batched cleanup
are not implemented yet.

The format is optimized for:

- fast expiry and lifecycle scans;
- cheap byte-size accounting;
- cheap payload delete planning;
- robust corruption/truncation detection;
- enough flexible body space for semantic fields that are not scan-critical.

The format is not shared row truth. It is Pinlib material lifecycle and aggregation
evidence.

## Native LMDB Logical Addresses And Physical DBIs

Specs render material-store evidence in colon-separated logical address
notation. These names are not one LMDB named database per address family.
Native Pinlib opens exactly these physical DBIs:

```text
pins
head
chnk
rvrs
```

The material evidence maps to physical DBIs and byte keys as follows:

```text
evidence                     physical LMDB placement
pin                          dbi pins, key lmdb_key(<object>)
lock                         dbi pins, key lock\0lmdb_key(<object>)
head                         dbi head, key lmdb_key(<object>)
chunk NNNNNN                 dbi chnk, key lmdb_key(<object>)\0NNNNNN
reverse dependency           dbi rvrs, key lmdb_key(<source_object>), value lmdb_key(<target_object>)
```

`<object>` is the canonical colon-rendered material object name, for example
`univ:img-a:native`. Native LMDB stores the material object
name as NUL-separated byte atoms inside the selected DBI:

```text
canonical material name: univ:img-a:native
R2/object key:          univ/img-a/native
LMDB byte key:          <dbi>/univ\0img-a\0native
```

This byte encoding is written below as `lmdb_key(<object>)`. The `lock\0`
sidecar prefix is not a material object namespace and must not be a legal first
atom of a material object.

`pins:<object>` stores one committed pin value per canonical material object:

```text
val NativePin
```

`pins:lock:<object>` stores one per-object write lock:

```text
val NativeLock
```

The lock record shares the physical `pins` DBI, but its `lock\0` byte prefix
keeps ordinary pin scans and lifecycle scans from interleaving availability
records with write-control records.

The `head` DBI entry keyed by `lmdb_key(<object>)` stores the object's
standalone OCL head:

```text
val COLOR[version:u8][header_msgpack]
```

`chnk:<object>:NNNNNN` stores canonical payload chunks:

```text
val payload bytes
```

`rvrs:<source-object>` stores the set of target objects that currently depend
on a source object through `span` or `linked` aggregation:

```text
key   = lmdb_key(source_object)
value = lmdb_key(target_object)
```

The physical `rvrs` DBI is opened with `MDB_DUPSORT`. `rvrs` is a derived
reverse index. The target pin remains authoritative for dependency kind, source,
span offset, and span length. Pinlib may rebuild `rvrs` from published pins, but
must never reconstruct or alter a pin from `rvrs`.

`rvrs` is required for a trusted PIN1 environment. Writable open may create it
only when the store has no existing `pins` DBI entries of any kind, including
lock sidecars. Read-only open requires it to exist with `MDB_DUPSORT`. Writable
open must reject any non-empty `pins` DBI without `rvrs`; creating an empty
reverse index beside existing pins would make source deletion unsafe. A future
explicit rebuild/migration tool may derive `rvrs` from pins atomically, but
environment open must not silently bless pre-`rvrs` stores.

Chunk size is an environment layout constant. Version 1 uses:

```text
chunk_size = 8388592
```

This is 8 MiB minus the 16-byte LMDB overflow-page header, matching LMDB's
documented efficient large-value shape on the 4 KiB page-size systems Pinlib is
currently targeting. Final chunks store their actual byte length.

The chunk size is not stored in each pin.

## Connection and DBI Lifetime

The native C ABI treats `ocl_pinlib_env` as the Pinlib connection object for
one LMDB material environment. Applications and runtimes should open it once
per environment and hold it until shutdown or until the environment is no
longer needed.

`ocl_pinlib_env_open` opens the canonical named DBIs once and stores the DBI
handles in the native connection. Writable opens create missing canonical DBIs.
Read-only opens mark missing DBIs unavailable instead of creating them. Ordinary
read, write, scan, GC, and summary operations use the connection's DBI handles;
they must not repeatedly open named DBIs as part of each material request.

LMDB values returned by `mdb_get` or cursor calls are transaction-owned mapped
memory. The C ABI must not return those pointers for material bytes. Public
material read APIs copy bytes into caller-owned buffers before ending the LMDB
read transaction.

## Native Lock Value

A native lock value is:

```text
NativeLock = LockPrefixV1 lock_id LockBody
```

The first four bytes are:

```text
0  3  magic = "LCK"
3  1  header_version = 1
```

`header_version` is an unsigned byte, not ASCII text. The rendered shorthand
`LCK1` means the three magic bytes followed by version byte `0x01`.

Version 1 uses a 28-byte fixed prefix:

```text
offset  size  field
0       3     magic = "LCK"
3       1     header_version = 1
4       4     flags u32be
8       8     created_at_ms u64be
16      8     expires_at_ms u64be
24      4     lock_id_length u32be
28      ...   lock_id bytes
...     ...   lock body, MessagePack map
```

Version 1 defines no lock flags. Writers must set `flags = 0`; readers must
reject unknown non-zero flags unless a later supported version defines them.

`lock_id` is an opaque fencing token and must be at least 16 bytes. It is not a
host, process, node, user, application, or library identity. A writer that
publishes a pin must prove that logical `pins:lock:<object>` still contains its
own `lock_id`.

`created_at_ms` and `expires_at_ms` are unsigned wall-clock millisecond
timestamps. `expires_at_ms` must be greater than `created_at_ms`; non-expiring
locks are invalid. Pinlib does not renew locks periodically. A writer chooses a
lease long enough for the intended write and must fail rather than publish if
its lock has expired before pin publication.

The lock body starts immediately after the lock id and runs to the end of the
LMDB value. The body is reserved for future storage-engine diagnostics and must
not carry application, node, user, host, or library semantics unless a later
documented lock version adds opaque caller-supplied fields.

## Pin Value

A native pin value is:

```text
NativePin = PinPrefixV1 PinBody
```

The first four bytes are:

```text
0  3  magic = "PIN"
3  1  header_version = 1
```

`header_version` is an unsigned byte, not ASCII text. The rendered shorthand
`PIN1` means the three magic bytes followed by version byte `0x01`.

## Pin Prefix V1

Version 1 uses a 48-byte fixed prefix:

```text
offset  size  field
0       3     magic = "PIN"
3       1     header_version = 1
4       1     state
5       1     aggregation
6       2     flags u16be
8       8     created_at_ms u64be
16      8     updated_at_ms u64be
24      8     expires_at_ms u64be, 0 means never
32      8     byte_length u64be
40      4     header_length u32be
44      4     chunk_count u32be
48      ...   pin body, MessagePack map
```

All integer fields are unsigned big-endian.

`aggregation` is an unsigned byte:

```text
0  absent
1  contiguous
2  span
3  linked
4..255 reserved
```

Version 1 defines no flags. Writers must set `flags = 0`; readers must reject
unknown non-zero flags unless a later supported version defines them. Sequential
lifecycle and GC scans must be able to classify state, aggregation, timestamps,
logical length, header length, and chunk count from this fixed prefix without
decoding MessagePack.

## State

`state` is an unsigned byte:

```text
0  available
1  evicting
2  released
3  corrupt
```

All other values are reserved.

An in-progress LMDB write is not represented by a persisted `committing` pin in
version 1. In-progress writes are represented by `pins:lock:<object>` records
and `head` DBI entries, plus possibly provisional
`chnk:<object>:NNNNNN` payload evidence. The final pin is the publication marker
for ordinary complete-material readers.

## Length Fields

`byte_length` is the logical material object length visible at the Pinlib read
boundary:

```text
byte_length = header_length + payload_length
```

`header_length` is the length of the object's `head` DBI value.

`payload_length` is derived:

```text
payload_length = byte_length - header_length
```

If `byte_length < header_length`, the pin is invalid.

For canonical contiguous aggregation:

```text
aggregation = contiguous
chunk_count = ceil(payload_length / 8388592)
```

Every full chunk before the last must be exactly 8388592 bytes. The last chunk
length is derived:

```text
last_chunk_length = payload_length - ((chunk_count - 1) * 8388592)
```

If `payload_length = 0`, canonical writers use contiguous aggregation with
`chunk_count = 0` and no `chnk` value.

For span aggregation:

```text
aggregation = span
chunk_count = 0
payload_length = PinBodyV1.aggregation.length
```

The span offset is in the source object's payload byte stream, not in
that source object's logical material stream including its own `head`
bytes. A target range-backed object therefore reads its own `head` and
then reads the selected payload range from the source object.

For linked aggregation:

```text
aggregation = linked
chunk_count = 0
payload_length = source object's payload_length
```

The linked source object supplies the target's complete payload byte stream.
The target object supplies its own head. Linked aggregation has no offset or
length in the pin body.

For absent aggregation:

```text
aggregation = absent
chunk_count = 0
payload_length = byte_length - header_length
```

Absent aggregation is intentional non-residency. The object has a real pin and
head, but no resident payload chunks. Inspect reports it as incomplete with
reason `source_absent`.

## Pin Body

The pin body starts at byte 48 and runs to the end of the LMDB value. There is
no body length field because LMDB supplies the value length.

The pin body is a Pinlib-authored MessagePack map. The minimum valid body is an
empty map.

Public write APIs must not accept serialized pin body bytes from callers.
Pinlib constructs and encodes the body as part of the native pin record. The
native ABI emits the minimum empty map for contiguous and absent pins, a typed
`span` aggregation map for pins whose target payload resolves from a source
material payload range, and a typed `linked` aggregation map for pins whose
target payload is the complete payload of another material object. The named
fields below are the legal Pinlib-authored fields for typed body construction.

The body carries semantic and diagnostic fields that are not required for fast
storage-engine scans. Version 1 body fields are:

```phu|
record PinBodyV1 {
  class TEXT OPTIONAL
  producer TEXT OPTIONAL
  comment TEXT OPTIONAL
  digest DigestRef OPTIONAL
  payload TEXT OPTIONAL
  subject TEXT OPTIONAL
  aggregation AggregationV1 OPTIONAL
}
```

The object key is the pin identity. Pin bodies must not carry a separate pin
identifier. Generic catch-all fields and storage-aggregation object families are
not valid native pin body fields. `class` is the typed material class, such as
`bytenode`, `image`, `icc_profile`, or `preview`; it is independent from storage
aggregation.

`producer` names the component, runtime, or algorithm that produced the
material. `comment` is optional diagnostic prose; lifecycle and GC reasons
remain structured enum fields outside the pin body.

`payload` and `subject` are optional fields derived from the OCL head.
They are conveniences for inspection and query surfaces, not authority. The
authoritative content facts remain in the object's `head` DBI value.

`aggregation` is Pinlib-owned physical aggregation metadata. It is required when
the pin prefix declares span or linked aggregation and optional for ordinary
contiguous or absent aggregation. Version 1 aggregation records are:

```phu|
record AggregationV1 {
  aggregation TEXT # contiguous | span | linked | absent
  span SpanV1 OPTIONAL
  linked LinkedV1 OPTIONAL
}

record SpanV1 {
  source_object TEXT
  offset INTEGER
  length INTEGER
}

record LinkedV1 {
  source_object TEXT
}
```

For `aggregation = contiguous`, the prefix `chunk_count` and derived
`payload_length` are the aggregation facts. For `aggregation = span`, `span` is
required. `span.source_object` names another material object. It may be resident
bytenode material, resident image material, or an absent source object that
declares the source payload length for reference residency. `span.offset` and
`span.length` are unsigned payload-byte positions in that source object's
payload. For `aggregation = linked`, `linked` is required and
`linked.source_object` names another material object whose complete payload is
the target payload. For `aggregation = absent`, the prefix logical lengths are
the only placement facts.

Unknown body fields must be ignored by readers.

## Scan Rules

A scanner that only needs lifecycle, size, and aggregation facts may read only
the fixed prefix. It must require:

```text
value length >= 48
magic == "PIN"
header_version is supported
state is known or explicitly handled as unknown
aggregation is known or explicitly handled as unknown
flags are zero
byte_length >= header_length
```

GC planners may decide whether a pin is expired from:

```text
state
expires_at_ms
updated_at_ms
```

Size accounting may use:

```text
byte_length
header_length
payload_length = byte_length - header_length
chunk_count
```

Readers that need semantic fields must decode the pin body.

## Cursor Scan ABI

The native C ABI exposes a read-only `pins` cursor. The cursor holds one LMDB
read transaction for its lifetime and returns rows in LMDB key order.

Scan options include:

```text
prefix bytes, optional
now_ms, optional expiry-evaluation time
flags
```

Version 1 defines one scan flag:

```text
OCL_PINLIB_SCAN_VALIDATE_MATERIAL
```

Without that flag, each scan item decodes only the pin prefix and returns
material status `unvalidated`, unless the pin itself is malformed or marked
corrupt. With the flag, the scan item performs the same physical material
inspection described below using the cursor's read transaction.

The scan item object pointer and length refer to LMDB cursor memory. Callers
must copy the object key before calling `scan_next` again or closing the scan.
Cursor exhaustion returns `OCL_PINLIB_STATUS_DONE`. Because the cursor holds
an LMDB read transaction, long scans also hold an old read snapshot and may
delay free-page reuse until the scan is closed or exhausted.

## SQLite Material Virtual Table

The native Pinlib SQLite extension registers a read-only virtual table module:

```sql
CREATE VIRTUAL TABLE material USING ocl_pinlib_material('/path/to/disk.lmdb');
```

Callers may also omit the path argument and supply `lmdb_path` as a hidden
column constraint. The virtual table opens one read-only `ocl_pinlib_env` for
that path and keeps it until the virtual table is disconnected. If the path is
omitted at create time, the first constrained query binds the path; later
queries reuse it and may not switch the same virtual table to a different LMDB
environment.

The first inspection surface is `ocl_pinlib_material`, one row per published
pin/material object. It is a query/inspection view over Pinlib; it is not
shared row truth and does not let SQLite write LMDB material.

The object key is projected into semantic atoms:

```text
object  = scope ":" subject ":" payload [ ":" terms ]
scope   = key_part_1, usually "univ" or "corp"
subject = key_part_2, for example "img-..."
payload = key_part_3, for example "srgb"
terms   = key_part_4 and later atoms joined with ":"
```

`subject_prefix` is the part of `subject` before the first `-`, so
`img-2tgy...` has `subject_prefix = "img"`.

The table also exposes raw `key_part_1` through `key_part_6`, plus fixed pin
header facts:

```text
pin_header_version
pin_state, pin_state_name
pin_flags, pin_flags_hex
is_contiguous
aggregation
created_at_ms
updated_at_ms
expires_at_ms
byte_length
header_length
payload_length
chunk_count
source_object
source_offset
source_length
is_absent
pin_body_offset
pin_body_length
```

Material validation columns are populated from Pinlib material inspection:

```text
material_status, material_status_name
material_reason, material_reason_name
is_expired
head_length
payload_bytes_present
checked_chunk_count
problem_chunk_number
```

The implementation pushes exact constraints into Pinlib scans when they map to
an LMDB key prefix:

```sql
WHERE object = 'glob:img-a:rev-a:sq512:srgb'
-- exact inspect

WHERE scope = 'univ' AND subject = 'img-a'
-- prefix scan "univ:img-a:"

WHERE scope = 'glob' AND subject = 'img-a'
-- prefix scan "glob:img-a:" for locally published revision material

WHERE scope = 'univ' AND subject_prefix = 'img'
-- prefix scan "univ:img-"

WHERE scope = 'glob' AND subject = 'img-a' AND payload = 'sq512:srgb'
-- prefix scan "glob:img-a:" and SQLite filter over revision payload rows
```

Revision material keys such as `glob:img-a:rev-b:native` are ordinary material
objects. They use the same contiguous, span, or absent aggregation forms as
universal material. No native-pin binary format change is required for revision
views.

The source columns project aggregation facts already parsed during pin
inspection. They do not decode an object's MessagePack head. `source_object`
names span or linked backing, offsets and lengths describe span backing, and
`is_absent` is true for intentional absent aggregation.

These columns make joins such as `local_colordisk_entries` efficient. Queries
and views must still constrain exact objects or useful prefixes so the virtual
table can push scans into LMDB.

Other filters are evaluated by SQLite over rows returned by the pushed Pinlib
scan. The hidden `object_prefix` column can be supplied directly by low-level
inspection tools that already know the canonical prefix.

## Inspection Rules

The native C ABI exposes a read-only material inspection helper for one
canonical object key. Inspection is not recovery and does not write cleanup
state. It opens one LMDB read transaction and verifies:

```text
pins:<object> exists and decodes as NativePin
head DBI entry exists for <object>
len(head DBI value) == header_length
for contiguous aggregation:
  chnk:<object>:NNNNNN exists for each chunk
  each full chunk is 8388592 bytes
  last chunk has the derived remainder length
for span aggregation:
  PinBodyV1.aggregation decodes as span
  source_object pin exists in the same environment
  source_object is contiguous or absent
  offset + length fits inside the source object's payload_length
for absent aggregation:
  no chnk:<object>:NNNNNN values are required or referenced
```

The result separates physical completeness from lifecycle facts:

```text
material status = missing | complete | incomplete | corrupt
pin.state        = available | evicting | released | corrupt
is_expired       = derived from expires_at_ms only when the caller supplies now_ms
```

Prefix-only cursor scans may also return material status `unvalidated`.

A missing pin is not an inspection error. It returns `missing` with reason
`missing_pin`. A pin whose prefix cannot be decoded returns `corrupt` with
reason `invalid_pin`. Missing or mismatched `head` or `chnk` records return
`incomplete` with the first physical reason observed.
Missing, unreadable, expired, malformed, or too-short span targets also return
`incomplete` or `corrupt` according to the first physical reason observed. An
absent source pin, or an absent target pin, returns `incomplete` with reason
`source_absent`. That state is intentional non-residency and is not by itself a
GC candidate.

## Material Range Read ABI

The native C ABI exposes a committed material range read helper:

```text
ocl_pinlib_read_material_range_v1(env, options, result)
```

The caller supplies:

```text
object
offset
out pointer
out length
now_ms, optional expiry-evaluation time
```

The helper treats the stored material as one logical byte stream:

```text
head DBI value bytes followed by payload bytes
```

It decodes and checks `pins:<object>`, checks that the object's `head` DBI value exists
with the pinned header length, and copies at most `out length` bytes into the
caller buffer. For contiguous aggregation it reads only chunks intersecting the
requested range; it does not scan every chunk before serving a small window. For
span aggregation it reads the intersecting byte window from the source object's
payload byte stream. For linked aggregation it reads the intersecting byte
window from the source object's complete payload byte stream. For absent
aggregation, reads wholly inside the target head may succeed, while any read
that needs payload bytes returns incomplete with reason `source_absent`.

The public read boundary is identical for complete contiguous, span, and linked
material. A caller that asks for object bytes receives the target object's OCL
head followed by that object's payload bytes. Callers use the inspection/read
`aggregation` and material status/reason fields to detect absent non-residency.

A zero-length output buffer is allowed. It copies no bytes and returns the pin,
logical byte length, header length, payload length, aggregation fields, and done
state. Callers can use this as cheap read-info before choosing a reusable buffer
size.

The helper returns `OCL_PINLIB_STATUS_OK` only for readable published
material. Missing pins, expired pins, non-available pin states, missing
sidecars, or mismatched sidecar lengths return status codes and error messages
rather than partially succeeding. Callers that want diagnostic rows for bad
material should use inspection, scans, or summary instead.

## Material Delete ABI

The native C ABI exposes a material delete helper for published material. The
helper re-reads `pins:<object>` when present so it can derive current
aggregation facts and remove the target object's outgoing `rvrs` dependency
edge for `span` and `linked` pins. It does not take `pins:lock:<object>`.

Options include:

```text
object key bytes
aggregation value, optional caller diagnostic/fact
chunk_count, for contiguous aggregation
flags
```

Delete requires:

```text
if pins:<object> exists:
  decoded pin aggregation facts determine deleted sidecars and rvrs cleanup
else:
  caller is_contiguous/chunk_count facts determine idempotent sidecar cleanup
```

Zero-chunk material is valid for a zero-length canonical payload.

The delete helper performs one LMDB write transaction. In implementation order
it deletes the target object's own availability evidence:

```text
pins:<object>
head DBI entry for <object>
for contiguous aggregation:
  chnk:<object>:000000 .. chnk:<object>:NNNNNN
for span or linked aggregation:
  no source object bytes are deleted
for absent aggregation:
  no payload bytes are deleted
```

The transaction commit is the publication boundary for the deletion: either all
of those deletes become visible together, or none do. Existing LMDB readers keep
their old read snapshot until their read transaction closes.

Missing keys are treated as idempotent no-ops. Sidecars outside the caller's
aggregation facts, such as stale tail chunks left by a previous interrupted
write, are not scanned by material delete. They remain orphan evidence for the
GC planner and executor.

Deleting a source object that is referenced by any live `span` or `linked`
aggregation must fail unless the caller first replaces or deletes every
dependent target pin. Pinlib must not make dependent material unreadable by
deleting the source material it ranges into or links to.

### Material Closure Delete ABI

Pinlib also exposes an explicit material closure delete helper for callers that
intend to remove a source object and all proven dependants. This is not a
replacement API: it does not rewrite dependants, republish pins, or install a
new source object. Replacement that needs dependent rewrites still requires a
single Pinlib-owned replacement operation or a durable caller journal.

Options include:

```text
object key bytes
now_ms
max_object_count
flags
```

`max_object_count` is required and bounds the number of objects Pinlib may visit
before mutating state. Version 1 defines no flags; callers must pass `flags = 0`.

Closure delete performs one LMDB write transaction. Before the first delete, it
walks the target object's `rvrs` dependant graph, validates each indexed target
against the authoritative target pin aggregation body, prunes proven stale
`rvrs` entries, enforces the PIN1 span/linked depth rules, detects cycles
defensively, and aborts if the closure exceeds `max_object_count`.

Malformed indexed targets fail closed. A malformed target reached through
`rvrs` is not treated as absent or stale because Pinlib cannot safely prove the
dependent relationship false.

If validation succeeds, Pinlib deletes dependants before their sources. For
each deleted object it removes the object's own `pins`, `head`, and canonical
contiguous `chnk` records as applicable, removes the object's incoming reverse
dependency edge, and removes all outgoing `rvrs` entries keyed by that object.
The transaction commit is the boundary: all closure deletions and stale-edge
pruning become visible together, or none do.

The closure delete result reports:

```text
visited_object_count
deleted_object_count
stale_ref_count
deleted_pin
deleted_head
deleted_chunk_count
deleted_pin_value_bytes
deleted_head_bytes
deleted_payload_bytes
deleted_value_bytes
```

### Linked Dependant Relink ABI

Pinlib exposes a narrow replacement helper for compatible `linked` dependants
when a source object is replaced by another already-published source object.
This is not a general material replacement API: it does not publish the
replacement source, rewrite `span` offsets, synthesize missing objects, or
change dependent target payload shape.

Options include:

```text
source object key bytes
replacement source object key bytes
optional target prefix bytes
now_ms
pin_updated_at_ms
max_target_count
flags
```

`max_target_count` is required and bounds the number of reverse-index targets
Pinlib may visit before mutating state. Version 1 defines no flags; callers
must pass `flags = 0`.

The replacement source pin must already exist, be available at `now_ms`, and
must not itself be `linked`. The helper scans `rvrs:<source>` and validates
each indexed target against the authoritative target pin body before any
mutation. Proven stale `rvrs` entries are pruned. Malformed targets, active
target locks, dependency cycles, span dependants, and linked targets whose
payload length is incompatible with the replacement source fail closed.

If validation succeeds, Pinlib performs one LMDB write transaction that:

```text
adds rvrs:<replacement_source> -> <target>
rewrites each linked target pin to reference <replacement_source>
deletes the old rvrs:<source> -> <target> entries
prunes proven stale rvrs:<source> entries
```

The transaction commit is the boundary: all linked dependant rewrites and
reverse-index updates become visible together, or none do. The result reports
visited reverse references, stale references pruned, relinked targets, and
incompatible targets detected before mutation.

## Single-Shot Material Commit ABI

The native C ABI still exposes the compatibility-named
`ocl_pinlib_commit_blob_material_v1` helper. Despite that branch-era name, the
helper now publishes canonical contiguous aggregation. It is intentionally narrower
than the streaming material writer because the caller must provide the payload
bytes up front.

Options include:

```text
object key bytes
head bytes, possibly empty
payload bytes, possibly empty
lock_id bytes
now_ms
pin_created_at_ms
pin_updated_at_ms
pin_expires_at_ms, 0 means never
lock_expires_at_ms
flags = 0
```

The writer stores a Pinlib-authored `PinBodyV1` body. ABI v2 emits the minimum
empty MessagePack map body until typed Pinlib-owned body inputs are added.

The helper is create-only. If `pins:<object>` already exists, it returns
`already_exists` and does not replace the published pin. A later API may add an
explicit replacement mode; this one does not.

The commit uses two LMDB write transactions:

```text
transaction 1
  open/create pins
  reject if pins:<object> exists
  reject if pins:lock:<object> exists and is active
  reject if pins:lock:<object> exists but is malformed
  replace pins:lock:<object> only if the existing lock is expired
  write pins:lock:<object> = NativeLock(lock_id, now_ms, lock_expires_at_ms)
  commit

transaction 2
  open/create pins, head, chnk
  verify pins:lock:<object> still decodes and contains lock_id
  reject if the lock is missing, changed, malformed, or expired
  reject if pins:<object> exists
  write head DBI entry for <object>
  write chnk:<object>:NNNNNN
  write pins:<object> = NativePin(state=available, contiguous aggregation)
  delete pins:lock:<object>
  commit
```

The first transaction makes the per-object claim visible to cooperating writers.
The second transaction publishes all material evidence and removes the lock
atomically. Ordinary complete-material readers still treat `pins:<object>` as
the availability gate; unpinned `head` or `chnk` evidence is not material
availability.

If a process stops after transaction 1, the durable result is a stale
`pins:lock:<object>` record and no published pin. Later writers may replace the
lock only after `expires_at_ms`. If transaction 2 fails before commit, LMDB
rolls back the attempted head/chunk/pin writes; the previously acquired lock may
remain for stale-lock planning.

The helper returns a result containing:

```text
byte_length
header_length
payload_length
pin_value_length
replaced_expired_lock
```

## Streaming Material Write ABI

The preferred native write path is the material write handle. The caller never
supplies `payload_length`, `byte_length`, aggregation, or `chunk_count`. Those are
post-write, post-pin facts discovered by native Pinlib and returned from finish.

Begin options include:

```text
object key bytes
head bytes, possibly empty
lock_id bytes
now_ms
pin_created_at_ms
pin_updated_at_ms
pin_expires_at_ms, 0 means never
lock_expires_at_ms
flags = 0
```

The eventual pin body is constructed by Pinlib, not supplied by the caller. ABI
v2 emits the minimum empty MessagePack map body.

Begin uses one LMDB write transaction:

```text
open/create pins, head, chnk
reject if pins:<object> exists
reject if pins:lock:<object> exists and is active
reject if pins:lock:<object> exists but is malformed
replace pins:lock:<object> only if the existing lock is expired
write pins:lock:<object> = NativeLock(lock_id, now_ms, lock_expires_at_ms)
write head DBI entry for <object>
commit
```

The caller then sends arbitrary-sized byte buffers. Native Pinlib writes full
chunks to `chnk:<object>:NNNNNN` as they accumulate and keeps at most one final
partial chunk in memory until finish.

Finish uses one LMDB write transaction. It writes any final partial chunk,
verifies the head and chunk sidecars, writes the available pin with chunked
facts, deletes the lock, and commits.

The final pin is the only material availability marker. A stopped process may
leave `pins:lock`, `head`, and some `chnk` sidecars without a pin. Readers
must treat that as unavailable material; recovery removes expired/invalid locks
and then GCs unpinned sidecars.

Abort removes only the writer's own `pins:lock:<object>` if it still contains
the same `lock_id`. It does not delete `head` or `chnk` sidecars.

## Chunked Write Handle ABI

The native C ABI also exposes a lower-level chunked write handle for tests and
explicit chunk-layout tooling. Unlike the streaming material writer, this API
requires the caller to provide `payload_length` at begin. Ordinary app/runtime
callers should not use it when the source length is unknown.

Begin options include:

```text
object key bytes
head bytes, possibly empty
payload_length
lock_id bytes
now_ms
pin_created_at_ms
pin_updated_at_ms
pin_expires_at_ms, 0 means never
lock_expires_at_ms
flags = 0
```

The eventual pin body is constructed by Pinlib, not supplied by the caller. ABI
v2 emits the minimum empty MessagePack map body.

Begin computes:

```text
chunk_count = ceil(payload_length / 8388592)
byte_length = len(head) + payload_length
```

The begin call uses one LMDB write transaction:

```text
open/create pins, head
reject if pins:<object> exists
reject if pins:lock:<object> exists and is active
reject if pins:lock:<object> exists but is malformed
replace pins:lock:<object> only if the existing lock is expired
write pins:lock:<object> = NativeLock(lock_id, now_ms, lock_expires_at_ms)
write head DBI entry for <object>
commit
```

Each chunk call writes exactly one canonical chunk key:

```text
open/create pins, chnk
verify pins:lock:<object> still decodes, is unexpired, and contains lock_id
reject if pins:<object> exists
write chnk:<object>:NNNNNN
commit
```

Chunk keys are not write-id scoped. Logical chunk addresses render as the
canonical object name followed by a colon and a zero-padded decimal chunk
number, for example:

```text
chnk:<object>:000000
chnk:<object>:000001
```

The physical `chnk` DBI key is `lmdb_key(<object>)\0NNNNNN`.

The per-object `pins:lock` record is what prevents cooperating writers from
overwriting the same canonical sidecar keys concurrently. LMDB copy-on-write
provides transaction atomicity; the write protocol must not create alternate
chunk namespaces to simulate isolation.

Chunk writes may arrive in any order, but each supplied chunk must match its
derived length. Every full chunk before the last is exactly 8388592 bytes; the
last chunk is the remaining payload bytes.

Finish uses one LMDB write transaction:

```text
open/create pins, head, chnk
verify pins:lock:<object> still decodes, is unexpired, and contains lock_id
reject if pins:<object> exists
verify head DBI entry exists for <object> and len(head DBI value) == header_length
verify every chnk:<object>:NNNNNN exists with its derived length
write pins:<object> = NativePin(state=available, contiguous aggregation)
delete pins:lock:<object>
commit
```

If any expected sidecar is missing or length-mismatched, finish returns
`incomplete` and does not publish the pin. The caller may still write missing
chunks while the lock is valid, or call abort.

Abort uses one LMDB write transaction and deletes only
`pins:lock:<object>` when that lock still decodes and contains the handle's
`lock_id`. It does not delete `head` or `chnk` sidecars. Those records are
left as ordinary unpinned evidence for stale-lock and GC tooling.

Closing the C handle releases only process memory. It does not implicitly abort
or touch LMDB state.

If a process stops after begin or after one or more chunk transactions, LMDB
keeps the committed lock, head, and chunks. Ordinary readers still see no
available material because `pins:<object>` is missing. Later recovery can remove
an expired or invalid lock through stale-lock cleanup, then collect unpinned
sidecars through GC.

## Span Publish ABI

Native Pinlib must also expose a write path that publishes one exact material
object whose payload bytes are stored as one range inside another committed
material object's payload byte stream. This path is for storage aggregation, not
for image interpretation.

Options include:

```text
object key bytes
head bytes, possibly empty
source_object key bytes
source_offset
source_length
lock_id bytes
now_ms
pin_created_at_ms
pin_updated_at_ms
pin_expires_at_ms, 0 means never
lock_expires_at_ms
flags = 0
```

The source object must already have a published pin in the same LMDB
environment. Reference residency uses an `absent` bytenode source pin. A span
source must be contiguous or absent. `source_offset + source_length` must fit
inside the source object's payload length. The range is in source payload bytes,
not source logical bytes including its own `head`.

Publish uses one LMDB write transaction. In implementation order it:

```text
  acquire pins:lock:<object>
  write head DBI entry for <object>
  verify pins:lock:<object> still contains lock_id and is unexpired
  verify pins:<object> still does not exist
  verify source_object is still readable and the range still fits
  write rvrs:<source_object> += <object>
  write pins:<object> = NativePin(state=available, span aggregation)
  delete pins:lock:<object>
  commit
```

The transaction commit is the publication boundary. Unlike streamed contiguous
writes, single-call span publication does not leave a durable provisional lock
or head between API calls.

No `chnk:<object>:NNNNNN` records are written for the target object. The target
object's logical `byte_length` is:

```text
byte_length = len(head DBI value) + source_length
```

Replacing one aggregation with another requires `OCL_PINLIB_WRITE_OVERWRITE`.
If the object is referenced by live `rvrs` dependents, Pinlib permits the
replacement only when every dependent remains structurally valid under the new
aggregation and payload length. Otherwise the overwrite returns
`referenced`. The replacement publication point is always the new
`pins:<object>` value. The old contiguous image stream, if any, becomes a GC
candidate only after no published pin references it.

Consumers must not emulate a cross-object dependent rewrite by deleting
dependants, replacing a source, and republishing dependants through separate
Pinlib calls. A replacement that requires changing live dependant pins needs a
single Pinlib transaction/API or a durable journal with reconciliation.

## Linked Publish ABI

Native Pinlib must also expose a write path that publishes one exact material
object whose payload bytes are the complete payload byte stream of another
committed material object. This path is for whole-payload storage aggregation.
It is not an unrestricted alias layer: the target has its own head, the source
supplies only payload bytes, and linked resolution is bounded by the PIN1
dependency-depth rules.

Options include:

```text
object key bytes
head bytes, possibly empty
source_object key bytes
lock_id bytes
now_ms
pin_created_at_ms
pin_updated_at_ms
pin_expires_at_ms, 0 means never
lock_expires_at_ms
flags = 0
```

The source object must already have a published pin in the same LMDB
environment. A linked source may be contiguous, span, or absent when the
PIN1 depth rule allows it: the source itself must not be linked, and if the
source is a span then that span's source must not be the linked target object.
The target object's logical `byte_length` is:

```text
byte_length = len(head DBI value) + source_payload_length
```

The linked body shape is:

```text
aggregation: "linked"
linked.source_object: <object>
```

Publish follows the same one-transaction discipline as span publication. The
write transaction verifies the source pin, PIN1 depth rule, cycle exclusion,
and target head, then writes `rvrs:<source_object> += <object>`, publishes
`pins:<object>` with linked aggregation, deletes `pins:lock:<object>`, and
commits. No `chnk:<object>:NNNNNN` records are written for the target object.

## Absent Publish ABI

Native Pinlib also exposes a write path that publishes one exact material object
whose identity, head, and payload length are known, but whose payload bytes are
intentionally not resident in the opened material store. This is the reference
residency form used by higher layers before exact bytenode bytes are committed.

Options include:

```text
object key bytes
head bytes, possibly empty
payload_length
lock_id bytes
now_ms
pin_created_at_ms
pin_updated_at_ms
pin_expires_at_ms, 0 means never
lock_expires_at_ms
flags = 0
```

Publish uses the same per-object lock discipline as other writers. It writes
the object's `head` DBI entry, then publishes `pins:<object>` with absent aggregation and
`chunk_count = 0`, then removes `pins:lock:<object>`. It writes no
`chnk:<object>:NNNNNN` records.

Absent material inspects as `incomplete` with reason `source_absent`. That
inspection result is intentional non-residency, not an interrupted write, and GC
must not delete the pin merely because of that reason. A span target may
reference an absent source object when its range fits inside the absent source's
declared payload length; that target also inspects as `source_absent` until the
source bytes are made resident.

## Stale Lock Planning ABI

The native C ABI exposes a dry-run stale-lock planner over logical
`pins:lock`. The planner returns only candidate locks; it never deletes, steals,
replaces, or repairs LMDB state.

Version 1 uses one LMDB read transaction for the whole plan. Options include:

```text
prefix bytes, optional
now_ms, required expiry-evaluation time
flags = 0
```

`now_ms` is required because stale-lock planning is an expiry decision, not a
general lock listing surface.

Version 1 candidate reasons are:

```text
expired
invalid_lock
```

Active valid locks are omitted. A malformed lock value, including bad magic,
unsupported shape, invalid timestamps, non-zero flags, or a too-short lock id,
is returned as `invalid_lock` so recovery tooling can remove the blocking
record deliberately.

Each plan item reports:

```text
object key
reason
lock facts, when the value decoded
delete_lock = 1
target_value_length
```

The item object pointer and decoded `lock_id` pointer refer to LMDB cursor
memory. Callers must copy those bytes before calling `lock_plan_next` again or
closing the plan.

## Stale Lock Cleanup ABI

The native C ABI exposes one-item stale-lock cleanup over logical `pins:lock`.
Cleanup is separate from planning: a planner row is only a read-snapshot
observation, while cleanup re-reads the current lock value in its own LMDB write
transaction.

Options include:

```text
object key bytes
now_ms, required expiry-evaluation time
flags = 0
```

Cleanup opens `pins`, reads logical `pins:lock:<object>`, and then:

```text
missing DBI or missing key
  no-op, return ok

valid active lock
  no-op, return ok

valid expired lock
  delete pins:lock:<object>
  return reason = expired

malformed or unsupported lock value
  delete pins:lock:<object>
  return reason = invalid_lock
```

The result reports:

```text
deleted_lock
reason
target_value_length
```

`deleted_lock = 0` is an idempotent no-op, not an error. This is intentional:
recovery loops may race with other recovery loops or writers. A lock that
changed from expired to active between planning and cleanup must not be deleted.

## GC Planning ABI

The native C ABI exposes a dry-run GC planner. The planner returns only
candidates; it never deletes or repairs LMDB state. Version 1 uses one LMDB
read transaction for the whole plan so published-pin candidates and sidecar
orphans are found from a single consistent snapshot.

Version 1 candidate reasons are:

```text
expired
released
corrupt
invalid_pin
incomplete
orphan_head
orphan_chunk
```

Reason precedence is:

```text
invalid pin prefix
corrupt pin state
released pin state
incomplete physical material
expired
```

`evicting` pins are not GC candidates in version 1.

After the planner exhausts published `pins` candidates, it scans logical
sidecar families in this order:

```text
head
chnk
```

For `head`, the sidecar key is the object key. The physical key is
`lmdb_key(<object>)` in the `head` DBI. For `chnk`, the sidecar key is
the full chunk key, and the object key is parsed from the prefix before the
final physical `\0<chunk-number>` suffix. If a chunk key cannot be parsed, the
planner reports it as an orphan chunk and uses the full key as the object key
fallback.

For `chnk`, pin presence alone is not enough to prove that a chunk is live. The
planner decodes `pins:<object>` and treats `chnk:<object>:NNNNNN` as referenced
only when the pin is contiguous and `NNNNNN < chunk_count`. A span target
does not reference `chnk:<target>:NNNNNN` keys because it owns no target chunks.
An absent target also owns no target chunks. A span target references the source
object named in its aggregation body. A linked target references the source
object named in its aggregation body. The source object's own pin then protects
that source object's own chunks. This lets a shorter replacement leave stale
tail chunks visible to GC without inventing write-id chunk namespaces.

The planner must not report a source object pin as a GC candidate if `rvrs`
contains a live valid dependant for that source, unless the source pin is
already corrupt or invalid in a way that makes the dependent object unreadable.
Normal source-delete planning must be proportional to the source's dependant
count, not total pin count. Stale reverse entries are repaired only by write
operations such as material delete or GC execution.

If an otherwise orphan sidecar has an active valid `pins:lock:<object>` in the
same read snapshot, the planner omits that sidecar. Active locks represent an
in-progress writer. Expired locks, missing locks, and malformed locks do not
block orphan reporting.

Each plan item reports:

```text
object key
target key
reason
target = pin | head | chnk
material inspection result
delete_pin
delete_head
delete_chunk_count
planned_byte_length
planned_payload_length
target_value_length
```

For decoded pins, `delete_head` and `delete_chunk_count` are the expected delete
shape derived from pin facts. They are not proof that each sidecar key currently
exists. For invalid pin prefixes, the planner does not invent sidecar deletes;
it plans only the `pins:<object>` delete.

Orphan sidecar records are reported individually. For example, two orphan
`chnk:<object>:NNNNNN` records yield two plan items, each with
`delete_chunk_count = 1`.

## GC Execution ABI

The native C ABI exposes one-item GC execution. It is designed to consume copied
facts from a GC plan row, but it does not trust the old read snapshot. Execution
re-opens current LMDB state in one write transaction and revalidates the
requested target before deleting anything.

Options include:

```text
object key bytes
target key bytes, required for sidecar targets
reason
target = pin | head | chnk
now_ms, optional expiry-evaluation time
flags = 0
```

The requested reason must match the target:

```text
pin  -> expired | released | corrupt | invalid_pin | incomplete
head -> orphan_head
chnk -> orphan_chunk
```

For `target = pin`, execution re-reads `pins:<object>`, inspects material in
the same write transaction, recomputes the current GC reason, and deletes only
when the current reason still equals the requested reason. Decoded pins delete
their expected sidecar shape atomically with the pin:

```text
contiguous pin
  delete head DBI entry for <object>, every chnk:<object>:NNNNNN referenced by chunk_count,
  pins:<object>

span pin
  delete rvrs edge for span.source_object -> <object>,
  delete head DBI entry for <object>, pins:<object>

linked pin
  delete rvrs edge for linked.source_object -> <object>,
  delete head DBI entry for <object>, pins:<object>

absent pin
  delete head DBI entry for <object>, pins:<object>

invalid pin prefix
  delete pins:<object> only
```

Execution must skip deletion of a source object whose current published pin is
referenced by any other current published span or linked aggregation. Deleting a
dependent target never deletes its source object.
Before deciding that a source is referenced, execution validates each duplicate
`rvrs` target entry for that source. Entries whose target pin is missing,
non-dependent, or names a different source are stale and may be removed in the
same write transaction before retrying the dependency decision. A malformed
target pin fails closed and prevents deletion.

### Reverse Index Audit

Pinlib exposes a read-only `rvrs` audit cursor. The audit derives all valid
published `span` and `linked` dependencies from `pins`, compares them with the
physical `rvrs` entries, and reports drift or damaged dependency shapes without
mutating the environment.

The optional audit prefix filters by source object prefix, using canonical
object text before LMDB key encoding. Reported rows use canonical object text
for both pin-derived and indexed objects and include the inspected target and
source material facts available at audit time.

The audit reports:

```text
missing_ref      target pin names a source, but rvrs lacks source -> target
stale_ref        rvrs names a missing or no-longer-dependent target
wrong_source     rvrs source differs from the target pin's source_object
malformed_ref    rvrs entry or dependent target body is not decodable
dangling_source  target names a source pin that is missing
invalid_span     target span range is outside its source payload
cycle            target directly or indirectly references itself
depth_violation  dependency shape exceeds the permitted span/linked depth
```

Audit output is diagnostic. It must not be treated as a readiness marker, and
normal correctness must continue to come from required `rvrs` initialization
and atomic Pinlib mutation.

### Reverse Index Rebuild

Pinlib exposes an explicit `rvrs` rebuild operation. Rebuild is a maintenance
operation, not part of normal environment admission. It runs in one LMDB write
transaction:

```text
scan pins
decode every live published span/linked target pin
clear rvrs
insert rvrs:<source_object> += <target_object> for each decoded dependency
commit
```

If rebuild encounters an undecodable pin or dependency body while scanning
published pins, it aborts the transaction and returns `invalid_pin`. The prior
`rvrs` contents remain intact. Rebuild may change only `rvrs`; it must not
reconstruct, delete, or alter pins, heads, chunks, offsets, lengths, or material
bytes.

The rebuild result reports:

```text
scanned_pin_count
skipped_pin_count
dependency_pin_count
inserted_ref_count
deleted_ref_count
malformed_pin_count
```

For orphan sidecar targets, execution rechecks the current orphan condition. A
`chnk` sidecar is deletable only when its chunk key is malformed or the decoded
current pin does not reference that chunk number. If an active valid
`pins:lock:<object>` protects the sidecar in the write transaction, execution
skips it.

The result reports:

```text
applied
skipped
reason
target
deleted_pin
deleted_head
deleted_chunk_count
deleted_value_bytes
deleted_byte_length
deleted_payload_length
```

`skipped = 1` is an idempotent no-op. It covers missing targets, changed plan
facts, active locks, and already-cleaned records.

## Material Summary ABI

The native C ABI exposes a read-only material-store summary helper. It is an
aggregate inspection surface for dashboards, command-line diagnostics, and
pre-GC accounting. It never deletes or repairs LMDB state.

Version 1 uses one LMDB read transaction for the whole summary. Published pins
and sidecar records are therefore counted from a single consistent snapshot.
Options include:

```text
prefix bytes, optional
now_ms, optional expiry-evaluation time
flags = 0
```

The summary scans logical `pins`, then `head`, and `chnk`, using the same
prefix rule and orphan detection as the GC planner. Pins are physically
validated against sidecars using cached DBI handles within the same read
transaction.

The result includes:

```text
pin_count
decoded_pin_count
invalid_pin_count
pin_value_bytes
pin_state_counts[state]
material_status_counts[status]
material_reason_counts[reason]
gc_candidate_count
gc_reason_counts[reason]
logical_bytes
header_bytes
payload_bytes
contiguous_pin_count
contiguous_payload_bytes
planned_chunk_count
span_pin_count
span_payload_bytes
span_dependency_count
sidecar_head_count
sidecar_head_bytes
sidecar_chunk_count
sidecar_chunk_bytes
orphan_head_count
orphan_head_bytes
orphan_chunk_count
orphan_chunk_bytes
```

`logical_bytes`, `header_bytes`, `payload_bytes`, aggregation counts, and planned
chunk counts come from decoded pin facts. They describe what published pins say
should exist, including released, expired, and incomplete material. Invalid pin
prefixes do not contribute to those logical byte totals because their aggregation
facts are not trusted.

`span_pin_count`, `span_payload_bytes`, and
`span_dependency_count` are derived from decoded PinBodyV1 aggregation
records. They summarize aggregation dependencies; they are not duplicated residency
truth.

Sidecar counts and sidecar byte totals come from actual logical `head` and
`chnk` records. Orphan counts and orphan bytes are subsets of those sidecar
totals where no canonical published pin references the sidecar and no active
valid object lock protects it. Malformed chunk keys are counted as orphan chunks
and use the full chunk key as their object fallback, matching the GC planner.

`gc_candidate_count` and `gc_reason_counts` use the same classifier as the GC
planner:

```text
expired
released
corrupt
invalid_pin
incomplete
orphan_head
orphan_chunk
```

The count arrays are indexed by the public C enum values for pin state,
material status, material reason, and GC reason. Callers must use the public
`*_COUNT` constants as the array bounds for the ABI version they compiled
against.

## Authority

The authoritative LMDB material evidence is:

```text
pins:<object>
head DBI entry for <object>
chnk:<object>:NNNNNN
```

The pin prefix owns lifecycle and logical length. The pin prefix plus
PinBodyV1 aggregation record own physical payload aggregation facts.
`head` owns content-header facts. Only Pinlib may populate the pin body,
and it may repeat content-header facts only as derived inspection fields.

The authoritative native write-control evidence is:

```text
pins:lock:<object>
```

The lock value owns only the per-object write claim and its expiry/fencing
facts. It is not material availability evidence.

## Chunk Policy

Version 1 uses:

```text
chunk size = 8388592
```

Native writers publish contiguous pins for resident target payload material. Small
non-empty payloads are single `chnk` values with their actual byte length. Large
payloads use full 8388592-byte chunks plus a final actual-length tail. Empty
payloads use contiguous aggregation with `chunk_count = 0`.

Span aggregation does not mean the data stopped being chunk-stored.
It means the target object resolves its payload bytes from one contiguous range
inside another committed object's payload byte stream instead of creating another
target-specific chunk family. It is the ordinary native residency form for
image material whose bytes already exist inside a retained source bytenode.
