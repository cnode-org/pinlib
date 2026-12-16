#ifndef OCL_PINLIB_H
#define OCL_PINLIB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OCL_PINLIB_ABI_VERSION 1u
#define OCL_PINLIB_NATIVE_PIN_HEADER_VERSION 1u
#define OCL_PINLIB_NATIVE_LOCK_HEADER_VERSION 1u
#define OCL_PINLIB_NATIVE_PIN_PREFIX_V1_SIZE 48u
#define OCL_PINLIB_NATIVE_LOCK_PREFIX_V1_SIZE 28u
#define OCL_PINLIB_CHUNK_SIZE ((8ull * 1024ull * 1024ull) - 16ull)
#define OCL_PINLIB_MIN_LOCK_ID_SIZE 16u
#define OCL_PINLIB_ENV_READONLY 0x01u
#define OCL_PINLIB_ENV_RAW 0x02u
#define OCL_PINLIB_SCAN_VALIDATE_MATERIAL 0x01u
#define OCL_PINLIB_WRITE_OVERWRITE 0x01u
#define OCL_PINLIB_NO_CHUNK 0xffffffffu
#define OCL_PINLIB_AGGREGATION_NONE 0xffffffffu
#define OCL_PINLIB_AGGREGATION_ABSENT 0u
#define OCL_PINLIB_AGGREGATION_CONTIGUOUS 1u
#define OCL_PINLIB_AGGREGATION_SPAN 2u
#define OCL_PINLIB_AGGREGATION_LINKED 3u
#define OCL_PINLIB_PIN_STATE_COUNT 4u
#define OCL_PINLIB_MATERIAL_STATUS_COUNT 5u
#define OCL_PINLIB_MATERIAL_REASON_COUNT 14u
#define OCL_PINLIB_GC_REASON_COUNT 9u
#define OCL_PINLIB_REVERSE_AUDIT_REASON_COUNT 9u

typedef enum ocl_pinlib_status_code {
  OCL_PINLIB_STATUS_OK = 0,
  OCL_PINLIB_STATUS_INVALID_ARGUMENT = 1,
  OCL_PINLIB_STATUS_INVALID_PIN = 2,
  OCL_PINLIB_STATUS_UNSUPPORTED = 3,
  OCL_PINLIB_STATUS_NOT_FOUND = 4,
  OCL_PINLIB_STATUS_DONE = 5,
  OCL_PINLIB_STATUS_INVALID_LOCK = 6,
  OCL_PINLIB_STATUS_ALREADY_EXISTS = 7,
  OCL_PINLIB_STATUS_LOCKED = 8,
  OCL_PINLIB_STATUS_LOCK_CONFLICT = 9,
  OCL_PINLIB_STATUS_INCOMPLETE = 10,
  OCL_PINLIB_STATUS_REFERENCED = 11,
  OCL_PINLIB_STATUS_INTERNAL_ERROR = 255
} ocl_pinlib_status_code;

typedef enum ocl_pinlib_pin_state {
  OCL_PINLIB_PIN_AVAILABLE = 0,
  OCL_PINLIB_PIN_EVICTING = 1,
  OCL_PINLIB_PIN_RELEASED = 2,
  OCL_PINLIB_PIN_CORRUPT = 3
} ocl_pinlib_pin_state;

typedef enum ocl_pinlib_material_status {
  OCL_PINLIB_MATERIAL_MISSING = 0,
  OCL_PINLIB_MATERIAL_COMPLETE = 1,
  OCL_PINLIB_MATERIAL_INCOMPLETE = 2,
  OCL_PINLIB_MATERIAL_CORRUPT = 3,
  OCL_PINLIB_MATERIAL_UNVALIDATED = 4
} ocl_pinlib_material_status;

typedef enum ocl_pinlib_material_reason {
  OCL_PINLIB_MATERIAL_REASON_NONE = 0,
  OCL_PINLIB_MATERIAL_REASON_MISSING_PIN = 1,
  OCL_PINLIB_MATERIAL_REASON_INVALID_PIN = 2,
  OCL_PINLIB_MATERIAL_REASON_PIN_STATE_CORRUPT = 3,
  OCL_PINLIB_MATERIAL_REASON_MISSING_HEAD = 4,
  OCL_PINLIB_MATERIAL_REASON_HEAD_LENGTH_MISMATCH = 5,
  OCL_PINLIB_MATERIAL_REASON_MISSING_PAYLOAD = 6,
  OCL_PINLIB_MATERIAL_REASON_PAYLOAD_LENGTH_MISMATCH = 7,
  OCL_PINLIB_MATERIAL_REASON_MISSING_CHUNK = 8,
  OCL_PINLIB_MATERIAL_REASON_CHUNK_LENGTH_MISMATCH = 9,
  OCL_PINLIB_MATERIAL_REASON_MISSING_SOURCE = 10,
  OCL_PINLIB_MATERIAL_REASON_INVALID_SOURCE = 11,
  OCL_PINLIB_MATERIAL_REASON_SPAN_OUT_OF_BOUNDS = 12,
  OCL_PINLIB_MATERIAL_REASON_SOURCE_ABSENT = 13
} ocl_pinlib_material_reason;

