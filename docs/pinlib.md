---
date: 2026-08-11
status: accepted
basis: 0030
implementation: partial
amended: 2026-08-30
---

# Pinlib Specification

Pinlib is OCL's common native library for committed material storage.

It gives runtimes a shared way to open material stores, commit named material
objects, write pins, inspect existing material evidence, stream ranged bytes,
and garbage-collect managed local material state. It is used by local daemons,
native runtimes, codec tools, diagnostic CLI commands, cloud workers, and future
desktop editor flows.

Pinlib is not shared row truth. It does not decide corpus membership, space
visibility, source-byte residency, render policy, color conversion, descriptor
algorithms, network authorization, or whether a material object should exist.

## Core Model

The core model is:

```text
object
  canonical material object id, such as
  glob:img-2tgyHNggkQqHVmnEG:rev-3sB2:sq512:srgb

environment
  opened material backend such as disk.lmdb or live.lmdb

pin
  lifecycle/control record for one committed material object

commit
  operation that admits bytes for one exact material object and publishes its pin

read
  caller-buffered byte access by object and range

inspect
  evidence lookup over pins, headers, aggregation, byte length, and lifecycle

GC
  maintenance that removes expired, abandoned, corrupt, or orphan managed state
```

Consumers use Pinlib through these primitives. They do not create parallel pin
formats, unmanaged LMDB conventions, or backend-specific commit rules for the
same managed material. Temporary byte spill and passthrough live in the spool
and extraction layers before Pinlib is asked to commit a named object.

## Authority Boundary

Pinlib owns:

- managed LMDB material-store commits;
- native material-store environment open/close;
- committed material pins and aggregation facts;
- material locks used by the write cycle;
- contiguous, span, linked, and absent payload aggregation;
- caller-buffered material range reads;
- material evidence inspection;
- material evidence scan cursors and summaries;
- material garbage collection.

Pinlib does not own:

- shared row admission;
- preservation policy;
- node authorization;
- runtime computation;
- payload-family interpretation beyond declared validation;
- UI material policy;
- render recipes;
- source metadata truth;
- temporary spool lifetime outside active commits.

Focusd owns product orchestration and local material routing. Colordisk owns
source/image material semantics and image/file ingress or egress over Pinlib.
Future Photon render work may read and write through the same storage boundary.
Future indexing runtimes own their runtime state. Pinlib owns committed local
material storage and the ABI boundary they share.

## Object Identity

Pinlib uses canonical material object ids. Universal ids already carry a class
prefix and must not be wrapped in a redundant namespace segment:

```text
good: glob:img-2tgyHNggkQqHVmnEG:rev-3sB2:sq512:srgb
bad:  glob:img:img-2tgyHNggkQqHVmnEG:rev-3sB2:sq512:srgb
```

Image revision material uses `glob:<imgnode>:<revision>:` identity. The
`glob:` prefix is ordinary exact material object identity. It does not introduce
a SQL fallback resolver. Revision objects that supply their own head while using
the complete payload of a universal image object use Pinlib `linked`
aggregation.

Corpus-scoped runtime/index material may use `corp:<corpus-id>:` identity.
Vector/index material does not use a separate `vect` or `indx` top-level
namespace.

Examples:

```text
glob:img-2tgyHNggkQqHVmnEG:rev-3sB2:sq512:srgb
univ:img-2tgyHNggkQqHVmnEG:native
univ:img-2tgyHNggkQqHVmnEG:sq2048:adobe-rgb
glob:img-2tgyHNggkQqHVmnEG:rev-3sB2:native
glob:img-2tgyHNggkQqHVmnEG:rev-3sB2:sq512:srgb
univ:img-2tgyHNggkQqHVmnEG:pixelspace@v1:romm@linear:f16:native
corp:corp-E5F0C6920E2B7ADA:index:hnsw@v1
corp:corp-E5F0C6920E2B7ADA:model:codebook@v1
```

Backend addresses, LMDB named database names, filesystem paths, and object
storage keys are not material identity.

## Managed LMDB Environments

Pinlib's canonical local LMDB material environment roles are:

```text
disk.lmdb
  durable local disk material

live.lmdb
  temporary machine-local material, normally under /tmp or a checkout tmp path
```

Both environment roles are opened and operated by native C++ Pinlib. The
canonical native DBI layout and ABI facts are specified by
[Native pin format](native-pin-format.md).
The environment name expresses lifecycle and locality, not payload semantics.
Payload byte storage is declared by material headers and payload-family facts:
durable `disk.lmdb` material may use compact encodings, while `live.lmdb`
material may use raw or lightly packed bytes for throughput.

