# C API contract

This is the compatibility guide for applications using
`include/ocl/pinlib/pinlib.h`. The header is the complete declaration surface;
this document explains safe use and the intended audience for each API group.

## Start here

Most applications need only:

1. `ocl_pinlib_env_open` / `ocl_pinlib_env_close`;
2. `ocl_pinlib_commit_blob_material_v1` for an in-memory payload, or the
   `ocl_pinlib_material_write_*` functions for a stream;
3. `ocl_pinlib_read_material_range_v1` or the progressive material-read handle;
4. `ocl_pinlib_error_clear` after handling an error.

Use span, linked, or absent publication only for deliberate storage placement.
Use scans, summaries, GC, reverse-index, and lock APIs for maintenance and
diagnostics rather than normal publication.

## ABI version and struct sizes

The ABI version is returned by `ocl_pinlib_abi_version()` and is currently `1`.
Every options and result struct has `version` and `size` fields.

Callers must set `version` to the supported ABI version, set `size` to the size
of the struct they provide, and zero-initialize structs before assigning fields.
An unsupported version or invalid size is rejected. Future versions may append
fields, but will not reinterpret existing fields in place. An incompatible
layout or semantic change requires a new ABI version and versioned symbols.

## Ownership and lifetime

- The caller owns input buffers and keeps them valid for the duration of a call.
- The caller owns output buffers supplied to read functions.
- Handles returned by `*_begin` remain valid until matching `*_close` or failure.
- `ocl_pinlib_env_close` invalidates handles associated with that environment.
- Results may contain pointers into a live scan/read handle; consume them before
  advancing or closing that handle.
- Pinlib copies LMDB bytes before ending its transaction.

## Errors

Functions return an `ocl_pinlib_status_code`. When supplied, `ocl_pinlib_error`
may contain an allocated human-readable message. Call
`ocl_pinlib_error_clear` after consuming it. Branch on the status code, not on
message text.

| Status | Meaning |
|---|---|
| `OK` | Operation succeeded. |
| `INVALID_ARGUMENT` | Required pointer, size, or option is invalid. |
| `INVALID_PIN` | Stored or supplied pin facts are malformed. |
| `NOT_FOUND` | Requested object or sidecar does not exist. |
| `ALREADY_EXISTS` | Create-only publication found an existing object. |
| `LOCKED` / `LOCK_CONFLICT` | Another active writer owns the object. |
| `INCOMPLETE` | Required material is missing or intentionally absent. |
| `REFERENCED` | A live dependency prevents deletion or replacement. |
| `UNSUPPORTED` | The requested version or feature is unsupported. |

## API groups

### Normal publication and reads

- `ocl_pinlib_commit_blob_material_v1`
- `ocl_pinlib_material_write_begin/bytes/finish/abort`
- `ocl_pinlib_read_material_range_v1`
- `ocl_pinlib_material_read_begin/at`
- `ocl_pinlib_read_material_head_v1`

### Deliberate storage placement

- `ocl_pinlib_publish_span_material_v1`
- `ocl_pinlib_publish_linked_material_v1`
- `ocl_pinlib_publish_absent_material_v1`
- `ocl_pinlib_chunked_write_begin/chunk/finish/abort`

### Inspection and maintenance

- `ocl_pinlib_inspect_material_v1`;
- material scan and summary functions;
- stale-lock planning and cleanup;
- GC planning and execution;
- reverse-index audit and rebuild;
- deletion, closure deletion, and linked-dependant relinking.

### Format helpers

Pin and lock prefix encode/decode, required chunk count, aggregation predicates,
and pin-prefix lookup expose the native version-1 format. They do not make the
LMDB database a general-purpose application key/value store.

## Compatibility policy

The ABI contains explicitly versioned symbols and handle operations whose
version is carried by their versioned structs. Existing names remain stable for
ABI version 1.

For incompatible changes:

1. add a new ABI version constant;
2. add new versioned structs and symbols where the function contract changes;
3. keep version-1 symbols working for their documented contract when practical;
4. document ownership, lifetime, and status changes explicitly.

Adding fields to the end of a versioned struct is compatible when `size` is
honoured. Changing field meaning, pointer ownership, transaction guarantees, or
status semantics is not compatible.