typedef enum ocl_pinlib_gc_reason {
  OCL_PINLIB_GC_REASON_NONE = 0,
  OCL_PINLIB_GC_REASON_EXPIRED = 1,
  OCL_PINLIB_GC_REASON_RELEASED = 2,
  OCL_PINLIB_GC_REASON_CORRUPT = 3,
  OCL_PINLIB_GC_REASON_INVALID_PIN = 4,
  OCL_PINLIB_GC_REASON_INCOMPLETE = 5,
  OCL_PINLIB_GC_REASON_ORPHAN_HEAD = 6,
  OCL_PINLIB_GC_REASON_RESERVED_7 = 7,
  OCL_PINLIB_GC_REASON_ORPHAN_CHUNK = 8
} ocl_pinlib_gc_reason;

typedef enum ocl_pinlib_reverse_audit_reason {
  OCL_PINLIB_REVERSE_AUDIT_REASON_NONE = 0,
  OCL_PINLIB_REVERSE_AUDIT_REASON_MISSING_REF = 1,
  OCL_PINLIB_REVERSE_AUDIT_REASON_STALE_REF = 2,
  OCL_PINLIB_REVERSE_AUDIT_REASON_WRONG_SOURCE = 3,
  OCL_PINLIB_REVERSE_AUDIT_REASON_MALFORMED_REF = 4,
  OCL_PINLIB_REVERSE_AUDIT_REASON_DANGLING_SOURCE = 5,
  OCL_PINLIB_REVERSE_AUDIT_REASON_INVALID_SPAN = 6,
  OCL_PINLIB_REVERSE_AUDIT_REASON_CYCLE = 7,
  OCL_PINLIB_REVERSE_AUDIT_REASON_DEPTH_VIOLATION = 8
} ocl_pinlib_reverse_audit_reason;

typedef enum ocl_pinlib_gc_target {
  OCL_PINLIB_GC_TARGET_NONE = 0,
  OCL_PINLIB_GC_TARGET_PIN = 1,
  OCL_PINLIB_GC_TARGET_HEAD = 2,
  OCL_PINLIB_GC_TARGET_RESERVED_3 = 3,
  OCL_PINLIB_GC_TARGET_CHNK = 4
} ocl_pinlib_gc_target;

typedef enum ocl_pinlib_lock_plan_reason {
  OCL_PINLIB_LOCK_PLAN_REASON_NONE = 0,
  OCL_PINLIB_LOCK_PLAN_REASON_EXPIRED = 1,
  OCL_PINLIB_LOCK_PLAN_REASON_INVALID_LOCK = 2
} ocl_pinlib_lock_plan_reason;

typedef struct ocl_pinlib_error {
  uint32_t version;
  uint32_t size;
  uint32_t code;
  char* message;
} ocl_pinlib_error;

typedef struct ocl_pinlib_env ocl_pinlib_env;
typedef struct ocl_pinlib_material_scan ocl_pinlib_material_scan;
typedef struct ocl_pinlib_gc_plan ocl_pinlib_gc_plan;
typedef struct ocl_pinlib_reverse_audit ocl_pinlib_reverse_audit;
typedef struct ocl_pinlib_lock_plan ocl_pinlib_lock_plan;
typedef struct ocl_pinlib_chunked_write ocl_pinlib_chunked_write;
typedef struct ocl_pinlib_material_write ocl_pinlib_material_write;
typedef struct ocl_pinlib_material_read ocl_pinlib_material_read;

typedef struct ocl_pinlib_env_options {
  uint32_t version;
  uint32_t size;
  const char* path;
  uint64_t map_size;
  uint32_t max_dbs;
  uint32_t flags;
  uint64_t reserved0;
} ocl_pinlib_env_options;

typedef struct ocl_pinlib_pin_prefix_v1 {
  uint32_t version;
  uint32_t size;
  uint8_t state;
  uint8_t aggregation;
  uint16_t flags;
  uint64_t created_at_ms;
  uint64_t updated_at_ms;
  uint64_t expires_at_ms;
  uint64_t byte_length;
  uint32_t header_length;
  uint32_t chunk_count;
  uint64_t payload_length;
  size_t body_offset;
  size_t body_length;
} ocl_pinlib_pin_prefix_v1;

typedef struct ocl_pinlib_lock_v1 {
  uint32_t version;
  uint32_t size;
  uint32_t flags;
  uint64_t created_at_ms;
  uint64_t expires_at_ms;
  const uint8_t* lock_id;
  size_t lock_id_length;
  size_t body_offset;
  size_t body_length;
  uint32_t is_expired;
} ocl_pinlib_lock_v1;