## Temporary Byte Work

Pinlib does not expose sinks. Producers, receivers, decoders, and transcoders
use a disk-backed spool when a byte stream may exceed the configured memory
buffer. Spool state is local scratch. It is not material availability, is not a
pin, and is not a public CLI surface.

When product policy has chosen the exact object identity, the caller asks
Pinlib to commit that object into the opened material backend. Pinlib may buffer
internally until it knows the payload aggregation facts needed for the pin, but
the temporary work area remains outside the Pinlib data model.

## Backend Kinds

Accepted backend families:

```text
lmdb
object
```

`lmdb` is the canonical local Pinlib material store. Its physical layout is
defined by [Native pin format](native-pin-format.md).

`object` is future managed object storage such as R2-compatible storage. Cloud
wrappers should expose Pinlib-shaped material operations, but object-store
metadata views are not the local LMDB pin format.

## LMDB Stores

Every Pinlib-managed LMDB environment uses the same physical DBIs:

```text
pins
head
chnk
rvrs
```

The environment path, such as `disk.lmdb` for durable local disk material or
`live.lmdb` for temporary machine-local material, determines policy and
longevity. Those physical DBIs do not change within PIN1.

Specs use colon-rendered logical address notation for object names and exposed
pin/chunk evidence. Pinlib stores committed pins at logical `pins:<object>`,
object locks at logical `pins:lock:<object>`, OCL heads in the `head` DBI
keyed directly by the object key, and canonical chunked payload bytes at
logical `chnk:<object>:NNNNNN`. Reverse dependency entries live in the physical
`rvrs` DBI as `lmdb_key(source_object) -> lmdb_key(target_object)` duplicate
values for every published `span` or `linked` target.

Those logical address families map onto the physical DBIs defined by
[Native pin format](native-pin-format.md). Callers ask for canonical material
objects; Pinlib resolves lifecycle, byte length, and payload aggregation through
the committed `pins:<object>` record. The object's `head` DBI value supplies only the
object's own header bytes.

The LMDB layout is specified in [Native pin format](native-pin-format.md).

## Commit

Commit is one exact material object admitted to one opened backend:

```text
open material backend
caller supplies the exact material object
write header and payload bytes through Pinlib
validate object-specific invariants
publish the material pin last
```

Validation belongs to the requested object/material family. Version 1 validation
kinds are:

```text
bytenode-bytes
ocl-storage-blob
index-material
output
```

Pinlib may reject bytes that do not match the validation rule for the requested
object. Rejected temporary bytes remain the caller/spool layer's responsibility.

For managed LMDB stores, the commit and read-aggregation rules are those in
[Native pin format](native-pin-format.md). Fresh native v1 writers publish
canonical contiguous aggregation for target payload bytes stored under that
object, `span` aggregation for payload bytes that live as one range inside
another material object's payload stream, `linked` aggregation for payload bytes
that are the complete payload of another material object, and `absent`
aggregation for a known material object whose payload bytes are intentionally
not resident in the opened store.

Revision-view image objects use the same aggregation values. A revision that
owns materialized pixels remains contiguous or an intentionally exact span. A
revision without its own pixels normally uses `linked` aggregation to the
corresponding universal image material. The requested object's head supplies
revision interpretation; the linked source supplies the complete payload.

## Payload Placement

Pinlib aggregation is target-payload placement authority. OCL headers describe
the logical payload and provenance; they do not decide whether the target object
uses contiguous, span, linked, or absent aggregation. Persisted payload bytes
still live in the chunk store; a span or linked target does not create another
target chunk family for the same bytes. An absent target has a real pin and head
but no resident payload chunks.

Version 1 aggregation values are:

```text
contiguous
  target object payload bytes are stored at chnk:<object>:NNNNNN

span
  target object payload bytes resolve from one contiguous range in another
  material object's payload byte stream

linked
  target object payload bytes are the complete payload of another material
  object

absent
  target object payload bytes are known by identity and declared length but are
  intentionally not resident in this material store
```

The public read shape is identical:

```text
read object -> head DBI value bytes + payload bytes
```

For `contiguous`, reads resolve through the target object's chunk records. For
`span`, reads resolve through the source object's payload byte stream. Span
offsets do not include the source object's own OCL header bytes. For
`linked`, reads resolve through the complete source object's payload byte stream.
For `absent`, reads of the head are valid, while payload reads fail as
incomplete with reason `source_absent`.

Pinlib must protect aggregation dependencies. A source object referenced by a live
`span` or `linked` pin must not be deleted or GC'd until the dependent target
pin is deleted or replaced. Dependency lookup uses the Pinlib-owned `rvrs` DBI,
which is updated atomically with target pin publication, replacement, and
deletion.

## Inspection And Read Evidence

Pinlib may inspect one exact material object or a canonical object prefix.

Inspection can answer:

```text
does this object have an available pin?
where is the logical header stored?
where are payload bytes placed?
which source object and range are referenced, if range-backed?
what is the byte length?
what is the payload-family tail?
does it expire?
what optional diagnostic body fields are present?
is the aggregation missing, corrupt, expired, absent, or still writing?
```

The answer is storage evidence only. It does not decide whether a caller may
serve bytes, what library preservation policy should require, or whether a
runtime should produce replacement material.

Hot readers may use backend-native read mechanisms. For LMDB, readers use LMDB
read transactions over physical `pins`, `head`, `chnk`, and `rvrs` DBIs. Pinlib may
expose helper functions and read handles, but it must not force large values
through ordinary process memory or become a policy proxy for every data-plane
read.

## Notifications

Pinlib may announce managed material writes to a configured named FIFO.

Notifications are not truth. Readers verify the current state in the
material store before consuming bytes. The LMDB notification contract is
specified by [Native pin format](native-pin-format.md).

## Diagnostic CLI

The standalone `pinlib` developer CLI is a native material-store diagnostic
surface. It should not be the normal material write path and should not expose
temporary spool or write commands. Runtime writers call native Pinlib directly
through the C ABI after product policy has chosen the exact material object.

CLI command names mirror native Pinlib read/query operations:

```sh
pinlib inspect-material --lmdb /path/to/disk.lmdb \
  glob:img-2tgyHNggkQqHVmnEG:rev-3sB2:sq512:srgb \
  --json

pinlib scan-material --lmdb /path/to/disk.lmdb \
  --prefix univ:img-2tgyHNggkQqHVmnEG: \
  --json

pinlib summarize-material --lmdb /path/to/disk.lmdb \
  --prefix univ: \
  --json

pinlib read-material-range --lmdb /path/to/disk.lmdb \
  glob:img-2tgyHNggkQqHVmnEG:rev-3sB2:sq512:srgb \
  --output display.pin

pinlib read-material-head --lmdb /path/to/disk.lmdb \
  glob:img-2tgyHNggkQqHVmnEG:rev-3sB2:sq512:srgb \
  --output display.head

pinlib read-chunk --lmdb /path/to/disk.lmdb \
  glob:img-2tgyHNggkQqHVmnEG:rev-3sB2:sq512:srgb:000000 \
  --output display.chunk0
```

Read commands write bytes to stdout when `--output` is omitted. Query JSON
projects material rows close to the SQLite virtual-table surface: object key
parts, subject, subject prefix, payload, terms, pin header facts, material
status/reason, byte counts, source aggregation facts, absence, and chunk facts.

## Garbage Collection

Pinlib exposes mechanical GC planning and execution primitives. Retention policy belongs to ColorDisk and its callers.

Pinlib GC reads committed material pins, object locks, header values, and pin
aggregation facts.
It removes only managed state whose lifecycle permits removal.

GC may remove:

- unpinned head values and chunks left by cancelled or failed in-progress writes
  after their grace period;
- orphan payload chunks without a matching available pin and header value;
- corrupt material payloads whose pin policy allows deletion;
- expired managed cache material.

GC must not delete caller-owned file outputs or spool files. It must not delete
library-owned bytes just because local policy no longer wants a local copy.
It must not delete a committed source object while another live pin still uses
that object through span or linked aggregation.
It must not GC an absent material pin merely because inspect reports
`source_absent`; absent is intentional non-residency, not interrupted write
garbage.

## Confirmation

Future humans and agents should be able to answer:

- What owns committed local material lifecycle? Pinlib.
- What owns canonical LMDB material-store layout? Native C++ Pinlib.
- What owns physical contiguous, span, linked, and absent aggregation? Pinlib.
- Does Pinlib decide shared row truth or product policy? No.
- Are LMDB material stores split by product scope? No. Native stores use the
  fixed Pinlib DBI set; product scope belongs in object identity.
- Does `univ:img:<imgnode>` remain valid material identity? No; use
  `univ:img-...`.
- Does `glob:` require a new aggregation model? No.
- Does Vector material need `vect` or `indx` top-level namespaces? No; use
  `corp:<corpus-id>:` for corpus-scoped runtime material.