typedef struct ocl_pinlib_material_inspect_options {
  uint32_t version;
  uint32_t size;
  uint64_t now_ms;
} ocl_pinlib_material_inspect_options;

typedef struct ocl_pinlib_material_inspect_v1 {
  uint32_t version;
  uint32_t size;
  uint32_t status;
  uint32_t reason;
  ocl_pinlib_pin_prefix_v1 pin;
  uint64_t head_length;
  uint64_t payload_length;
  uint64_t payload_bytes_present;
  uint32_t checked_chunk_count;
  uint32_t problem_chunk_number;
  uint32_t is_contiguous;
  uint32_t is_expired;
  uint32_t aggregation;
  uint32_t is_span;
  uint32_t is_linked;
  uint64_t source_offset;
  uint64_t source_length;
} ocl_pinlib_material_inspect_v1;

typedef struct ocl_pinlib_material_scan_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* prefix;
  size_t prefix_length;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_material_scan_options;

typedef struct ocl_pinlib_material_scan_item_v1 {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  ocl_pinlib_material_inspect_v1 material;
  const uint8_t* source_object;
  size_t source_object_length;
} ocl_pinlib_material_scan_item_v1;

typedef struct ocl_pinlib_gc_plan_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* prefix;
  size_t prefix_length;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_gc_plan_options;

typedef struct ocl_pinlib_gc_plan_item_v1 {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  const uint8_t* target_key;
  size_t target_key_length;
  uint32_t reason;
  uint32_t target;
  ocl_pinlib_material_inspect_v1 material;
  uint32_t delete_pin;
  uint32_t delete_head;
  uint32_t reserved0;
  uint32_t delete_chunk_count;
  uint64_t planned_byte_length;
  uint64_t planned_payload_length;
  uint64_t target_value_length;
} ocl_pinlib_gc_plan_item_v1;

typedef struct ocl_pinlib_reverse_audit_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* prefix;
  size_t prefix_length;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_reverse_audit_options;

typedef struct ocl_pinlib_reverse_audit_item_v1 {
  uint32_t version;
  uint32_t size;
  uint32_t reason;
  uint32_t aggregation;
  const uint8_t* source_object;
  size_t source_object_length;
  const uint8_t* target_object;
  size_t target_object_length;
  const uint8_t* indexed_source_object;
  size_t indexed_source_object_length;
  const uint8_t* indexed_target_object;
  size_t indexed_target_object_length;
  uint64_t source_offset;
  uint64_t source_length;
  ocl_pinlib_material_inspect_v1 target_material;
  ocl_pinlib_material_inspect_v1 source_material;
} ocl_pinlib_reverse_audit_item_v1;

typedef struct ocl_pinlib_reverse_rebuild_options {
  uint32_t version;
  uint32_t size;
  uint32_t flags;
} ocl_pinlib_reverse_rebuild_options;

typedef struct ocl_pinlib_reverse_rebuild_result_v1 {
  uint32_t version;
  uint32_t size;
  uint64_t scanned_pin_count;
  uint64_t skipped_pin_count;
  uint64_t dependency_pin_count;
  uint64_t inserted_ref_count;
  uint64_t deleted_ref_count;
  uint64_t malformed_pin_count;
} ocl_pinlib_reverse_rebuild_result_v1;

typedef struct ocl_pinlib_gc_execute_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  const uint8_t* target_key;
  size_t target_key_length;
  uint32_t reason;
  uint32_t target;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_gc_execute_options;

typedef struct ocl_pinlib_gc_execute_result_v1 {
  uint32_t version;
  uint32_t size;
  uint32_t applied;
  uint32_t skipped;
  uint32_t reason;
  uint32_t target;
  uint32_t deleted_pin;
  uint32_t deleted_head;
  uint32_t reserved0;
  uint32_t deleted_chunk_count;
  uint64_t deleted_value_bytes;
  uint64_t deleted_byte_length;
  uint64_t deleted_payload_length;
} ocl_pinlib_gc_execute_result_v1;

typedef struct ocl_pinlib_material_delete_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  uint32_t is_contiguous;
  uint32_t chunk_count;
  uint32_t flags;
  uint32_t aggregation;
} ocl_pinlib_material_delete_options;

typedef struct ocl_pinlib_material_delete_result_v1 {
  uint32_t version;
  uint32_t size;
  uint32_t deleted_pin;
  uint32_t deleted_head;
  uint32_t reserved0;
  uint32_t deleted_chunk_count;
  uint64_t deleted_pin_value_bytes;
  uint64_t deleted_head_bytes;
  uint64_t deleted_payload_bytes;
  uint64_t deleted_value_bytes;
} ocl_pinlib_material_delete_result_v1;

typedef struct ocl_pinlib_material_closure_delete_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  uint64_t now_ms;
  uint64_t max_object_count;
  uint32_t flags;
} ocl_pinlib_material_closure_delete_options;

typedef struct ocl_pinlib_material_closure_delete_result_v1 {
  uint32_t version;
  uint32_t size;
  uint64_t visited_object_count;
  uint64_t deleted_object_count;
  uint64_t stale_ref_count;
  uint32_t deleted_pin;
  uint32_t deleted_head;
  uint32_t reserved0;
  uint32_t deleted_chunk_count;
  uint64_t deleted_pin_value_bytes;
  uint64_t deleted_head_bytes;
  uint64_t deleted_payload_bytes;
  uint64_t deleted_value_bytes;
} ocl_pinlib_material_closure_delete_result_v1;

typedef struct ocl_pinlib_linked_dependants_relink_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* source_object;
  size_t source_object_length;
  const uint8_t* replacement_source_object;
  size_t replacement_source_object_length;
  const uint8_t* target_prefix;
  size_t target_prefix_length;
  uint64_t now_ms;
  uint64_t pin_updated_at_ms;
  uint64_t max_target_count;
  uint32_t flags;
} ocl_pinlib_linked_dependants_relink_options;

typedef struct ocl_pinlib_linked_dependants_relink_result_v1 {
  uint32_t version;
  uint32_t size;
  uint64_t visited_ref_count;
  uint64_t relinked_target_count;
  uint64_t stale_ref_count;
  uint64_t skipped_target_count;
  uint64_t incompatible_target_count;
} ocl_pinlib_linked_dependants_relink_result_v1;

typedef struct ocl_pinlib_material_summary_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* prefix;
  size_t prefix_length;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_material_summary_options;

typedef struct ocl_pinlib_material_summary_v1 {
  uint32_t version;
  uint32_t size;
  uint64_t pin_count;
  uint64_t decoded_pin_count;
  uint64_t invalid_pin_count;
  uint64_t pin_value_bytes;
  uint64_t pin_state_counts[OCL_PINLIB_PIN_STATE_COUNT];
  uint64_t material_status_counts[OCL_PINLIB_MATERIAL_STATUS_COUNT];
  uint64_t material_reason_counts[OCL_PINLIB_MATERIAL_REASON_COUNT];
  uint64_t gc_candidate_count;
  uint64_t gc_reason_counts[OCL_PINLIB_GC_REASON_COUNT];
  uint64_t logical_bytes;
  uint64_t header_bytes;
  uint64_t payload_bytes;
  uint64_t reserved0;
  uint64_t reserved1;
  uint64_t contiguous_pin_count;
  uint64_t contiguous_payload_bytes;
  uint64_t planned_chunk_count;
  uint64_t sidecar_head_count;
  uint64_t sidecar_head_bytes;
  uint64_t reserved2;
  uint64_t reserved3;
  uint64_t sidecar_chunk_count;
  uint64_t sidecar_chunk_bytes;
  uint64_t orphan_head_count;
  uint64_t orphan_head_bytes;
  uint64_t reserved4;
  uint64_t reserved5;
  uint64_t orphan_chunk_count;
  uint64_t orphan_chunk_bytes;
  uint64_t span_pin_count;
  uint64_t span_payload_bytes;
  uint64_t linked_pin_count;
  uint64_t linked_payload_bytes;
} ocl_pinlib_material_summary_v1;

typedef struct ocl_pinlib_material_read_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  uint64_t offset;
  uint8_t* out;
  size_t out_length;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_material_read_options;

typedef struct ocl_pinlib_material_read_result_v1 {
  uint32_t version;
  uint32_t size;
  ocl_pinlib_pin_prefix_v1 pin;
  uint64_t byte_length;
  uint64_t header_length;
  uint64_t payload_length;
  uint64_t offset;
  size_t bytes_read;
  uint32_t is_contiguous;
  uint32_t done;
  uint32_t aggregation;
  uint32_t is_span;
  uint32_t is_linked;
  const uint8_t* source_object;
  size_t source_object_length;
  uint64_t source_offset;
  uint64_t source_length;
} ocl_pinlib_material_read_result_v1;

typedef struct ocl_pinlib_material_read_begin_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_material_read_begin_options;

typedef struct ocl_pinlib_material_read_at_options {
  uint32_t version;
  uint32_t size;
  uint64_t offset;
  uint8_t* out;
  size_t out_length;
  uint32_t flags;
} ocl_pinlib_material_read_at_options;

typedef struct ocl_pinlib_value_read_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* key;
  size_t key_length;
  uint64_t offset;
  uint8_t* out;
  size_t out_length;
  uint32_t flags;
} ocl_pinlib_value_read_options;

typedef struct ocl_pinlib_value_read_result_v1 {
  uint32_t version;
  uint32_t size;
  uint64_t byte_length;
  uint64_t offset;
  size_t bytes_read;
  uint32_t done;
} ocl_pinlib_value_read_result_v1;

typedef struct ocl_pinlib_absent_material_publish_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  const uint8_t* head;
  size_t head_length;
  uint64_t payload_length;
  const uint8_t* lock_id;
  size_t lock_id_length;
  uint64_t now_ms;
  uint64_t pin_created_at_ms;
  uint64_t pin_updated_at_ms;
  uint64_t pin_expires_at_ms;
  uint64_t lock_expires_at_ms;
  uint32_t flags;
} ocl_pinlib_absent_material_publish_options;

typedef struct ocl_pinlib_absent_material_publish_result_v1 {
  uint32_t version;
  uint32_t size;
  uint64_t byte_length;
  uint64_t header_length;
  uint64_t payload_length;
  uint32_t chunk_count;
  uint64_t pin_value_length;
  uint32_t replaced_expired_lock;
} ocl_pinlib_absent_material_publish_result_v1;

typedef struct ocl_pinlib_lock_plan_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* prefix;
  size_t prefix_length;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_lock_plan_options;

typedef struct ocl_pinlib_lock_plan_item_v1 {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  uint32_t reason;
  ocl_pinlib_lock_v1 lock;
  uint32_t delete_lock;
  uint64_t target_value_length;
} ocl_pinlib_lock_plan_item_v1;

typedef struct ocl_pinlib_lock_cleanup_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_lock_cleanup_options;

typedef struct ocl_pinlib_lock_cleanup_result_v1 {
  uint32_t version;
  uint32_t size;
  uint32_t deleted_lock;
  uint32_t reason;
  uint64_t target_value_length;
} ocl_pinlib_lock_cleanup_result_v1;

typedef struct ocl_pinlib_blob_commit_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  const uint8_t* head;
  size_t head_length;
  const uint8_t* payload;
  size_t payload_length;
  const uint8_t* lock_id;
  size_t lock_id_length;
  uint64_t now_ms;
  uint64_t pin_created_at_ms;
  uint64_t pin_updated_at_ms;
  uint64_t pin_expires_at_ms;
  uint64_t lock_expires_at_ms;
  uint32_t flags;
} ocl_pinlib_blob_commit_options;

typedef struct ocl_pinlib_blob_commit_result_v1 {
  uint32_t version;
  uint32_t size;
  uint64_t byte_length;
  uint64_t header_length;
  uint64_t payload_length;
  uint64_t pin_value_length;
  uint32_t replaced_expired_lock;
} ocl_pinlib_blob_commit_result_v1;

typedef struct ocl_pinlib_blob_commit_batch_options {
  uint32_t version;
  uint32_t size;
  const ocl_pinlib_blob_commit_options* items;
  size_t item_count;
  ocl_pinlib_blob_commit_result_v1* results;
  size_t results_count;
  uint32_t flags;
} ocl_pinlib_blob_commit_batch_options;

typedef struct ocl_pinlib_blob_commit_batch_result_v1 {
  uint32_t version;
  uint32_t size;
  size_t item_count;
  size_t committed_count;
  size_t existing_count;
  uint64_t byte_length;
  uint64_t header_length;
  uint64_t payload_length;
  uint64_t pin_value_length;
  uint32_t replaced_expired_lock_count;
} ocl_pinlib_blob_commit_batch_result_v1;

typedef int (*ocl_pinlib_payload_read_at_fn)(
  void* user_data,
  uint64_t offset,
  uint8_t* out,
  size_t out_length,
  size_t* bytes_read
);

typedef struct ocl_pinlib_reader_commit_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  const uint8_t* head;
  size_t head_length;
  uint64_t payload_length;
  ocl_pinlib_payload_read_at_fn read_at;
  void* user_data;
  const uint8_t* lock_id;
  size_t lock_id_length;
  uint64_t now_ms;
  uint64_t pin_created_at_ms;
  uint64_t pin_updated_at_ms;
  uint64_t pin_expires_at_ms;
  uint64_t lock_expires_at_ms;
  uint32_t flags;
} ocl_pinlib_reader_commit_options;

typedef struct ocl_pinlib_reader_commit_batch_options {
  uint32_t version;
  uint32_t size;
  const ocl_pinlib_reader_commit_options* items;
  size_t item_count;
  ocl_pinlib_blob_commit_result_v1* results;
  size_t results_count;
  uint32_t flags;
} ocl_pinlib_reader_commit_batch_options;

typedef struct ocl_pinlib_span_publish_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  const uint8_t* head;
  size_t head_length;
  const uint8_t* source_object;
  size_t source_object_length;
  uint64_t source_offset;
  uint64_t source_length;
  const uint8_t* lock_id;
  size_t lock_id_length;
  uint64_t now_ms;
  uint64_t pin_created_at_ms;
  uint64_t pin_updated_at_ms;
  uint64_t pin_expires_at_ms;
  uint64_t lock_expires_at_ms;
  uint32_t flags;
  uint64_t payload_length;
} ocl_pinlib_span_publish_options;

typedef struct ocl_pinlib_span_publish_result_v1 {
  uint32_t version;
  uint32_t size;
  uint64_t byte_length;
  uint64_t header_length;
  uint64_t payload_length;
  uint64_t pin_value_length;
  uint32_t replaced_expired_lock;
} ocl_pinlib_span_publish_result_v1;

typedef struct ocl_pinlib_span_publish_batch_options {
  uint32_t version;
  uint32_t size;
  const ocl_pinlib_span_publish_options* items;
  size_t item_count;
  ocl_pinlib_span_publish_result_v1* results;
  size_t results_count;
  uint32_t flags;
} ocl_pinlib_span_publish_batch_options;

typedef struct ocl_pinlib_span_publish_batch_result_v1 {
  uint32_t version;
  uint32_t size;
  size_t item_count;
  size_t published_count;
  size_t existing_count;
  uint64_t byte_length;
  uint64_t header_length;
  uint64_t payload_length;
  uint64_t pin_value_length;
  uint32_t replaced_expired_lock_count;
} ocl_pinlib_span_publish_batch_result_v1;

typedef struct ocl_pinlib_linked_publish_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  const uint8_t* head;
  size_t head_length;
  const uint8_t* source_object;
  size_t source_object_length;
  const uint8_t* lock_id;
  size_t lock_id_length;
  uint64_t now_ms;
  uint64_t pin_created_at_ms;
  uint64_t pin_updated_at_ms;
  uint64_t pin_expires_at_ms;
  uint64_t lock_expires_at_ms;
  uint32_t flags;
} ocl_pinlib_linked_publish_options;

typedef struct ocl_pinlib_linked_publish_result_v1 {
  uint32_t version;
  uint32_t size;
  uint64_t byte_length;
  uint64_t header_length;
  uint64_t payload_length;
  uint64_t pin_value_length;
  uint32_t replaced_expired_lock;
} ocl_pinlib_linked_publish_result_v1;

typedef struct ocl_pinlib_material_write_begin_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  const uint8_t* head;
  size_t head_length;
  const uint8_t* lock_id;
  size_t lock_id_length;
  uint64_t now_ms;
  uint64_t pin_created_at_ms;
  uint64_t pin_updated_at_ms;
  uint64_t pin_expires_at_ms;
  uint64_t lock_expires_at_ms;
  uint32_t flags;
  uint64_t planned_payload_length;
} ocl_pinlib_material_write_begin_options;

typedef struct ocl_pinlib_material_write_begin_result_v1 {
  uint32_t version;
  uint32_t size;
  uint64_t header_length;
  uint64_t chunk_size;
  uint32_t replaced_expired_lock;
} ocl_pinlib_material_write_begin_result_v1;

typedef struct ocl_pinlib_material_write_bytes_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* bytes;
  size_t bytes_length;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_material_write_bytes_options;

typedef struct ocl_pinlib_material_write_bytes_result_v1 {
  uint32_t version;
  uint32_t size;
  size_t bytes_written;
  uint64_t payload_length;
  uint32_t is_contiguous;
  uint32_t chunk_count;
} ocl_pinlib_material_write_bytes_result_v1;

typedef struct ocl_pinlib_material_write_finish_options {
  uint32_t version;
  uint32_t size;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_material_write_finish_options;

typedef struct ocl_pinlib_material_write_finish_result_v1 {
  uint32_t version;
  uint32_t size;
  uint64_t byte_length;
  uint64_t header_length;
  uint64_t payload_length;
  uint32_t chunk_count;
  uint64_t pin_value_length;
  uint32_t is_contiguous;
} ocl_pinlib_material_write_finish_result_v1;

typedef struct ocl_pinlib_material_write_abort_options {
  uint32_t version;
  uint32_t size;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_material_write_abort_options;

typedef struct ocl_pinlib_material_write_abort_result_v1 {
  uint32_t version;
  uint32_t size;
  uint32_t deleted_lock;
} ocl_pinlib_material_write_abort_result_v1;

typedef struct ocl_pinlib_chunked_write_begin_options {
  uint32_t version;
  uint32_t size;
  const uint8_t* object;
  size_t object_length;
  const uint8_t* head;
  size_t head_length;
  uint64_t payload_length;
  const uint8_t* lock_id;
  size_t lock_id_length;
  uint64_t now_ms;
  uint64_t pin_created_at_ms;
  uint64_t pin_updated_at_ms;
  uint64_t pin_expires_at_ms;
  uint64_t lock_expires_at_ms;
  uint32_t flags;
} ocl_pinlib_chunked_write_begin_options;

typedef struct ocl_pinlib_chunked_write_begin_result_v1 {
  uint32_t version;
  uint32_t size;
  uint64_t byte_length;
  uint64_t header_length;
  uint64_t payload_length;
  uint32_t chunk_count;
  uint32_t replaced_expired_lock;
} ocl_pinlib_chunked_write_begin_result_v1;

typedef struct ocl_pinlib_chunked_write_chunk_options {
  uint32_t version;
  uint32_t size;
  uint32_t chunk_number;
  const uint8_t* chunk;
  size_t chunk_length;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_chunked_write_chunk_options;

typedef struct ocl_pinlib_chunked_write_chunk_result_v1 {
  uint32_t version;
  uint32_t size;
  uint32_t chunk_number;
  uint64_t chunk_length;
} ocl_pinlib_chunked_write_chunk_result_v1;

typedef struct ocl_pinlib_chunked_write_finish_options {
  uint32_t version;
  uint32_t size;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_chunked_write_finish_options;

typedef struct ocl_pinlib_chunked_write_finish_result_v1 {
  uint32_t version;
  uint32_t size;
  uint64_t byte_length;
  uint64_t header_length;
  uint64_t payload_length;
  uint32_t chunk_count;
  uint64_t pin_value_length;
} ocl_pinlib_chunked_write_finish_result_v1;

typedef struct ocl_pinlib_chunked_write_abort_options {
  uint32_t version;
  uint32_t size;
  uint64_t now_ms;
  uint32_t flags;
} ocl_pinlib_chunked_write_abort_options;

typedef struct ocl_pinlib_chunked_write_abort_result_v1 {
  uint32_t version;
  uint32_t size;
  uint32_t deleted_lock;
} ocl_pinlib_chunked_write_abort_result_v1;

uint32_t ocl_pinlib_abi_version(void);
uint64_t ocl_pinlib_chunk_size(void);

void ocl_pinlib_error_clear(ocl_pinlib_error* error);

ocl_pinlib_status_code ocl_pinlib_env_open(
  const ocl_pinlib_env_options* options,
  ocl_pinlib_env** out,
  ocl_pinlib_error* error
);

void ocl_pinlib_env_close(ocl_pinlib_env* env);

ocl_pinlib_status_code ocl_pinlib_decode_pin_prefix_v1(
  const uint8_t* value,
  size_t value_length,
  ocl_pinlib_pin_prefix_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_encode_pin_prefix_v1(
  const ocl_pinlib_pin_prefix_v1* prefix,
  uint8_t* out,
  size_t out_length,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_decode_lock_v1(
  const uint8_t* value,
  size_t value_length,
  uint64_t now_ms,
  ocl_pinlib_lock_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_encode_lock_v1(
  const ocl_pinlib_lock_v1* lock,
  uint8_t* out,
  size_t out_length,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_required_chunk_count(
  uint64_t payload_length,
  uint32_t* out,
  ocl_pinlib_error* error
);

uint32_t ocl_pinlib_pin_is_contiguous(
  const ocl_pinlib_pin_prefix_v1* prefix
);

uint32_t ocl_pinlib_pin_is_span(
  const ocl_pinlib_pin_prefix_v1* prefix
);

uint32_t ocl_pinlib_pin_is_linked(
  const ocl_pinlib_pin_prefix_v1* prefix
);

uint32_t ocl_pinlib_pin_is_absent(
  const ocl_pinlib_pin_prefix_v1* prefix
);

ocl_pinlib_status_code ocl_pinlib_read_pin_prefix_v1(
  ocl_pinlib_env* env,
  const char* object,
  ocl_pinlib_pin_prefix_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_inspect_material_v1(
  ocl_pinlib_env* env,
  const char* object,
  const ocl_pinlib_material_inspect_options* options,
  ocl_pinlib_material_inspect_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_material_scan_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_scan_options* options,
  ocl_pinlib_material_scan** out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_material_scan_next(
  ocl_pinlib_material_scan* scan,
  ocl_pinlib_material_scan_item_v1* out,
  ocl_pinlib_error* error
);

void ocl_pinlib_material_scan_close(ocl_pinlib_material_scan* scan);

ocl_pinlib_status_code ocl_pinlib_gc_plan_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_gc_plan_options* options,
  ocl_pinlib_gc_plan** out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_gc_plan_next(
  ocl_pinlib_gc_plan* plan,
  ocl_pinlib_gc_plan_item_v1* out,
  ocl_pinlib_error* error
);

void ocl_pinlib_gc_plan_close(ocl_pinlib_gc_plan* plan);

ocl_pinlib_status_code ocl_pinlib_reverse_audit_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_reverse_audit_options* options,
  ocl_pinlib_reverse_audit** out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_reverse_audit_next(
  ocl_pinlib_reverse_audit* audit,
  ocl_pinlib_reverse_audit_item_v1* out,
  ocl_pinlib_error* error
);

void ocl_pinlib_reverse_audit_close(ocl_pinlib_reverse_audit* audit);

ocl_pinlib_status_code ocl_pinlib_rebuild_reverse_index_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_reverse_rebuild_options* options,
  ocl_pinlib_reverse_rebuild_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_gc_execute_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_gc_execute_options* options,
  ocl_pinlib_gc_execute_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_delete_material_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_delete_options* options,
  ocl_pinlib_material_delete_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_delete_material_closure_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_closure_delete_options* options,
  ocl_pinlib_material_closure_delete_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_relink_linked_dependants_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_linked_dependants_relink_options* options,
  ocl_pinlib_linked_dependants_relink_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_summarize_material_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_summary_options* options,
  ocl_pinlib_material_summary_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_read_material_range_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_read_options* options,
  ocl_pinlib_material_read_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_material_read_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_read_begin_options* options,
  ocl_pinlib_material_read** out,
  ocl_pinlib_material_read_result_v1* result,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_material_read_at_v1(
  ocl_pinlib_material_read* read,
  const ocl_pinlib_material_read_at_options* options,
  ocl_pinlib_material_read_result_v1* out,
  ocl_pinlib_error* error
);

void ocl_pinlib_material_read_close(ocl_pinlib_material_read* read);

ocl_pinlib_status_code ocl_pinlib_read_material_head_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_value_read_options* options,
  ocl_pinlib_value_read_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_read_chunk_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_value_read_options* options,
  ocl_pinlib_value_read_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_publish_absent_material_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_absent_material_publish_options* options,
  ocl_pinlib_absent_material_publish_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_lock_plan_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_lock_plan_options* options,
  ocl_pinlib_lock_plan** out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_lock_plan_next(
  ocl_pinlib_lock_plan* plan,
  ocl_pinlib_lock_plan_item_v1* out,
  ocl_pinlib_error* error
);

void ocl_pinlib_lock_plan_close(ocl_pinlib_lock_plan* plan);

ocl_pinlib_status_code ocl_pinlib_cleanup_lock_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_lock_cleanup_options* options,
  ocl_pinlib_lock_cleanup_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_commit_blob_material_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_blob_commit_options* options,
  ocl_pinlib_blob_commit_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_commit_blob_material_batch_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_blob_commit_batch_options* options,
  ocl_pinlib_blob_commit_batch_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_commit_reader_material_batch_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_reader_commit_batch_options* options,
  ocl_pinlib_blob_commit_batch_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_publish_span_material_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_span_publish_options* options,
  ocl_pinlib_span_publish_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_publish_span_material_batch_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_span_publish_batch_options* options,
  ocl_pinlib_span_publish_batch_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_publish_linked_material_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_linked_publish_options* options,
  ocl_pinlib_linked_publish_result_v1* out,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_material_write_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_write_begin_options* options,
  ocl_pinlib_material_write** out,
  ocl_pinlib_material_write_begin_result_v1* result,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_material_write_bytes(
  ocl_pinlib_material_write* write,
  const ocl_pinlib_material_write_bytes_options* options,
  ocl_pinlib_material_write_bytes_result_v1* result,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_material_write_finish(
  ocl_pinlib_material_write* write,
  const ocl_pinlib_material_write_finish_options* options,
  ocl_pinlib_material_write_finish_result_v1* result,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_material_write_abort(
  ocl_pinlib_material_write* write,
  const ocl_pinlib_material_write_abort_options* options,
  ocl_pinlib_material_write_abort_result_v1* result,
  ocl_pinlib_error* error
);

void ocl_pinlib_material_write_close(ocl_pinlib_material_write* write);

ocl_pinlib_status_code ocl_pinlib_chunked_write_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_chunked_write_begin_options* options,
  ocl_pinlib_chunked_write** out,
  ocl_pinlib_chunked_write_begin_result_v1* result,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_chunked_write_chunk(
  ocl_pinlib_chunked_write* write,
  const ocl_pinlib_chunked_write_chunk_options* options,
  ocl_pinlib_chunked_write_chunk_result_v1* result,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_chunked_write_finish(
  ocl_pinlib_chunked_write* write,
  const ocl_pinlib_chunked_write_finish_options* options,
  ocl_pinlib_chunked_write_finish_result_v1* result,
  ocl_pinlib_error* error
);

ocl_pinlib_status_code ocl_pinlib_chunked_write_abort(
  ocl_pinlib_chunked_write* write,
  const ocl_pinlib_chunked_write_abort_options* options,
  ocl_pinlib_chunked_write_abort_result_v1* result,
  ocl_pinlib_error* error
);

void ocl_pinlib_chunked_write_close(ocl_pinlib_chunked_write* write);

#ifdef __cplusplus
}
#endif

#endif
