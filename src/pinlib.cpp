#include "ocl/pinlib/pinlib.h"

#include "lmdb.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr std::size_t kPrefixSize = OCL_PINLIB_NATIVE_PIN_PREFIX_V1_SIZE;
constexpr std::size_t kLockPrefixSize = OCL_PINLIB_NATIVE_LOCK_PREFIX_V1_SIZE;
constexpr std::uint8_t kMagic[3] = { 'P', 'I', 'N' };
constexpr std::uint8_t kLockMagic[3] = { 'L', 'C', 'K' };
constexpr std::uint8_t kEmptyMessagePackMap[1] = { 0x80 };
constexpr std::uint64_t kDefaultMapSize = 64ull * 1024ull * 1024ull * 1024ull;
constexpr std::uint32_t kDefaultMaxDbs = 16u;
constexpr const char* kPinsDbi = "pins";
constexpr const char* kHeadDbi = "head";
constexpr const char* kChnkDbi = "chnk";
constexpr const char* kRvrsDbi = "rvrs";
constexpr std::uint8_t kLockKeyPrefix[] = { 'l', 'o', 'c', 'k', '\0' };
constexpr std::size_t kSpanPublishOptionsSizeBeforePayloadLength =
  offsetof(ocl_pinlib_span_publish_options, payload_length);
constexpr std::size_t kMaterialWriteBeginOptionsSizeBeforePlannedPayloadLength =
  offsetof(ocl_pinlib_material_write_begin_options, planned_payload_length);

struct EnvHandle {
  MDB_env* env = nullptr;
  MDB_dbi pins = 0;
  MDB_dbi locks = 0;
  MDB_dbi head = 0;
  MDB_dbi chnk = 0;
  MDB_dbi rvrs = 0;
  bool pins_available = false;
  bool locks_available = false;
  bool head_available = false;
  bool chnk_available = false;
  bool rvrs_available = false;
};

struct TxnGuard {
  MDB_txn* txn = nullptr;

  TxnGuard() = default;
  TxnGuard(const TxnGuard&) = delete;
  TxnGuard& operator=(const TxnGuard&) = delete;

  ~TxnGuard() {
    if (txn) mdb_txn_abort(txn);
  }
};

struct CursorGuard {
  MDB_cursor* cursor = nullptr;

  CursorGuard() = default;
  CursorGuard(const CursorGuard&) = delete;
  CursorGuard& operator=(const CursorGuard&) = delete;

  ~CursorGuard() {
    if (cursor) mdb_cursor_close(cursor);
  }
};

struct EnvCreateGuard {
  MDB_env* env = nullptr;

  EnvCreateGuard() = default;
  EnvCreateGuard(const EnvCreateGuard&) = delete;
  EnvCreateGuard& operator=(const EnvCreateGuard&) = delete;

  ~EnvCreateGuard() {
    if (env) mdb_env_close(env);
  }

  MDB_env* release() {
    MDB_env* value = env;
    env = nullptr;
    return value;
  }
};

struct MaterialDbiSet {
  MDB_dbi head = 0;
  MDB_dbi chnk = 0;
  bool head_available = false;
  bool chnk_available = false;
};

struct ReverseDbi {
  MDB_dbi rvrs = 0;
  bool rvrs_available = false;
};

struct Aggregation {
  std::uint32_t value = OCL_PINLIB_AGGREGATION_NONE;
  std::string source_object;
  std::uint64_t source_offset = 0;
  std::uint64_t source_length = 0;
};

struct MaterialScan {
  MDB_txn* txn = nullptr;
  MDB_cursor* cursor = nullptr;
  MDB_dbi pins = 0;
  MaterialDbiSet dbis{};
  std::string prefix;
  std::string object_scratch;
  std::string source_object_scratch;
  bool pins_available = false;
  bool started = false;
  bool done = false;
  bool validate = false;
  std::uint64_t now_ms = 0;

  MaterialScan() = default;
  MaterialScan(const MaterialScan&) = delete;
  MaterialScan& operator=(const MaterialScan&) = delete;

  void close_resources() {
    if (cursor) mdb_cursor_close(cursor);
    if (txn) mdb_txn_abort(txn);
    cursor = nullptr;
    txn = nullptr;
    object_scratch.clear();
    source_object_scratch.clear();
  }

  ~MaterialScan() {
    close_resources();
  }
};

enum class GcPlanPhase {
  Pins,
  Head,
  Chnk,
  Done
};

struct GcPlan {
  MDB_txn* txn = nullptr;
  MDB_cursor* cursor = nullptr;
  MDB_dbi pins = 0;
  MDB_dbi locks = 0;
  MaterialDbiSet dbis{};
  GcPlanPhase phase = GcPlanPhase::Pins;
  std::string prefix;
  std::string object_scratch;
  std::string target_key_scratch;
  bool started = false;
  bool pins_available = false;
  bool locks_available = false;
  std::uint64_t now_ms = 0;

  GcPlan() = default;
  GcPlan(const GcPlan&) = delete;
  GcPlan& operator=(const GcPlan&) = delete;

  void close_cursor() {
    if (cursor) mdb_cursor_close(cursor);
    cursor = nullptr;
    started = false;
  }

  void close_resources() {
    close_cursor();
    if (txn) mdb_txn_abort(txn);
    txn = nullptr;
  }

  ~GcPlan() {
    close_resources();
  }
};

struct LockPlan {
  MDB_txn* txn = nullptr;
  MDB_cursor* cursor = nullptr;
  std::string prefix;
  std::string object_scratch;
  bool started = false;
  bool done = false;
  std::uint64_t now_ms = 0;

  LockPlan() = default;
  LockPlan(const LockPlan&) = delete;
  LockPlan& operator=(const LockPlan&) = delete;

  void close_resources() {
    if (cursor) mdb_cursor_close(cursor);
    if (txn) mdb_txn_abort(txn);
    cursor = nullptr;
    txn = nullptr;
  }

  ~LockPlan() {
    close_resources();
  }
};

struct ChunkedWrite {
  MDB_env* env = nullptr;
  MDB_dbi pins = 0;
  MDB_dbi locks = 0;
  MDB_dbi head = 0;
  MDB_dbi chnk = 0;
  std::string object;
  std::vector<std::uint8_t> lock_id;
  std::uint64_t head_length = 0;
  std::uint64_t payload_length = 0;
  std::uint64_t pin_created_at_ms = 0;
  std::uint64_t pin_updated_at_ms = 0;
  std::uint64_t pin_expires_at_ms = 0;
  std::uint32_t chunk_count = 0;
  bool closed = false;
};

struct MaterialWrite {
  MDB_env* env = nullptr;
  MDB_dbi pins = 0;
  MDB_dbi locks = 0;
  MDB_dbi head = 0;
  MDB_dbi chnk = 0;
  std::string object;
  std::vector<std::uint8_t> lock_id;
  std::vector<std::uint8_t> chunk_buffer;
  std::uint64_t head_length = 0;
  std::uint64_t payload_length = 0;
  std::uint64_t planned_payload_length = 0;
  std::uint64_t pin_created_at_ms = 0;
  std::uint64_t pin_updated_at_ms = 0;
  std::uint64_t pin_expires_at_ms = 0;
  std::uint32_t chunk_count = 0;
  bool chunked = true;
  bool overwrite = false;
  bool closed = false;
};

struct MaterialRead {
  MDB_txn* txn = nullptr;
  MDB_dbi pins = 0;
  MDB_dbi head = 0;
  MDB_dbi chnk = 0;
  bool pins_available = false;
  bool chnk_available = false;
  std::string object;
  Aggregation aggregation{};
  ocl_pinlib_pin_prefix_v1 prefix{};
  std::uint64_t now_ms = 0;
  bool closed = false;

  MaterialRead() = default;
  MaterialRead(const MaterialRead&) = delete;
  MaterialRead& operator=(const MaterialRead&) = delete;

  void close_resources() {
    if (txn) mdb_txn_abort(txn);
    txn = nullptr;
    closed = true;
  }

  ~MaterialRead() {
    close_resources();
  }
};

struct ReverseDependencyFact {
  bool exists = false;
  bool has_dependency = false;
  bool malformed_dependency = false;
  bool source_has_dependency = false;
  std::string target_storage;
  std::string target_canonical;
  std::string source_storage;
  std::string source_canonical;
  Aggregation aggregation{};
  Aggregation source_aggregation{};
  ocl_pinlib_material_inspect_v1 target_material{};
  ocl_pinlib_material_inspect_v1 source_material{};
};

struct ReverseAuditRow {
  std::uint32_t reason = OCL_PINLIB_REVERSE_AUDIT_REASON_NONE;
  std::uint32_t aggregation = OCL_PINLIB_AGGREGATION_NONE;
  std::string source_object;
  std::string target_object;
  std::string indexed_source_object;
  std::string indexed_target_object;
  std::uint64_t source_offset = 0;
  std::uint64_t source_length = 0;
  ocl_pinlib_material_inspect_v1 target_material{};
  ocl_pinlib_material_inspect_v1 source_material{};
};

struct ReverseAudit {
  std::vector<ReverseAuditRow> rows;
  std::size_t next_index = 0;
  ReverseAuditRow current{};
};

void clear_error(ocl_pinlib_error* error) {
  if (!error) return;
  std::free(error->message);
  error->version = OCL_PINLIB_ABI_VERSION;
  error->size = sizeof(ocl_pinlib_error);
  error->code = OCL_PINLIB_STATUS_OK;
  error->message = nullptr;
}

ocl_pinlib_status_code set_error(
  ocl_pinlib_error* error,
  ocl_pinlib_status_code code,
  const std::string& message
) {
  if (error) {
    clear_error(error);
    error->code = code;
    char* copy = static_cast<char*>(std::malloc(message.size() + 1));
    if (!copy) {
      error->code = OCL_PINLIB_STATUS_INTERNAL_ERROR;
      return OCL_PINLIB_STATUS_INTERNAL_ERROR;
    }
    std::memcpy(copy, message.data(), message.size());
    copy[message.size()] = '\0';
    error->message = copy;
  }
  return code;
}

ocl_pinlib_status_code set_lmdb_error(
  ocl_pinlib_error* error,
  const char* operation,
  int rc
) {
  return set_error(
    error,
    OCL_PINLIB_STATUS_INTERNAL_ERROR,
    std::string(operation) + ": " + mdb_strerror(rc)
  );
}

ocl_pinlib_status_code commit_txn(
  TxnGuard* txn,
  const char* operation,
  ocl_pinlib_error* error
) {
  if (!txn || !txn->txn) {
    return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "transaction is missing");
  }
  const int rc = mdb_txn_commit(txn->txn);
  txn->txn = nullptr;
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, operation, rc);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code open_cached_dbi(
  MDB_txn* txn,
  const char* name,
  bool create,
  unsigned int dbi_flags,
  bool required,
  MDB_dbi* dbi,
  bool* available,
  ocl_pinlib_error* error
) {
  if (!txn || !name || !dbi || !available) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "cached DBI arguments are required");
  }
  *dbi = 0;
  *available = false;
  const int rc = mdb_dbi_open(txn, name, (create ? MDB_CREATE : 0u) | dbi_flags, dbi);
  if (rc == MDB_NOTFOUND && !create) {
    if (required) {
      return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, std::string(name) + " DBI is missing");
    }
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) {
    const std::string operation = std::string("mdb_dbi_open(") + name + ")";
    return set_lmdb_error(error, operation.c_str(), rc);
  }
  if (dbi_flags != 0) {
    unsigned int flags = 0;
    const int flags_rc = mdb_dbi_flags(txn, *dbi, &flags);
    if (flags_rc != MDB_SUCCESS) {
      const std::string operation = std::string("mdb_dbi_flags(") + name + ")";
      return set_lmdb_error(error, operation.c_str(), flags_rc);
    }
    if ((flags & dbi_flags) != dbi_flags) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, std::string(name) + " DBI flags are incompatible");
    }
  }
  *available = true;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code dbi_has_any_entry(
  MDB_txn* txn,
  MDB_dbi dbi,
  bool* out,
  ocl_pinlib_error* error
) {
  if (!txn || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "DBI entry output is required");
  }
  *out = false;
  MDB_cursor* cursor = nullptr;
  int rc = mdb_cursor_open(txn, dbi, &cursor);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_open(dbi-check)", rc);
  MDB_val key{};
  MDB_val value{};
  rc = mdb_cursor_get(cursor, &key, &value, MDB_FIRST);
  mdb_cursor_close(cursor);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_get(dbi-check)", rc);
  *out = true;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code initialize_env_dbis(
  EnvHandle* handle,
  bool create,
  ocl_pinlib_error* error
) {
  if (!handle || !handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env handle is required");
  }

  TxnGuard txn;
  const unsigned int txn_flags = create ? 0u : static_cast<unsigned int>(MDB_RDONLY);
  int rc = mdb_txn_begin(handle->env, nullptr, txn_flags, &txn.txn);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(env-dbis)", rc);

  auto dbi_rc = open_cached_dbi(txn.txn, kPinsDbi, create, 0, false, &handle->pins, &handle->pins_available, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  handle->locks = handle->pins;
  handle->locks_available = handle->pins_available;
  dbi_rc = open_cached_dbi(txn.txn, kHeadDbi, create, 0, false, &handle->head, &handle->head_available, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = open_cached_dbi(txn.txn, kChnkDbi, create, 0, false, &handle->chnk, &handle->chnk_available, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = open_cached_dbi(txn.txn, kRvrsDbi, false, MDB_DUPSORT, false, &handle->rvrs, &handle->rvrs_available, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  if (!handle->rvrs_available) {
    bool has_pins = false;
    if (handle->pins_available) {
      dbi_rc = dbi_has_any_entry(txn.txn, handle->pins, &has_pins, error);
      if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
    }
    if (has_pins) {
      return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "rvrs DBI is missing for populated PIN1 store");
    }
    dbi_rc = open_cached_dbi(txn.txn, kRvrsDbi, create, MDB_DUPSORT, true, &handle->rvrs, &handle->rvrs_available, error);
    if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  }

  return commit_txn(&txn, create ? "mdb_txn_commit(env-create-dbis)" : "mdb_txn_commit(env-open-dbis)", error);
}

void reset_material_inspect(ocl_pinlib_material_inspect_v1* out) {
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_material_inspect_v1);
  out->status = OCL_PINLIB_MATERIAL_MISSING;
  out->reason = OCL_PINLIB_MATERIAL_REASON_MISSING_PIN;
  out->aggregation = OCL_PINLIB_AGGREGATION_NONE;
  out->problem_chunk_number = OCL_PINLIB_NO_CHUNK;
}

void set_material_issue(
  ocl_pinlib_material_inspect_v1* out,
  ocl_pinlib_material_status status,
  ocl_pinlib_material_reason reason
) {
  out->status = status;
  out->reason = reason;
}

std::uint64_t read_u64be(const std::uint8_t* bytes) {
  std::uint64_t value = 0;
  for (int index = 0; index < 8; index += 1) {
    value = (value << 8) | bytes[index];
  }
  return value;
}

std::uint32_t read_u32be(const std::uint8_t* bytes) {
  std::uint32_t value = 0;
  for (int index = 0; index < 4; index += 1) {
    value = (value << 8) | bytes[index];
  }
  return value;
}

std::uint16_t read_u16be(const std::uint8_t* bytes) {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes[0]) << 8) | bytes[1]);
}

void write_u64be(std::uint8_t* bytes, std::uint64_t value) {
  for (int index = 7; index >= 0; index -= 1) {
    bytes[index] = static_cast<std::uint8_t>(value & 0xffu);
    value >>= 8;
  }
}

void write_u32be(std::uint8_t* bytes, std::uint32_t value) {
  for (int index = 3; index >= 0; index -= 1) {
    bytes[index] = static_cast<std::uint8_t>(value & 0xffu);
    value >>= 8;
  }
}

void write_u16be(std::uint8_t* bytes, std::uint16_t value) {
  bytes[0] = static_cast<std::uint8_t>((value >> 8) & 0xffu);
  bytes[1] = static_cast<std::uint8_t>(value & 0xffu);
}

bool known_state(std::uint8_t state) {
  return state == OCL_PINLIB_PIN_AVAILABLE ||
    state == OCL_PINLIB_PIN_EVICTING ||
    state == OCL_PINLIB_PIN_RELEASED ||
    state == OCL_PINLIB_PIN_CORRUPT;
}

bool known_aggregation(std::uint8_t aggregation) {
  return aggregation == OCL_PINLIB_AGGREGATION_ABSENT ||
    aggregation == OCL_PINLIB_AGGREGATION_CONTIGUOUS ||
    aggregation == OCL_PINLIB_AGGREGATION_SPAN ||
    aggregation == OCL_PINLIB_AGGREGATION_LINKED;
}

bool is_contiguous_aggregation(std::uint8_t aggregation) {
  return aggregation == OCL_PINLIB_AGGREGATION_CONTIGUOUS;
}

bool is_span_aggregation(std::uint8_t aggregation) {
  return aggregation == OCL_PINLIB_AGGREGATION_SPAN;
}

bool is_linked_aggregation(std::uint8_t aggregation) {
  return aggregation == OCL_PINLIB_AGGREGATION_LINKED;
}

bool is_absent_aggregation(std::uint8_t aggregation) {
  return aggregation == OCL_PINLIB_AGGREGATION_ABSENT;
}

std::string storage_key_from_canonical_bytes(const void* object, std::size_t object_length) {
  const auto* bytes = static_cast<const char*>(object);
  std::string key(bytes, object_length);
  std::replace(key.begin(), key.end(), ':', '\0');
  return key;
}

std::string canonical_key_from_storage_bytes(const void* object, std::size_t object_length) {
  const auto* bytes = static_cast<const char*>(object);
  std::string key(bytes, object_length);
  std::replace(key.begin(), key.end(), '\0', ':');
  return key;
}

std::string storage_key_from_canonical_string(const std::string& object) {
  return storage_key_from_canonical_bytes(object.data(), object.size());
}

std::string storage_prefix_from_canonical_bytes(const void* prefix, std::size_t prefix_length) {
  return storage_key_from_canonical_bytes(prefix, prefix_length);
}

std::string storage_key_from_c_string(const char* object) {
  return storage_key_from_canonical_bytes(object, std::strlen(object));
}

std::string chunk_key(const std::string& object, std::uint32_t chunk_number) {
  std::string number = std::to_string(chunk_number);
  if (number.size() < 6) number.insert(0, 6 - number.size(), '0');
  return object + '\0' + number;
}

MDB_val key_from_string(const std::string& text) {
  MDB_val key{};
  key.mv_size = text.size();
  key.mv_data = const_cast<char*>(text.data());
  return key;
}

MDB_val val_from_bytes(const std::uint8_t* bytes, std::size_t length) {
  MDB_val value{};
  value.mv_size = length;
  value.mv_data = const_cast<std::uint8_t*>(bytes);
  return value;
}

std::vector<std::uint8_t> prefixed_key(
  const std::uint8_t* prefix,
  std::size_t prefix_length,
  const void* object,
  std::size_t object_length
) {
  const auto* object_bytes = static_cast<const std::uint8_t*>(object);
  std::vector<std::uint8_t> key(prefix_length + object_length);
  std::memcpy(key.data(), prefix, prefix_length);
  if (object_length != 0) {
    std::memcpy(key.data() + prefix_length, object_bytes, object_length);
  }
  return key;
}

std::vector<std::uint8_t> lock_key_bytes(const void* object, std::size_t object_length) {
  return prefixed_key(kLockKeyPrefix, sizeof(kLockKeyPrefix), object, object_length);
}

std::vector<std::uint8_t> head_key_bytes(const void* object, std::size_t object_length) {
  const auto* object_bytes = static_cast<const std::uint8_t*>(object);
  std::vector<std::uint8_t> key(object_length);
  if (object_length != 0) {
    std::memcpy(key.data(), object_bytes, object_length);
  }
  return key;
}

MDB_val key_from_vector(const std::vector<std::uint8_t>& bytes) {
  return val_from_bytes(bytes.data(), bytes.size());
}

int get_string_key(MDB_txn* txn, MDB_dbi dbi, const std::string& key_text, MDB_val* value) {
  MDB_val key = key_from_string(key_text);
  return mdb_get(txn, dbi, &key, value);
}

bool key_starts_with(const MDB_val& key, const std::string& prefix) {
  if (prefix.empty()) return true;
  if (key.mv_size < prefix.size()) return false;
  return std::memcmp(key.mv_data, prefix.data(), prefix.size()) == 0;
}

std::string string_from_key(const MDB_val& key) {
  return std::string(static_cast<const char*>(key.mv_data), key.mv_size);
}

bool key_starts_with_bytes(const MDB_val& key, const std::uint8_t* prefix, std::size_t prefix_length) {
  if (key.mv_size < prefix_length) return false;
  return std::memcmp(key.mv_data, prefix, prefix_length) == 0;
}

bool strip_key_prefix(
  const MDB_val& key,
  const std::uint8_t* prefix,
  std::size_t prefix_length,
  MDB_val* body
) {
  if (!body || !key_starts_with_bytes(key, prefix, prefix_length)) return false;
  body->mv_size = key.mv_size - prefix_length;
  body->mv_data = static_cast<std::uint8_t*>(key.mv_data) + prefix_length;
  return true;
}

bool is_lock_storage_key(const MDB_val& key) {
  return key_starts_with_bytes(key, kLockKeyPrefix, sizeof(kLockKeyPrefix));
}

std::string prefix_with_namespace(
  const std::uint8_t* namespace_prefix,
  std::size_t namespace_prefix_length,
  const std::string& prefix
) {
  std::string storage_prefix(reinterpret_cast<const char*>(namespace_prefix), namespace_prefix_length);
  storage_prefix.append(storage_key_from_canonical_string(prefix));
  return storage_prefix;
}

std::string lock_scan_prefix(const std::string& prefix) {
  return prefix_with_namespace(kLockKeyPrefix, sizeof(kLockKeyPrefix), prefix);
}

std::string head_scan_prefix(const std::string& prefix) {
  return storage_key_from_canonical_string(prefix);
}

void append_u16be(std::vector<std::uint8_t>* out, std::uint16_t value) {
  out->push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
  out->push_back(static_cast<std::uint8_t>(value & 0xffu));
}

void append_u32be(std::vector<std::uint8_t>* out, std::uint32_t value) {
  out->push_back(static_cast<std::uint8_t>((value >> 24) & 0xffu));
  out->push_back(static_cast<std::uint8_t>((value >> 16) & 0xffu));
  out->push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
  out->push_back(static_cast<std::uint8_t>(value & 0xffu));
}

void append_msgpack_string(std::vector<std::uint8_t>* out, const std::string& value) {
  if (value.size() <= 31) {
    out->push_back(static_cast<std::uint8_t>(0xa0u | value.size()));
  } else if (value.size() <= std::numeric_limits<std::uint8_t>::max()) {
    out->push_back(0xd9);
    out->push_back(static_cast<std::uint8_t>(value.size()));
  } else if (value.size() <= std::numeric_limits<std::uint16_t>::max()) {
    out->push_back(0xda);
    append_u16be(out, static_cast<std::uint16_t>(value.size()));
  } else {
    out->push_back(0xdb);
    append_u32be(out, static_cast<std::uint32_t>(value.size()));
  }
  out->insert(out->end(), value.begin(), value.end());
}

void append_msgpack_u64(std::vector<std::uint8_t>* out, std::uint64_t value) {
  out->push_back(0xcf);
  for (int shift = 56; shift >= 0; shift -= 8) {
    out->push_back(static_cast<std::uint8_t>((value >> shift) & 0xffu));
  }
}

std::vector<std::uint8_t> encode_span_pin_body(
  const std::string& source_object,
  std::uint64_t source_offset,
  std::uint64_t source_length
) {
  std::vector<std::uint8_t> body;
  body.reserve(64 + source_object.size());
  body.push_back(0x82); // { aggregation: "span", span: { ... } }
  append_msgpack_string(&body, "aggregation");
  append_msgpack_string(&body, "span");
  append_msgpack_string(&body, "span");
  body.push_back(0x83);
  append_msgpack_string(&body, "source_object");
  append_msgpack_string(&body, source_object);
  append_msgpack_string(&body, "offset");
  append_msgpack_u64(&body, source_offset);
  append_msgpack_string(&body, "length");
  append_msgpack_u64(&body, source_length);
  return body;
}

std::vector<std::uint8_t> encode_linked_pin_body(const std::string& source_object) {
  std::vector<std::uint8_t> body;
  body.reserve(48 + source_object.size());
  body.push_back(0x82); // { aggregation: "linked", linked: { ... } }
  append_msgpack_string(&body, "aggregation");
  append_msgpack_string(&body, "linked");
  append_msgpack_string(&body, "linked");
  body.push_back(0x81);
  append_msgpack_string(&body, "source_object");
  append_msgpack_string(&body, source_object);
  return body;
}

bool read_msgpack_map_size(
  const std::uint8_t* data,
  std::size_t length,
  std::size_t* cursor,
  std::uint32_t* out
) {
  if (!data || !cursor || !out || *cursor >= length) return false;
  const std::uint8_t tag = data[(*cursor)++];
  if ((tag & 0xf0u) == 0x80u) {
    *out = tag & 0x0fu;
    return true;
  }
  if (tag == 0xde) {
    if (length - *cursor < 2) return false;
    *out = (static_cast<std::uint32_t>(data[*cursor]) << 8) | data[*cursor + 1];
    *cursor += 2;
    return true;
  }
  if (tag == 0xdf) {
    if (length - *cursor < 4) return false;
    *out = (static_cast<std::uint32_t>(data[*cursor]) << 24) |
      (static_cast<std::uint32_t>(data[*cursor + 1]) << 16) |
      (static_cast<std::uint32_t>(data[*cursor + 2]) << 8) |
      data[*cursor + 3];
    *cursor += 4;
    return true;
  }
  return false;
}

bool read_msgpack_string(
  const std::uint8_t* data,
  std::size_t length,
  std::size_t* cursor,
  std::string* out
) {
  if (!data || !cursor || !out || *cursor >= length) return false;
  const std::uint8_t tag = data[(*cursor)++];
  std::uint32_t size = 0;
  if ((tag & 0xe0u) == 0xa0u) {
    size = tag & 0x1fu;
  } else if (tag == 0xd9) {
    if (length - *cursor < 1) return false;
    size = data[(*cursor)++];
  } else if (tag == 0xda) {
    if (length - *cursor < 2) return false;
    size = (static_cast<std::uint32_t>(data[*cursor]) << 8) | data[*cursor + 1];
    *cursor += 2;
  } else if (tag == 0xdb) {
    if (length - *cursor < 4) return false;
    size = (static_cast<std::uint32_t>(data[*cursor]) << 24) |
      (static_cast<std::uint32_t>(data[*cursor + 1]) << 16) |
      (static_cast<std::uint32_t>(data[*cursor + 2]) << 8) |
      data[*cursor + 3];
    *cursor += 4;
  } else {
    return false;
  }
  if (length - *cursor < size) return false;
  out->assign(reinterpret_cast<const char*>(data + *cursor), size);
  *cursor += size;
  return true;
}

bool read_msgpack_u64(
  const std::uint8_t* data,
  std::size_t length,
  std::size_t* cursor,
  std::uint64_t* out
) {
  if (!data || !cursor || !out || *cursor >= length) return false;
  const std::uint8_t tag = data[(*cursor)++];
  if (tag <= 0x7f) {
    *out = tag;
    return true;
  }
  if (tag == 0xcc) {
    if (length - *cursor < 1) return false;
    *out = data[(*cursor)++];
    return true;
  }
  if (tag == 0xcd) {
    if (length - *cursor < 2) return false;
    *out = (static_cast<std::uint64_t>(data[*cursor]) << 8) | data[*cursor + 1];
    *cursor += 2;
    return true;
  }
  if (tag == 0xce) {
    if (length - *cursor < 4) return false;
    *out = (static_cast<std::uint64_t>(data[*cursor]) << 24) |
      (static_cast<std::uint64_t>(data[*cursor + 1]) << 16) |
      (static_cast<std::uint64_t>(data[*cursor + 2]) << 8) |
      data[*cursor + 3];
    *cursor += 4;
    return true;
  }
  if (tag == 0xcf) {
    if (length - *cursor < 8) return false;
    *out = read_u64be(data + *cursor);
    *cursor += 8;
    return true;
  }
  return false;
}

ocl_pinlib_status_code decode_span_body(
  const std::uint8_t* body,
  std::size_t body_length,
  Aggregation* out,
  ocl_pinlib_error* error
) {
  if (!body || body_length == 0 || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span pin body is missing");
  }
  std::size_t cursor = 0;
  std::uint32_t outer_count = 0;
  if (!read_msgpack_map_size(body, body_length, &cursor, &outer_count) || outer_count != 2) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span pin body must have aggregation and span entries");
  }

  Aggregation aggregation{};
  aggregation.value = OCL_PINLIB_AGGREGATION_SPAN;
  bool saw_aggregation = false;
  bool saw_span = false;
  bool saw_source = false;
  bool saw_offset = false;
  bool saw_length = false;
  for (std::uint32_t outer_index = 0; outer_index < outer_count; outer_index += 1) {
    std::string key;
    if (!read_msgpack_string(body, body_length, &cursor, &key)) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span pin body key is invalid");
    }
    if (key == "aggregation") {
      std::string value;
      if (!read_msgpack_string(body, body_length, &cursor, &value) || value != "span") {
        return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span pin aggregation value is invalid");
      }
      saw_aggregation = true;
      continue;
    }
    if (key != "span") {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span pin body field is unknown");
    }

    std::uint32_t inner_count = 0;
    if (!read_msgpack_map_size(body, body_length, &cursor, &inner_count)) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span aggregation must be a map");
    }
    saw_span = true;
    for (std::uint32_t index = 0; index < inner_count; index += 1) {
      std::string field;
      if (!read_msgpack_string(body, body_length, &cursor, &field)) {
        return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span aggregation field key is invalid");
      }
      if (field == "source_object") {
        if (!read_msgpack_string(body, body_length, &cursor, &aggregation.source_object)) {
          return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span source_object is invalid");
        }
        saw_source = true;
      } else if (field == "offset") {
        if (!read_msgpack_u64(body, body_length, &cursor, &aggregation.source_offset)) {
          return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span offset is invalid");
        }
        saw_offset = true;
      } else if (field == "length") {
        if (!read_msgpack_u64(body, body_length, &cursor, &aggregation.source_length)) {
          return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span length is invalid");
        }
        saw_length = true;
      } else {
        return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span aggregation field is unknown");
      }
    }
  }
  if (cursor != body_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span pin body has trailing bytes");
  }
  if (!saw_aggregation || !saw_span || !saw_source || !saw_offset || !saw_length || aggregation.source_object.empty()) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span aggregation is incomplete");
  }
  if (aggregation.source_object.find('\0') != std::string::npos) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span source_object contains NUL");
  }
  if (aggregation.source_length > std::numeric_limits<std::uint64_t>::max() - aggregation.source_offset) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "span offset and length overflow");
  }
  *out = std::move(aggregation);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code decode_linked_body(
  const std::uint8_t* body,
  std::size_t body_length,
  Aggregation* out,
  ocl_pinlib_error* error
) {
  if (!body || body_length == 0 || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked pin body is missing");
  }
  std::size_t cursor = 0;
  std::uint32_t outer_count = 0;
  if (!read_msgpack_map_size(body, body_length, &cursor, &outer_count) || outer_count != 2) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked pin body must have aggregation and linked entries");
  }

  Aggregation aggregation{};
  aggregation.value = OCL_PINLIB_AGGREGATION_LINKED;
  bool saw_aggregation = false;
  bool saw_linked = false;
  bool saw_source = false;
  for (std::uint32_t outer_index = 0; outer_index < outer_count; outer_index += 1) {
    std::string key;
    if (!read_msgpack_string(body, body_length, &cursor, &key)) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked pin body key is invalid");
    }
    if (key == "aggregation") {
      std::string value;
      if (!read_msgpack_string(body, body_length, &cursor, &value) || value != "linked") {
        return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked pin aggregation value is invalid");
      }
      saw_aggregation = true;
      continue;
    }
    if (key != "linked") {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked pin body field is unknown");
    }
    std::uint32_t inner_count = 0;
    if (!read_msgpack_map_size(body, body_length, &cursor, &inner_count) || inner_count != 1) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked aggregation must be a one-field map");
    }
    saw_linked = true;
    std::string field;
    if (!read_msgpack_string(body, body_length, &cursor, &field) || field != "source_object") {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked aggregation field key is invalid");
    }
    if (!read_msgpack_string(body, body_length, &cursor, &aggregation.source_object)) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked source_object is invalid");
    }
    saw_source = true;
  }
  if (cursor != body_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked pin body has trailing bytes");
  }
  if (!saw_aggregation || !saw_linked || !saw_source || aggregation.source_object.empty()) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked aggregation is incomplete");
  }
  if (aggregation.source_object.find('\0') != std::string::npos) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked source_object contains NUL");
  }
  *out = std::move(aggregation);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code decode_pin_aggregation(
  const ocl_pinlib_pin_prefix_v1& prefix,
  const MDB_val& pin_value,
  Aggregation* out,
  ocl_pinlib_error* error
) {
  if (!out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "aggregation output is required");
  }
  *out = {};
  if (is_contiguous_aggregation(prefix.aggregation)) {
    out->value = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (is_absent_aggregation(prefix.aggregation)) {
    out->value = OCL_PINLIB_AGGREGATION_ABSENT;
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (!is_span_aggregation(prefix.aggregation) && !is_linked_aggregation(prefix.aggregation)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "pin aggregation is invalid");
  }
  if (pin_value.mv_size < prefix.body_offset ||
      prefix.body_length > pin_value.mv_size - prefix.body_offset) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "pin body range is invalid");
  }
  const auto* bytes = static_cast<const std::uint8_t*>(pin_value.mv_data) + prefix.body_offset;
  auto rc = is_span_aggregation(prefix.aggregation) ?
    decode_span_body(bytes, prefix.body_length, out, error) :
    decode_linked_body(bytes, prefix.body_length, out, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

void reset_material_scan_item(ocl_pinlib_material_scan_item_v1* out) {
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_material_scan_item_v1);
  reset_material_inspect(&out->material);
}

void reset_gc_plan_item(ocl_pinlib_gc_plan_item_v1* out) {
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_gc_plan_item_v1);
  reset_material_inspect(&out->material);
}

void reset_reverse_audit_item(ocl_pinlib_reverse_audit_item_v1* out) {
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_reverse_audit_item_v1);
  out->reason = OCL_PINLIB_REVERSE_AUDIT_REASON_NONE;
  out->aggregation = OCL_PINLIB_AGGREGATION_NONE;
  reset_material_inspect(&out->target_material);
  reset_material_inspect(&out->source_material);
}

void reset_reverse_rebuild_result(ocl_pinlib_reverse_rebuild_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_reverse_rebuild_result_v1);
}

void reset_gc_execute_result(ocl_pinlib_gc_execute_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_gc_execute_result_v1);
}

void reset_material_delete_result(ocl_pinlib_material_delete_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_material_delete_result_v1);
}

void reset_material_closure_delete_result(ocl_pinlib_material_closure_delete_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_material_closure_delete_result_v1);
}

void reset_linked_dependants_relink_result(ocl_pinlib_linked_dependants_relink_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_linked_dependants_relink_result_v1);
}

void reset_material_summary(ocl_pinlib_material_summary_v1* out) {
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_material_summary_v1);
}

void reset_material_read_result(ocl_pinlib_material_read_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_material_read_result_v1);
}

void reset_material_read_begin_result(ocl_pinlib_material_read_result_v1* out) {
  reset_material_read_result(out);
}

void reset_material_read_at_result(ocl_pinlib_material_read_result_v1* out) {
  reset_material_read_result(out);
}

void reset_value_read_result(ocl_pinlib_value_read_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_value_read_result_v1);
}

void reset_absent_material_publish_result(ocl_pinlib_absent_material_publish_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_absent_material_publish_result_v1);
}

void reset_lock(ocl_pinlib_lock_v1* out) {
  *out = {};
  out->version = OCL_PINLIB_NATIVE_LOCK_HEADER_VERSION;
  out->size = sizeof(ocl_pinlib_lock_v1);
}

void reset_lock_plan_item(ocl_pinlib_lock_plan_item_v1* out) {
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_lock_plan_item_v1);
  reset_lock(&out->lock);
}

void reset_lock_cleanup_result(ocl_pinlib_lock_cleanup_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_lock_cleanup_result_v1);
}

void reset_blob_commit_result(ocl_pinlib_blob_commit_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_blob_commit_result_v1);
}

void reset_blob_commit_batch_result(ocl_pinlib_blob_commit_batch_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_blob_commit_batch_result_v1);
}

void reset_span_publish_result(ocl_pinlib_span_publish_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_span_publish_result_v1);
}

void reset_span_publish_batch_result(ocl_pinlib_span_publish_batch_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_span_publish_batch_result_v1);
}

void reset_linked_publish_result(ocl_pinlib_linked_publish_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_linked_publish_result_v1);
}

void reset_material_write_begin_result(ocl_pinlib_material_write_begin_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_material_write_begin_result_v1);
}

void reset_material_write_bytes_result(ocl_pinlib_material_write_bytes_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_material_write_bytes_result_v1);
}

void reset_material_write_finish_result(ocl_pinlib_material_write_finish_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_material_write_finish_result_v1);
}

void reset_material_write_abort_result(ocl_pinlib_material_write_abort_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_material_write_abort_result_v1);
}

void reset_chunked_write_begin_result(ocl_pinlib_chunked_write_begin_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_chunked_write_begin_result_v1);
}

void reset_chunked_write_chunk_result(ocl_pinlib_chunked_write_chunk_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_chunked_write_chunk_result_v1);
}

void reset_chunked_write_finish_result(ocl_pinlib_chunked_write_finish_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_chunked_write_finish_result_v1);
}

void reset_chunked_write_abort_result(ocl_pinlib_chunked_write_abort_result_v1* out) {
  if (!out) return;
  *out = {};
  out->version = OCL_PINLIB_ABI_VERSION;
  out->size = sizeof(ocl_pinlib_chunked_write_abort_result_v1);
}

bool lock_id_matches(
  const ocl_pinlib_lock_v1& lock,
  const std::uint8_t* lock_id,
  std::size_t lock_id_length
) {
  return lock.lock_id &&
    lock.lock_id_length == lock_id_length &&
    std::memcmp(lock.lock_id, lock_id, lock_id_length) == 0;
}

bool material_has_decoded_pin(const ocl_pinlib_material_inspect_v1& material) {
  return material.pin.version == OCL_PINLIB_NATIVE_PIN_HEADER_VERSION &&
    material.pin.size >= sizeof(ocl_pinlib_pin_prefix_v1);
}

ocl_pinlib_gc_reason gc_reason_for_material(
  const ocl_pinlib_material_inspect_v1& material
) {
  if (material.status == OCL_PINLIB_MATERIAL_CORRUPT &&
      material.reason == OCL_PINLIB_MATERIAL_REASON_INVALID_PIN) {
    return OCL_PINLIB_GC_REASON_INVALID_PIN;
  }
  if (material.status == OCL_PINLIB_MATERIAL_CORRUPT ||
      material.pin.state == OCL_PINLIB_PIN_CORRUPT) {
    return OCL_PINLIB_GC_REASON_CORRUPT;
  }
  if (material.pin.state == OCL_PINLIB_PIN_RELEASED) {
    return OCL_PINLIB_GC_REASON_RELEASED;
  }
  if (material.status == OCL_PINLIB_MATERIAL_INCOMPLETE &&
      material.reason == OCL_PINLIB_MATERIAL_REASON_SOURCE_ABSENT) {
    return OCL_PINLIB_GC_REASON_NONE;
  }
  if (material.status == OCL_PINLIB_MATERIAL_INCOMPLETE) {
    return OCL_PINLIB_GC_REASON_INCOMPLETE;
  }
  if (material.is_expired) {
    return OCL_PINLIB_GC_REASON_EXPIRED;
  }
  return OCL_PINLIB_GC_REASON_NONE;
}

void fill_gc_plan_item(
  ocl_pinlib_gc_plan_item_v1* out,
  const ocl_pinlib_material_scan_item_v1& scan_item,
  ocl_pinlib_gc_reason reason,
  std::uint64_t target_value_length
) {
  reset_gc_plan_item(out);
  out->object = scan_item.object;
  out->object_length = scan_item.object_length;
  out->target_key = scan_item.object;
  out->target_key_length = scan_item.object_length;
  out->reason = reason;
  out->target = OCL_PINLIB_GC_TARGET_PIN;
  out->material = scan_item.material;
  out->delete_pin = 1;
  out->target_value_length = target_value_length;

  if (!material_has_decoded_pin(scan_item.material)) return;
  out->delete_head = 1;
  out->planned_byte_length = scan_item.material.pin.byte_length;
  out->planned_payload_length = scan_item.material.pin.payload_length;
  if (scan_item.material.is_contiguous) {
    out->delete_chunk_count = scan_item.material.pin.chunk_count;
  }
}

GcPlanPhase next_gc_phase(GcPlanPhase phase) {
  switch (phase) {
    case GcPlanPhase::Pins: return GcPlanPhase::Head;
    case GcPlanPhase::Head: return GcPlanPhase::Chnk;
    case GcPlanPhase::Chnk: return GcPlanPhase::Done;
    case GcPlanPhase::Done: return GcPlanPhase::Done;
  }
  return GcPlanPhase::Done;
}

ocl_pinlib_gc_reason orphan_reason_for_gc_phase(GcPlanPhase phase) {
  switch (phase) {
    case GcPlanPhase::Head: return OCL_PINLIB_GC_REASON_ORPHAN_HEAD;
    case GcPlanPhase::Chnk: return OCL_PINLIB_GC_REASON_ORPHAN_CHUNK;
    case GcPlanPhase::Pins:
    case GcPlanPhase::Done: return OCL_PINLIB_GC_REASON_NONE;
  }
  return OCL_PINLIB_GC_REASON_NONE;
}

ocl_pinlib_gc_target target_for_gc_phase(GcPlanPhase phase) {
  switch (phase) {
    case GcPlanPhase::Pins: return OCL_PINLIB_GC_TARGET_PIN;
    case GcPlanPhase::Head: return OCL_PINLIB_GC_TARGET_HEAD;
    case GcPlanPhase::Chnk: return OCL_PINLIB_GC_TARGET_CHNK;
    case GcPlanPhase::Done: return OCL_PINLIB_GC_TARGET_NONE;
  }
  return OCL_PINLIB_GC_TARGET_NONE;
}

bool known_gc_reason(std::uint32_t reason) {
  return reason == OCL_PINLIB_GC_REASON_EXPIRED ||
    reason == OCL_PINLIB_GC_REASON_RELEASED ||
    reason == OCL_PINLIB_GC_REASON_CORRUPT ||
    reason == OCL_PINLIB_GC_REASON_INVALID_PIN ||
    reason == OCL_PINLIB_GC_REASON_INCOMPLETE ||
    reason == OCL_PINLIB_GC_REASON_ORPHAN_HEAD ||
    reason == OCL_PINLIB_GC_REASON_ORPHAN_CHUNK;
}

bool known_gc_target(std::uint32_t target) {
  return target == OCL_PINLIB_GC_TARGET_PIN ||
    target == OCL_PINLIB_GC_TARGET_HEAD ||
    target == OCL_PINLIB_GC_TARGET_CHNK;
}

bool gc_reason_matches_target(std::uint32_t reason, std::uint32_t target) {
  if (target == OCL_PINLIB_GC_TARGET_PIN) {
    return reason == OCL_PINLIB_GC_REASON_EXPIRED ||
      reason == OCL_PINLIB_GC_REASON_RELEASED ||
      reason == OCL_PINLIB_GC_REASON_CORRUPT ||
      reason == OCL_PINLIB_GC_REASON_INVALID_PIN ||
      reason == OCL_PINLIB_GC_REASON_INCOMPLETE;
  }
  if (target == OCL_PINLIB_GC_TARGET_HEAD) return reason == OCL_PINLIB_GC_REASON_ORPHAN_HEAD;
  if (target == OCL_PINLIB_GC_TARGET_CHNK) return reason == OCL_PINLIB_GC_REASON_ORPHAN_CHUNK;
  return false;
}

void material_dbi_set_get(
  const MaterialDbiSet& dbis,
  GcPlanPhase phase,
  MDB_dbi* dbi,
  bool* available
) {
  if (phase == GcPlanPhase::Head) {
    *dbi = dbis.head;
    *available = dbis.head_available;
  } else if (phase == GcPlanPhase::Chnk) {
    *dbi = dbis.chnk;
    *available = dbis.chnk_available;
  } else {
    *dbi = 0;
    *available = false;
  }
}

MaterialDbiSet material_dbi_set_from_handle(const EnvHandle& handle) {
  MaterialDbiSet dbis{};
  dbis.head = handle.head;
  dbis.chnk = handle.chnk;
  dbis.head_available = handle.head_available;
  dbis.chnk_available = handle.chnk_available;
  return dbis;
}

ocl_pinlib_status_code require_cached_dbi(
  bool available,
  const char* name,
  ocl_pinlib_error* error
) {
  if (available) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, std::string(name) + " DBI is missing");
}

ocl_pinlib_status_code material_dbi_for_phase(
  MDB_txn*,
  const MaterialDbiSet* dbis,
  GcPlanPhase phase,
  MDB_dbi* dbi,
  bool* available,
  ocl_pinlib_error* error
) {
  if (!dbi || !available) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material DBI outputs are required");
  }
  if (!dbis) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "cached material DBI set is required");
  }
  material_dbi_set_get(*dbis, phase, dbi, available);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

bool parse_chunk_key(const MDB_val& key, std::size_t* object_length, std::uint32_t* chunk_number) {
  if (!object_length || !chunk_number || key.mv_size == 0) return false;
  const auto* data = static_cast<const char*>(key.mv_data);
  for (std::size_t offset = key.mv_size; offset > 0; offset -= 1) {
    if (data[offset - 1] != '\0') continue;
    const std::size_t suffix_offset = offset;
    const std::size_t suffix_length = key.mv_size - suffix_offset;
    if (offset - 1 == 0 || suffix_length < 6) return false;

    std::uint64_t parsed = 0;
    for (std::size_t index = suffix_offset; index < key.mv_size; index += 1) {
      if (data[index] < '0' || data[index] > '9') return false;
      parsed = (parsed * 10u) + static_cast<std::uint64_t>(data[index] - '0');
      if (parsed > std::numeric_limits<std::uint32_t>::max()) return false;
    }
    *object_length = offset - 1;
    *chunk_number = static_cast<std::uint32_t>(parsed);
    return true;
  }
  return false;
}

ocl_pinlib_status_code cursor_next_with_prefix(
  MDB_cursor* cursor,
  bool* started,
  const std::string& prefix,
  MDB_val* key,
  MDB_val* value,
  bool* done,
  ocl_pinlib_error* error
) {
  if (!cursor || !started || !key || !value || !done) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "cursor scan arguments are required");
  }
  *done = false;
  int rc = MDB_SUCCESS;
  if (!*started) {
    *started = true;
    if (prefix.empty()) {
      rc = mdb_cursor_get(cursor, key, value, MDB_FIRST);
    } else {
      key->mv_size = prefix.size();
      key->mv_data = const_cast<char*>(prefix.data());
      rc = mdb_cursor_get(cursor, key, value, MDB_SET_RANGE);
    }
  } else {
    rc = mdb_cursor_get(cursor, key, value, MDB_NEXT);
  }

  if (rc == MDB_NOTFOUND) {
    *done = true;
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_get", rc);
  if (!key_starts_with(*key, prefix)) {
    *done = true;
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code pin_exists_for_object(
  MDB_txn* txn,
  bool pins_available,
  MDB_dbi pins,
  const void* object,
  std::size_t object_length,
  bool* exists,
  ocl_pinlib_error* error
) {
  if (!exists) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "exists out is required");
  }
  *exists = false;
  if (!pins_available) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  MDB_val key{};
  key.mv_size = object_length;
  key.mv_data = const_cast<void*>(object);
  MDB_val value{};
  const int rc = mdb_get(txn, pins, &key, &value);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pins)", rc);
  *exists = true;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code active_lock_exists_for_object(
  MDB_txn* txn,
  bool locks_available,
  MDB_dbi locks,
  const void* object,
  std::size_t object_length,
  std::uint64_t now_ms,
  bool* exists,
  ocl_pinlib_error* error
) {
  if (!exists) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "exists out is required");
  }
  *exists = false;
  if (!locks_available) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  const auto lock_key_storage = lock_key_bytes(object, object_length);
  MDB_val key = key_from_vector(lock_key_storage);
  MDB_val value{};
  const int rc = mdb_get(txn, locks, &key, &value);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pins/lock)", rc);

  ocl_pinlib_lock_v1 lock{};
  ocl_pinlib_error decode_error{};
  const auto decode_rc = ocl_pinlib_decode_lock_v1(
    static_cast<const std::uint8_t*>(value.mv_data),
    value.mv_size,
    now_ms,
    &lock,
    &decode_error
  );
  ocl_pinlib_error_clear(&decode_error);
  if (decode_rc == OCL_PINLIB_STATUS_OK && !lock.is_expired) *exists = true;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code chunk_is_referenced_by_pin(
  MDB_txn* txn,
  bool pins_available,
  MDB_dbi pins,
  const void* object,
  std::size_t object_length,
  std::uint32_t chunk_number,
  bool* referenced,
  ocl_pinlib_error* error
) {
  if (!referenced) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "referenced out is required");
  }
  *referenced = false;
  if (!pins_available) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  MDB_val key{};
  key.mv_size = object_length;
  key.mv_data = const_cast<void*>(object);
  MDB_val value{};
  const int rc = mdb_get(txn, pins, &key, &value);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pins)", rc);

  ocl_pinlib_pin_prefix_v1 prefix{};
  ocl_pinlib_error decode_error{};
  const auto decode_rc = ocl_pinlib_decode_pin_prefix_v1(
    static_cast<const std::uint8_t*>(value.mv_data),
    value.mv_size,
    &prefix,
    &decode_error
  );
  ocl_pinlib_error_clear(&decode_error);
  if (decode_rc != OCL_PINLIB_STATUS_OK || !ocl_pinlib_pin_is_contiguous(&prefix)) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  *referenced = chunk_number < prefix.chunk_count;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

void fill_gc_orphan_plan_item(
  ocl_pinlib_gc_plan_item_v1* out,
  const std::string& object_name,
  const MDB_val& target_key,
  const MDB_val& target_value,
  ocl_pinlib_gc_reason reason,
  ocl_pinlib_gc_target target
) {
  reset_gc_plan_item(out);
  out->object = reinterpret_cast<const std::uint8_t*>(object_name.data());
  out->object_length = object_name.size();
  out->target_key = static_cast<const std::uint8_t*>(target_key.mv_data);
  out->target_key_length = target_key.mv_size;
  out->reason = reason;
  out->target = target;
  out->material.status = OCL_PINLIB_MATERIAL_MISSING;
  out->material.reason = OCL_PINLIB_MATERIAL_REASON_MISSING_PIN;
  out->target_value_length = static_cast<std::uint64_t>(target_value.mv_size);

  if (target == OCL_PINLIB_GC_TARGET_HEAD) {
    out->delete_head = 1;
  } else if (target == OCL_PINLIB_GC_TARGET_CHNK) {
    out->delete_chunk_count = 1;
    out->planned_payload_length = static_cast<std::uint64_t>(target_value.mv_size);
  }
}

void fill_lock_plan_item(
  ocl_pinlib_lock_plan_item_v1* out,
  const std::string& object_name,
  const MDB_val& value,
  ocl_pinlib_lock_plan_reason reason,
  const ocl_pinlib_lock_v1* lock
) {
  reset_lock_plan_item(out);
  out->object = reinterpret_cast<const std::uint8_t*>(object_name.data());
  out->object_length = object_name.size();
  out->reason = reason;
  if (lock) out->lock = *lock;
  out->delete_lock = 1;
  out->target_value_length = static_cast<std::uint64_t>(value.mv_size);
}

void fill_material_prefix_facts(
  ocl_pinlib_material_inspect_v1* out,
  const ocl_pinlib_pin_prefix_v1& prefix,
  std::uint64_t now_ms
) {
  out->pin = prefix;
  out->payload_length = prefix.payload_length;
  out->is_contiguous = ocl_pinlib_pin_is_contiguous(&prefix);
  out->is_span = ocl_pinlib_pin_is_span(&prefix);
  out->is_linked = ocl_pinlib_pin_is_linked(&prefix);
  out->aggregation = known_aggregation(prefix.aggregation) ?
    static_cast<std::uint32_t>(prefix.aggregation) :
    OCL_PINLIB_AGGREGATION_NONE;
  out->status = OCL_PINLIB_MATERIAL_UNVALIDATED;
  out->reason = OCL_PINLIB_MATERIAL_REASON_NONE;
  if (now_ms != 0 && prefix.expires_at_ms != 0 && prefix.expires_at_ms <= now_ms) {
    out->is_expired = 1;
  }
}

ocl_pinlib_status_code required_chunk_count_impl(
  std::uint64_t payload_length,
  std::uint32_t* out,
  ocl_pinlib_error* error
) {
  if (!out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "out chunk_count is required");
  }
  if (payload_length == 0) {
    *out = 0;
    return OCL_PINLIB_STATUS_OK;
  }
  const std::uint64_t chunk_count =
    (payload_length / OCL_PINLIB_CHUNK_SIZE) +
    static_cast<std::uint64_t>((payload_length % OCL_PINLIB_CHUNK_SIZE) != 0);
  if (chunk_count > std::numeric_limits<std::uint32_t>::max()) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "payload requires too many chunks");
  }
  *out = static_cast<std::uint32_t>(chunk_count);
  return OCL_PINLIB_STATUS_OK;
}

std::uint64_t expected_chunk_length(
  std::uint64_t payload_length,
  std::uint32_t chunk_count,
  std::uint32_t chunk_number
) {
  if (chunk_count == 0 || chunk_number >= chunk_count) return 0;
  const std::uint64_t prior_payload_bytes =
    static_cast<std::uint64_t>(chunk_number) * OCL_PINLIB_CHUNK_SIZE;
  if (chunk_number + 1 == chunk_count) return payload_length - prior_payload_bytes;
  return OCL_PINLIB_CHUNK_SIZE;
}

ocl_pinlib_status_code validate_prefix(
  const ocl_pinlib_pin_prefix_v1& prefix,
  ocl_pinlib_error* error
) {
  if (!known_state(prefix.state)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "unknown pin state");
  }
  if (!known_aggregation(prefix.aggregation)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "unknown native pin aggregation");
  }
  if (prefix.flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "unknown native pin flags are set");
  }
  if (prefix.byte_length < prefix.header_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "pin byte_length is smaller than header_length");
  }

  const bool chunked = is_contiguous_aggregation(prefix.aggregation);

  if (chunked) {
    std::uint32_t expected = 0;
    const auto rc = required_chunk_count_impl(prefix.payload_length, &expected, error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (prefix.chunk_count != expected) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "chunk_count does not match payload_length");
    }
  } else if (prefix.chunk_count != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "non-contiguous pin chunk_count must be zero");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_lock(
  const ocl_pinlib_lock_v1& lock,
  ocl_pinlib_error* error
) {
  if (lock.flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_LOCK, "unknown native lock flag bits are set");
  }
  if (lock.created_at_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_LOCK, "native lock created_at_ms is required");
  }
  if (lock.expires_at_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_LOCK, "native lock expires_at_ms is required");
  }
  if (lock.expires_at_ms <= lock.created_at_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_LOCK, "native lock expires_at_ms must be after created_at_ms");
  }
  if (!lock.lock_id || lock.lock_id_length < OCL_PINLIB_MIN_LOCK_ID_SIZE) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_LOCK, "native lock_id must be at least 128 bits");
  }
  if (lock.lock_id_length > std::numeric_limits<std::uint32_t>::max()) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_LOCK, "native lock_id is too large");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_blob_commit_options(
  const ocl_pinlib_blob_commit_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "single-shot commit options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_blob_commit_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported single-shot commit options version or size");
  }
  if (!options->object || options->object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "single-shot commit object key is required");
  }
  if (options->head_length != 0 && !options->head) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "single-shot commit head bytes are missing");
  }
  if (options->payload_length != 0 && !options->payload) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "single-shot commit payload bytes are missing");
  }
  if (!options->lock_id || options->lock_id_length < OCL_PINLIB_MIN_LOCK_ID_SIZE) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "single-shot commit lock_id must be at least 128 bits");
  }
  const std::uint32_t known_flags = OCL_PINLIB_WRITE_OVERWRITE;
  if ((options->flags & ~known_flags) != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown single-shot commit option flags are set");
  }
  if (options->now_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "single-shot commit now_ms is required");
  }
  if (options->lock_expires_at_ms <= options->now_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "single-shot commit lock must expire after now_ms");
  }
  if (options->pin_created_at_ms == 0 || options->pin_updated_at_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "single-shot commit pin timestamps are required");
  }
  if (options->pin_updated_at_ms < options->pin_created_at_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "pin updated_at_ms is before created_at_ms");
  }
  if (options->pin_expires_at_ms != 0 &&
      options->pin_expires_at_ms <= options->pin_updated_at_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "pin expires_at_ms must be after updated_at_ms");
  }
  if (options->head_length > std::numeric_limits<std::uint32_t>::max()) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "single-shot commit head is too large");
  }
  if (options->payload_length > std::numeric_limits<std::uint64_t>::max() - options->head_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "single-shot commit byte length overflows u64");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_blob_commit_batch_options(
  const ocl_pinlib_blob_commit_batch_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "batch commit options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_blob_commit_batch_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported batch commit options version or size");
  }
  if (options->item_count != 0 && !options->items) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "batch commit items are missing");
  }
  if (options->results && options->results_count < options->item_count) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "batch commit result array is too short");
  }
  if (!options->results && options->results_count != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "batch commit result count requires result array");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown batch commit option flags are set");
  }
  for (std::size_t i = 0; i < options->item_count; ++i) {
    const auto rc = validate_blob_commit_options(&options->items[i], error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_reader_commit_options(
  const ocl_pinlib_reader_commit_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader commit options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_reader_commit_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported reader commit options version or size");
  }
  if (!options->object || options->object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader commit object key is required");
  }
  if (options->head_length != 0 && !options->head) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader commit head bytes are missing");
  }
  if (options->payload_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader commit payload must be non-empty");
  }
  if (!options->read_at) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader commit read_at callback is required");
  }
  if (!options->lock_id || options->lock_id_length < OCL_PINLIB_MIN_LOCK_ID_SIZE) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader commit lock_id must be at least 128 bits");
  }
  const std::uint32_t known_flags = OCL_PINLIB_WRITE_OVERWRITE;
  if ((options->flags & ~known_flags) != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown reader commit option flags are set");
  }
  if (options->now_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader commit now_ms is required");
  }
  if (options->lock_expires_at_ms <= options->now_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader commit lock must expire after now_ms");
  }
  if (options->pin_created_at_ms == 0 || options->pin_updated_at_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader commit pin timestamps are required");
  }
  if (options->pin_updated_at_ms < options->pin_created_at_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "pin updated_at_ms is before created_at_ms");
  }
  if (options->pin_expires_at_ms != 0 &&
      options->pin_expires_at_ms <= options->pin_updated_at_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "pin expires_at_ms must be after updated_at_ms");
  }
  if (options->head_length > std::numeric_limits<std::uint32_t>::max()) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader commit head is too large");
  }
  if (options->payload_length > std::numeric_limits<std::uint64_t>::max() - options->head_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader commit byte length overflows u64");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_reader_commit_batch_options(
  const ocl_pinlib_reader_commit_batch_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader batch commit options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_reader_commit_batch_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported reader batch commit options version or size");
  }
  if (options->item_count != 0 && !options->items) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader batch commit items are missing");
  }
  if (options->results && options->results_count < options->item_count) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader batch commit result array is too short");
  }
  if (!options->results && options->results_count != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader batch commit result count requires result array");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown reader batch commit option flags are set");
  }
  for (std::size_t i = 0; i < options->item_count; ++i) {
    const auto rc = validate_reader_commit_options(&options->items[i], error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_span_publish_options(
  const ocl_pinlib_span_publish_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < kSpanPublishOptionsSizeBeforePayloadLength) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported span publish options version or size");
  }
  if (!options->object || options->object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish object key is required");
  }
  if (!options->source_object || options->source_object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish source object is required");
  }
  if (std::memchr(options->source_object, '\0', options->source_object_length)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish source object contains NUL");
  }
  if (options->head_length != 0 && !options->head) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish head bytes are missing");
  }
  if (!options->lock_id || options->lock_id_length < OCL_PINLIB_MIN_LOCK_ID_SIZE) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish lock_id must be at least 128 bits");
  }
  const std::uint32_t known_flags = OCL_PINLIB_WRITE_OVERWRITE;
  if ((options->flags & ~known_flags) != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown span publish option flags are set");
  }
  if (options->now_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish now_ms is required");
  }
  if (options->lock_expires_at_ms <= options->now_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish lock must expire after now_ms");
  }
  if (options->pin_created_at_ms == 0 || options->pin_updated_at_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish pin timestamps are required");
  }
  if (options->pin_updated_at_ms < options->pin_created_at_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish pin updated_at_ms is before created_at_ms");
  }
  if (options->pin_expires_at_ms != 0 &&
      options->pin_expires_at_ms <= options->pin_updated_at_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish pin expires_at_ms must be after updated_at_ms");
  }
  if (options->head_length > std::numeric_limits<std::uint32_t>::max()) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish head is too large");
  }
  if (options->source_length > std::numeric_limits<std::uint64_t>::max() - options->source_offset) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish offset and length overflow");
  }
  const std::uint64_t payload_length =
    options->size >= sizeof(ocl_pinlib_span_publish_options) && options->payload_length != 0 ?
      options->payload_length :
      options->source_length;
  if (payload_length > options->source_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish payload length exceeds source length");
  }
  if (payload_length > std::numeric_limits<std::uint64_t>::max() - options->head_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish byte length overflows u64");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_span_publish_batch_options(
  const ocl_pinlib_span_publish_batch_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish batch options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_span_publish_batch_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported span publish batch options version or size");
  }
  if (options->item_count != 0 && !options->items) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish batch items are missing");
  }
  if (options->results && options->results_count < options->item_count) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish batch result array is too short");
  }
  if (!options->results && options->results_count != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span publish batch result count requires result array");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown span publish batch option flags are set");
  }
  for (std::size_t i = 0; i < options->item_count; ++i) {
    const auto rc = validate_span_publish_options(&options->items[i], error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
  }
  return OCL_PINLIB_STATUS_OK;
}

std::uint64_t span_publish_payload_length(const ocl_pinlib_span_publish_options* options) {
  if (options->size >= sizeof(ocl_pinlib_span_publish_options) &&
      options->payload_length != 0) {
    return options->payload_length;
  }
  return options->source_length;
}

std::uint64_t material_write_planned_payload_length(
  const ocl_pinlib_material_write_begin_options* options
) {
  if (options->size >= kMaterialWriteBeginOptionsSizeBeforePlannedPayloadLength + sizeof(std::uint64_t)) {
    return options->planned_payload_length;
  }
  return 0;
}

ocl_pinlib_status_code validate_linked_publish_options(
  const ocl_pinlib_linked_publish_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked publish options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_linked_publish_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported linked publish options version or size");
  }
  if (!options->object || options->object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked publish object key is required");
  }
  if (!options->source_object || options->source_object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked publish source object is required");
  }
  if (std::memchr(options->source_object, '\0', options->source_object_length)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked publish source object contains NUL");
  }
  if (options->head_length != 0 && !options->head) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked publish head bytes are missing");
  }
  if (!options->lock_id || options->lock_id_length < OCL_PINLIB_MIN_LOCK_ID_SIZE) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked publish lock_id must be at least 128 bits");
  }
  const std::uint32_t known_flags = OCL_PINLIB_WRITE_OVERWRITE;
  if ((options->flags & ~known_flags) != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown linked publish option flags are set");
  }
  if (options->now_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked publish now_ms is required");
  }
  if (options->lock_expires_at_ms <= options->now_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked publish lock must expire after now_ms");
  }
  if (options->pin_created_at_ms == 0 || options->pin_updated_at_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked publish pin timestamps are required");
  }
  if (options->pin_updated_at_ms < options->pin_created_at_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked publish pin updated_at_ms is before created_at_ms");
  }
  if (options->pin_expires_at_ms != 0 &&
      options->pin_expires_at_ms <= options->pin_updated_at_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked publish pin expires_at_ms must be after updated_at_ms");
  }
  if (options->head_length > std::numeric_limits<std::uint32_t>::max()) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked publish head is too large");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_material_write_begin_options(
  const ocl_pinlib_material_write_begin_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write begin options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < kMaterialWriteBeginOptionsSizeBeforePlannedPayloadLength) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported material write begin options version or size");
  }
  if (!options->object || options->object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write object key is required");
  }
  if (options->head_length != 0 && !options->head) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write head bytes are missing");
  }
  if (!options->lock_id || options->lock_id_length < OCL_PINLIB_MIN_LOCK_ID_SIZE) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write lock_id must be at least 128 bits");
  }
  const std::uint32_t known_flags = OCL_PINLIB_WRITE_OVERWRITE;
  if ((options->flags & ~known_flags) != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown material write begin option flags are set");
  }
  if (options->now_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write begin now_ms is required");
  }
  if (options->lock_expires_at_ms <= options->now_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write lock must expire after now_ms");
  }
  if (options->pin_created_at_ms == 0 || options->pin_updated_at_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write pin timestamps are required");
  }
  if (options->pin_updated_at_ms < options->pin_created_at_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write pin updated_at_ms is before created_at_ms");
  }
  if (options->pin_expires_at_ms != 0 &&
      options->pin_expires_at_ms <= options->pin_updated_at_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write pin expires_at_ms must be after updated_at_ms");
  }
  if (options->head_length > std::numeric_limits<std::uint32_t>::max()) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write head is too large");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_material_write_bytes_options(
  const MaterialWrite* write,
  const ocl_pinlib_material_write_bytes_options* options,
  ocl_pinlib_error* error
) {
  if (!write || !options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write handle and bytes options are required");
  }
  if (write->closed || !write->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write handle is closed");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_material_write_bytes_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported material write bytes options version or size");
  }
  if (options->bytes_length != 0 && !options->bytes) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write bytes are missing");
  }
  if (options->now_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write bytes now_ms is required");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown material write bytes option flags are set");
  }
  if (options->bytes_length >
      std::numeric_limits<std::uint64_t>::max() - write->payload_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write payload length overflows u64");
  }
  if (write->head_length >
      std::numeric_limits<std::uint64_t>::max() - write->payload_length -
        static_cast<std::uint64_t>(options->bytes_length)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write byte length overflows u64");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_material_write_finish_options(
  const MaterialWrite* write,
  const ocl_pinlib_material_write_finish_options* options,
  ocl_pinlib_error* error
) {
  if (!write || !options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write handle and finish options are required");
  }
  if (write->closed || !write->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write handle is closed");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_material_write_finish_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported material write finish options version or size");
  }
  if (options->now_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write finish now_ms is required");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown material write finish option flags are set");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_material_write_abort_options(
  const MaterialWrite* write,
  const ocl_pinlib_material_write_abort_options* options,
  ocl_pinlib_error* error
) {
  if (!write || !options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write handle and abort options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_material_write_abort_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported material write abort options version or size");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown material write abort option flags are set");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_chunked_write_begin_options(
  const ocl_pinlib_chunked_write_begin_options* options,
  std::uint32_t* chunk_count,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write begin options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_chunked_write_begin_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported chunked write begin options version or size");
  }
  if (!options->object || options->object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write object key is required");
  }
  if (options->head_length != 0 && !options->head) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write head bytes are missing");
  }
  if (!options->lock_id || options->lock_id_length < OCL_PINLIB_MIN_LOCK_ID_SIZE) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write lock_id must be at least 128 bits");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown chunked write begin option flags are set");
  }
  if (options->now_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write begin now_ms is required");
  }
  if (options->lock_expires_at_ms <= options->now_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write lock must expire after now_ms");
  }
  if (options->pin_created_at_ms == 0 || options->pin_updated_at_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write pin timestamps are required");
  }
  if (options->pin_updated_at_ms < options->pin_created_at_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write pin updated_at_ms is before created_at_ms");
  }
  if (options->pin_expires_at_ms != 0 &&
      options->pin_expires_at_ms <= options->pin_updated_at_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write pin expires_at_ms must be after updated_at_ms");
  }
  if (options->head_length > std::numeric_limits<std::uint32_t>::max()) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write head is too large");
  }
  if (options->payload_length > std::numeric_limits<std::uint64_t>::max() - options->head_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write byte length overflows u64");
  }
  return required_chunk_count_impl(options->payload_length, chunk_count, error);
}

ocl_pinlib_status_code validate_chunked_write_chunk_options(
  const ChunkedWrite* write,
  const ocl_pinlib_chunked_write_chunk_options* options,
  ocl_pinlib_error* error
) {
  if (!write || !options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write handle and chunk options are required");
  }
  if (write->closed || !write->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write handle is closed");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_chunked_write_chunk_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported chunked write chunk options version or size");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown chunked write chunk option flags are set");
  }
  if (options->now_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write chunk now_ms is required");
  }
  if (options->chunk_number >= write->chunk_count) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write chunk_number is out of range");
  }
  const std::uint64_t expected_length =
    expected_chunk_length(write->payload_length, write->chunk_count, options->chunk_number);
  if (options->chunk_length != expected_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write chunk length does not match payload layout");
  }
  if (options->chunk_length != 0 && !options->chunk) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write chunk bytes are missing");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_chunked_write_finish_options(
  const ChunkedWrite* write,
  const ocl_pinlib_chunked_write_finish_options* options,
  ocl_pinlib_error* error
) {
  if (!write || !options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write handle and finish options are required");
  }
  if (write->closed || !write->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write handle is closed");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_chunked_write_finish_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported chunked write finish options version or size");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown chunked write finish option flags are set");
  }
  if (options->now_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write finish now_ms is required");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_chunked_write_abort_options(
  const ChunkedWrite* write,
  const ocl_pinlib_chunked_write_abort_options* options,
  ocl_pinlib_error* error
) {
  if (!write || !options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write handle and abort options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_chunked_write_abort_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported chunked write abort options version or size");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown chunked write abort option flags are set");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_lock_cleanup_options(
  const ocl_pinlib_lock_cleanup_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "lock cleanup options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_lock_cleanup_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported lock cleanup options version or size");
  }
  if (!options->object || options->object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "lock cleanup object key is required");
  }
  if (options->now_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "lock cleanup now_ms is required");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown lock cleanup option flags are set");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_gc_execute_options(
  const ocl_pinlib_gc_execute_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "GC execute options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_gc_execute_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported GC execute options version or size");
  }
  if (!options->object || options->object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "GC execute object key is required");
  }
  if (!known_gc_reason(options->reason)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "GC execute reason is unknown");
  }
  if (!known_gc_target(options->target)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "GC execute target is unknown");
  }
  if (!gc_reason_matches_target(options->reason, options->target)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "GC execute reason does not match target");
  }
  if (options->target != OCL_PINLIB_GC_TARGET_PIN &&
      (!options->target_key || options->target_key_length == 0)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "GC execute target key is required");
  }
  if (options->target == OCL_PINLIB_GC_TARGET_PIN &&
      options->target_key_length != 0 &&
      !options->target_key) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "GC execute target key is missing");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown GC execute option flags are set");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_material_delete_options(
  const ocl_pinlib_material_delete_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material delete options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_material_delete_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported material delete options version or size");
  }
  if (!options->object || options->object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material delete object key is required");
  }
  if (options->is_contiguous != 0 && options->is_contiguous != 1) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material delete is_contiguous must be 0 or 1");
  }
  if (options->aggregation != OCL_PINLIB_AGGREGATION_NONE &&
      options->aggregation != OCL_PINLIB_AGGREGATION_CONTIGUOUS &&
      options->aggregation != OCL_PINLIB_AGGREGATION_SPAN &&
      options->aggregation != OCL_PINLIB_AGGREGATION_LINKED &&
      options->aggregation != OCL_PINLIB_AGGREGATION_ABSENT) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material delete aggregation value is unknown");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown material delete option flags are set");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_material_closure_delete_options(
  const ocl_pinlib_material_closure_delete_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material closure delete options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_material_closure_delete_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported material closure delete options version or size");
  }
  if (!options->object || options->object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material closure delete object key is required");
  }
  if (std::memchr(options->object, '\0', options->object_length)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material closure delete object contains NUL");
  }
  if (options->max_object_count == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material closure delete requires max_object_count");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown material closure delete option flags are set");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_linked_dependants_relink_options(
  const ocl_pinlib_linked_dependants_relink_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked dependant relink options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_linked_dependants_relink_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported linked dependant relink options version or size");
  }
  if (!options->source_object || options->source_object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked dependant relink source object is required");
  }
  if (!options->replacement_source_object || options->replacement_source_object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked dependant relink replacement source object is required");
  }
  if (std::memchr(options->source_object, '\0', options->source_object_length) ||
      std::memchr(options->replacement_source_object, '\0', options->replacement_source_object_length)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked dependant relink object contains NUL");
  }
  if (options->target_prefix_length != 0) {
    if (!options->target_prefix) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked dependant relink target prefix is missing");
    }
    if (std::memchr(options->target_prefix, '\0', options->target_prefix_length)) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked dependant relink target prefix contains NUL");
    }
  }
  if (options->source_object_length == options->replacement_source_object_length &&
      std::memcmp(options->source_object, options->replacement_source_object, options->source_object_length) == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked dependant relink source and replacement are identical");
  }
  if (options->now_ms == 0 || options->pin_updated_at_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked dependant relink timestamps are required");
  }
  if (options->max_target_count == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked dependant relink requires max_target_count");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown linked dependant relink option flags are set");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_material_read_options(
  const ocl_pinlib_material_read_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material read options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_material_read_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported material read options version or size");
  }
  if (!options->object || options->object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material read object key is required");
  }
  if (options->out_length != 0 && !options->out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material read output buffer is missing");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown material read option flags are set");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_material_read_begin_options(
  const ocl_pinlib_material_read_begin_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material read begin options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_material_read_begin_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported material read begin options version or size");
  }
  if (!options->object || options->object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material read begin object key is required");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown material read begin option flags are set");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_material_read_at_options(
  MaterialRead* read,
  const ocl_pinlib_material_read_at_options* options,
  ocl_pinlib_error* error
) {
  if (!read || !options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material read handle and read options are required");
  }
  if (read->closed || !read->txn) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material read handle is closed");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_material_read_at_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported material read-at options version or size");
  }
  if (options->out_length != 0 && !options->out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material read-at output buffer is missing");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown material read-at option flags are set");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_value_read_options(
  const ocl_pinlib_value_read_options* options,
  const char* label,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, std::string(label) + " options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_value_read_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, std::string("unsupported ") + label + " options version or size");
  }
  if (!options->key || options->key_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, std::string(label) + " key is required");
  }
  if (options->out_length != 0 && !options->out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, std::string(label) + " output buffer is missing");
  }
  if (options->flags != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, std::string("unknown ") + label + " option flags are set");
  }
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code validate_absent_material_publish_options(
  const ocl_pinlib_absent_material_publish_options* options,
  ocl_pinlib_error* error
) {
  if (!options) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "absent material publish options are required");
  }
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_absent_material_publish_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported absent material publish options version or size");
  }
  if (!options->object || options->object_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "absent material publish object key is required");
  }
  if (!options->head || options->head_length == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "absent material publish head bytes are required");
  }
  if (!options->lock_id || options->lock_id_length < OCL_PINLIB_MIN_LOCK_ID_SIZE) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "absent material publish lock_id must be at least 128 bits");
  }
  const std::uint32_t known_flags = OCL_PINLIB_WRITE_OVERWRITE;
  if ((options->flags & ~known_flags) != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown absent material publish option flags are set");
  }
  if (options->now_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "absent material publish now_ms is required");
  }
  if (options->lock_expires_at_ms <= options->now_ms) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "absent material publish lock must expire after now_ms");
  }
  if (options->pin_created_at_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "absent material publish pin_created_at_ms is required");
  }
  if (options->pin_updated_at_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "absent material publish pin_updated_at_ms is required");
  }
  return OCL_PINLIB_STATUS_OK;
}

void fill_material_read_result(
  ocl_pinlib_material_read_result_v1* out,
  const ocl_pinlib_pin_prefix_v1& prefix,
  std::uint64_t offset,
  std::size_t bytes_read,
  const Aggregation* aggregation = nullptr
) {
  if (!out) return;
  out->pin = prefix;
  out->byte_length = prefix.byte_length;
  out->header_length = prefix.header_length;
  out->payload_length = prefix.payload_length;
  out->offset = offset;
  out->bytes_read = bytes_read;
  out->is_contiguous = ocl_pinlib_pin_is_contiguous(&prefix);
  out->is_span = ocl_pinlib_pin_is_span(&prefix);
  out->is_linked = ocl_pinlib_pin_is_linked(&prefix);
  if (out->is_contiguous) {
    out->aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
  } else if (out->is_span) {
    out->aggregation = OCL_PINLIB_AGGREGATION_SPAN;
  } else if (out->is_linked) {
    out->aggregation = OCL_PINLIB_AGGREGATION_LINKED;
  } else if (ocl_pinlib_pin_is_absent(&prefix)) {
    out->aggregation = OCL_PINLIB_AGGREGATION_ABSENT;
  }
  if (aggregation && !aggregation->source_object.empty()) {
    out->source_object = reinterpret_cast<const std::uint8_t*>(aggregation->source_object.data());
    out->source_object_length = aggregation->source_object.size();
    out->source_offset = aggregation->source_offset;
    out->source_length = aggregation->source_length;
  }
  out->done = offset + static_cast<std::uint64_t>(bytes_read) >= prefix.byte_length ? 1u : 0u;
}

void fill_value_read_result(
  ocl_pinlib_value_read_result_v1* out,
  std::uint64_t byte_length,
  std::uint64_t offset,
  std::size_t bytes_read
) {
  if (!out) return;
  out->byte_length = byte_length;
  out->offset = offset;
  out->bytes_read = bytes_read;
  out->done = offset + static_cast<std::uint64_t>(bytes_read) >= byte_length ? 1u : 0u;
}

ocl_pinlib_status_code read_published_pin_prefix(
  MDB_txn* txn,
  MDB_dbi pins,
  const MDB_val& object_key,
  std::uint64_t now_ms,
  ocl_pinlib_pin_prefix_v1* out,
  ocl_pinlib_error* error
) {
  MDB_val lookup = object_key;
  MDB_val pin_value{};
  int rc = mdb_get(txn, pins, &lookup, &pin_value);
  if (rc == MDB_NOTFOUND) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "material pin is missing");
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pins)", rc);

  auto decode_rc = ocl_pinlib_decode_pin_prefix_v1(
    static_cast<const std::uint8_t*>(pin_value.mv_data),
    pin_value.mv_size,
    out,
    error
  );
  if (decode_rc != OCL_PINLIB_STATUS_OK) return decode_rc;
  if (out->state != OCL_PINLIB_PIN_AVAILABLE) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "material pin is not available");
  }
  if (now_ms != 0 && out->expires_at_ms != 0 && out->expires_at_ms <= now_ms) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "material pin is expired");
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code read_required_value(
  MDB_txn* txn,
  MDB_dbi dbi,
  const MDB_val& key,
  const char* label,
  MDB_val* out,
  ocl_pinlib_error* error
) {
  MDB_val lookup = key;
  const int rc = mdb_get(txn, dbi, &lookup, out);
  if (rc == MDB_NOTFOUND) {
    return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, std::string(label) + " is missing");
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, label, rc);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

void copy_value_window(
  const MDB_val& value,
  std::uint64_t source_offset,
  std::uint64_t length,
  std::uint8_t* out,
  std::size_t* written
) {
  if (length == 0) return;
  const auto* source = static_cast<const std::uint8_t*>(value.mv_data);
  const auto start = static_cast<std::size_t>(source_offset);
  const auto count = static_cast<std::size_t>(length);
  std::memcpy(out + *written, source + start, count);
  *written += count;
}

ocl_pinlib_status_code copy_stored_value_window(
  MDB_txn* txn,
  MDB_dbi dbi,
  bool dbi_available,
  const MDB_val& key,
  const char* dbi_name,
  std::uint64_t offset,
  std::uint8_t* out,
  std::size_t out_length,
  ocl_pinlib_value_read_result_v1* result,
  ocl_pinlib_error* error
) {
  if (!dbi_available) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, std::string(dbi_name) + " DBI is missing");
  }

  MDB_val lookup = key;
  MDB_val value{};
  const int rc = mdb_get(txn, dbi, &lookup, &value);
  if (rc == MDB_NOTFOUND) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, std::string(dbi_name) + " value is missing");
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, dbi_name, rc);

  const auto byte_length = static_cast<std::uint64_t>(value.mv_size);
  if (offset > byte_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, std::string(dbi_name) + " read offset exceeds value length");
  }

  const auto available = byte_length - offset;
  const auto to_read = std::min<std::uint64_t>(available, static_cast<std::uint64_t>(out_length));
  std::size_t written = 0;
  copy_value_window(value, offset, to_read, out, &written);
  fill_value_read_result(result, byte_length, offset, written);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code copy_chunked_payload_window(
  MDB_txn* txn,
  MDB_dbi chnk,
  const std::string& object_text,
  const ocl_pinlib_pin_prefix_v1& prefix,
  std::uint64_t payload_start,
  std::uint64_t length,
  std::uint8_t* out,
  std::size_t* written,
  ocl_pinlib_error* error
) {
  if (length == 0) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (payload_start > prefix.payload_length || length > prefix.payload_length - payload_start) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked payload read window is out of range");
  }

  const std::uint64_t payload_end = payload_start + length;
  std::uint32_t chunk_number = static_cast<std::uint32_t>(payload_start / OCL_PINLIB_CHUNK_SIZE);
  while (static_cast<std::uint64_t>(chunk_number) * OCL_PINLIB_CHUNK_SIZE < payload_end) {
    const std::uint64_t chunk_start = static_cast<std::uint64_t>(chunk_number) * OCL_PINLIB_CHUNK_SIZE;
    const std::uint64_t chunk_end =
      std::min(chunk_start + static_cast<std::uint64_t>(OCL_PINLIB_CHUNK_SIZE), prefix.payload_length);
    const std::uint64_t local_start = payload_start > chunk_start ? payload_start - chunk_start : 0;
    const std::uint64_t local_end = std::min(payload_end, chunk_end) - chunk_start;
    const std::uint64_t take = local_end - local_start;
    const std::uint64_t expected = expected_chunk_length(prefix.payload_length, prefix.chunk_count, chunk_number);

    const std::string key_text = chunk_key(object_text, chunk_number);
    MDB_val key = key_from_string(key_text);
    MDB_val chunk_value{};
    auto rc = read_required_value(txn, chnk, key, "mdb_get(chnk)", &chunk_value, error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (static_cast<std::uint64_t>(chunk_value.mv_size) != expected) {
      return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "chunk payload length does not match pin");
    }

    copy_value_window(chunk_value, local_start, take, out, written);
    chunk_number += 1;
  }

  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code copy_material_logical_window(
  MDB_txn* txn,
  MDB_dbi pins,
  bool pins_available,
  MDB_dbi head,
  bool head_available,
  MDB_dbi chnk,
  bool chnk_available,
  const std::string& object_text,
  const MDB_val& object_key,
  const ocl_pinlib_pin_prefix_v1& prefix,
  const Aggregation& aggregation,
  std::uint64_t offset,
  std::uint8_t* out,
  std::size_t out_length,
  std::size_t* written,
  std::uint64_t now_ms,
  ocl_pinlib_error* error
) {
  if (!written) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material read written output is required");
  }
  *written = 0;
  if (!head_available) {
    return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "head DBI is missing");
  }
  if (out_length != 0 && !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material read output buffer is missing");
  }

  const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val head_key = key_from_vector(head_key_storage);
  MDB_val head_value{};
  auto rc = read_required_value(txn, head, head_key, "mdb_get(head)", &head_value, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (static_cast<std::uint64_t>(head_value.mv_size) != prefix.header_length) {
    return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "material head length does not match pin");
  }
  if (offset > prefix.byte_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material read offset exceeds byte_length");
  }

  if (aggregation.value == OCL_PINLIB_AGGREGATION_NONE) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "material pin aggregation is missing");
  }
  if (aggregation.value == OCL_PINLIB_AGGREGATION_ABSENT) {
    if (offset >= prefix.header_length) {
      return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "material source is absent");
    }
  } else if (prefix.payload_length != 0 || aggregation.value == OCL_PINLIB_AGGREGATION_CONTIGUOUS) {
    if (!chnk_available) return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "chnk DBI is missing");
  }
  if ((aggregation.value == OCL_PINLIB_AGGREGATION_SPAN ||
       aggregation.value == OCL_PINLIB_AGGREGATION_LINKED) &&
      !pins_available) {
    return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "pins DBI is missing");
  }

  const std::uint64_t available = prefix.byte_length - offset;
  const std::uint64_t capacity = static_cast<std::uint64_t>(out_length);
  const std::uint64_t to_read = std::min(available, capacity);
  if (to_read == 0) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  const std::uint64_t range_end = offset + to_read;
  if (offset < prefix.header_length) {
    const std::uint64_t header_end = std::min(range_end, static_cast<std::uint64_t>(prefix.header_length));
    copy_value_window(
      head_value,
      offset,
      header_end - offset,
      out,
      written
    );
  }

  if (range_end > prefix.header_length) {
    const std::uint64_t payload_start =
      offset > prefix.header_length ? offset - prefix.header_length : 0;
    const std::uint64_t payload_end = range_end - prefix.header_length;
    const std::uint64_t payload_read_length = payload_end - payload_start;
    if (aggregation.value == OCL_PINLIB_AGGREGATION_ABSENT) {
      return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "material source is absent");
    } else if (aggregation.value == OCL_PINLIB_AGGREGATION_CONTIGUOUS) {
      rc = copy_chunked_payload_window(
        txn,
        chnk,
        object_text,
        prefix,
        payload_start,
        payload_read_length,
        out,
        written,
        error
      );
    } else if (aggregation.value == OCL_PINLIB_AGGREGATION_SPAN) {
      const std::string source_storage = storage_key_from_canonical_string(aggregation.source_object);
      MDB_val source_key = key_from_string(source_storage);
      ocl_pinlib_pin_prefix_v1 source_prefix{};
      rc = read_published_pin_prefix(txn, pins, source_key, now_ms, &source_prefix, error);
      if (rc != OCL_PINLIB_STATUS_OK) return rc;
      if (ocl_pinlib_pin_is_absent(&source_prefix)) {
        return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "span source material is absent");
      }
      if (!ocl_pinlib_pin_is_contiguous(&source_prefix)) {
        return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "span source material is not contiguous");
      }
      if (aggregation.source_offset > source_prefix.payload_length ||
          aggregation.source_length > source_prefix.payload_length - aggregation.source_offset) {
        return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "span aggregation is outside source payload");
      }
      if (payload_start > aggregation.source_length ||
          payload_read_length > aggregation.source_length - payload_start) {
        return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "span payload read exceeds source envelope");
      }
      rc = copy_chunked_payload_window(
        txn,
        chnk,
        source_storage,
        source_prefix,
        aggregation.source_offset + payload_start,
        payload_read_length,
        out,
        written,
        error
      );
    } else if (aggregation.value == OCL_PINLIB_AGGREGATION_LINKED) {
      const std::string source_storage = storage_key_from_canonical_string(aggregation.source_object);
      MDB_val source_key = key_from_string(source_storage);
      ocl_pinlib_pin_prefix_v1 source_prefix{};
      rc = read_published_pin_prefix(txn, pins, source_key, now_ms, &source_prefix, error);
      if (rc != OCL_PINLIB_STATUS_OK) return rc;
      if (source_prefix.payload_length != prefix.payload_length) {
        return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked source payload length does not match target");
      }
      if (ocl_pinlib_pin_is_absent(&source_prefix)) {
        return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "linked source material is absent");
      }

      MDB_val source_lookup = source_key;
      MDB_val source_pin_value{};
      const int source_rc = mdb_get(txn, pins, &source_lookup, &source_pin_value);
      if (source_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(linked source pin)", source_rc);
      Aggregation source_aggregation{};
      rc = decode_pin_aggregation(source_prefix, source_pin_value, &source_aggregation, error);
      if (rc != OCL_PINLIB_STATUS_OK) return rc;

      if (source_aggregation.value == OCL_PINLIB_AGGREGATION_CONTIGUOUS) {
        rc = copy_chunked_payload_window(
          txn,
          chnk,
          source_storage,
          source_prefix,
          payload_start,
          payload_read_length,
          out,
          written,
          error
        );
      } else if (source_aggregation.value == OCL_PINLIB_AGGREGATION_SPAN) {
        const std::string span_source_storage = storage_key_from_canonical_string(source_aggregation.source_object);
        MDB_val span_source_key = key_from_string(span_source_storage);
        ocl_pinlib_pin_prefix_v1 span_source_prefix{};
        rc = read_published_pin_prefix(txn, pins, span_source_key, now_ms, &span_source_prefix, error);
        if (rc != OCL_PINLIB_STATUS_OK) return rc;
        if (ocl_pinlib_pin_is_absent(&span_source_prefix)) {
          return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "linked span source material is absent");
        }
        if (!ocl_pinlib_pin_is_contiguous(&span_source_prefix)) {
          return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "linked span source material is not contiguous");
        }
        if (source_aggregation.source_offset > span_source_prefix.payload_length ||
            source_aggregation.source_length > span_source_prefix.payload_length - source_aggregation.source_offset ||
            payload_start > source_aggregation.source_length ||
            payload_read_length > source_aggregation.source_length - payload_start) {
          return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "linked span aggregation is outside source payload");
        }
        rc = copy_chunked_payload_window(
          txn,
          chnk,
          span_source_storage,
          span_source_prefix,
          source_aggregation.source_offset + payload_start,
          payload_read_length,
          out,
          written,
          error
        );
      } else {
        return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "linked source aggregation is not readable");
      }
    } else {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "material pin aggregation value is invalid");
    }
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
  }

  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code read_lock_for_key(
  MDB_txn* txn,
  MDB_dbi locks,
  const MDB_val& key,
  std::uint64_t now_ms,
  bool* exists,
  ocl_pinlib_lock_v1* out,
  ocl_pinlib_error* error
) {
  if (!exists || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "lock outputs are required");
  }
  *exists = false;
  reset_lock(out);
  MDB_val value{};
  const auto lock_key_storage = lock_key_bytes(key.mv_data, key.mv_size);
  MDB_val lookup = key_from_vector(lock_key_storage);
  const int rc = mdb_get(txn, locks, &lookup, &value);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pins/lock)", rc);
  const auto decode_rc = ocl_pinlib_decode_lock_v1(
    static_cast<const std::uint8_t*>(value.mv_data),
    value.mv_size,
    now_ms,
    out,
    error
  );
  if (decode_rc != OCL_PINLIB_STATUS_OK) return decode_rc;
  *exists = true;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ensure_pin_absent(
  MDB_txn* txn,
  MDB_dbi pins,
  const MDB_val& key,
  ocl_pinlib_error* error
) {
  MDB_val value{};
  MDB_val lookup = key;
  const int rc = mdb_get(txn, pins, &lookup, &value);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pins)", rc);
  return set_error(error, OCL_PINLIB_STATUS_ALREADY_EXISTS, "pin object already exists");
}

ocl_pinlib_status_code pin_exists(
  MDB_txn* txn,
  MDB_dbi pins,
  const MDB_val& key,
  bool* exists,
  ocl_pinlib_error* error
) {
  if (!exists) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "pin existence output is required");
  }
  *exists = false;
  MDB_val value{};
  MDB_val lookup = key;
  const int rc = mdb_get(txn, pins, &lookup, &value);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pins)", rc);
  *exists = true;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code build_lock_value_from(
  const std::uint8_t* lock_id,
  std::size_t lock_id_length,
  std::uint64_t created_at_ms,
  std::uint64_t expires_at_ms,
  std::vector<std::uint8_t>* out,
  ocl_pinlib_error* error
) {
  ocl_pinlib_lock_v1 lock{};
  reset_lock(&lock);
  lock.created_at_ms = created_at_ms;
  lock.expires_at_ms = expires_at_ms;
  lock.lock_id = lock_id;
  lock.lock_id_length = lock_id_length;
  out->assign(kLockPrefixSize + lock_id_length, 0);
  return ocl_pinlib_encode_lock_v1(&lock, out->data(), out->size(), error);
}

ocl_pinlib_status_code build_lock_value(
  const ocl_pinlib_blob_commit_options* options,
  std::vector<std::uint8_t>* out,
  ocl_pinlib_error* error
) {
  return build_lock_value_from(
    options->lock_id,
    options->lock_id_length,
    options->now_ms,
    options->lock_expires_at_ms,
    out,
    error
  );
}

ocl_pinlib_status_code build_pin_value_from_facts(
  std::uint64_t created_at_ms,
  std::uint64_t updated_at_ms,
  std::uint64_t expires_at_ms,
  std::uint64_t head_length,
  std::uint64_t payload_length,
  std::uint32_t chunk_count,
  std::uint32_t aggregation,
  const std::vector<std::uint8_t>* body,
  std::vector<std::uint8_t>* out,
  ocl_pinlib_error* error
) {
  ocl_pinlib_pin_prefix_v1 prefix{};
  prefix.version = OCL_PINLIB_NATIVE_PIN_HEADER_VERSION;
  prefix.size = sizeof(ocl_pinlib_pin_prefix_v1);
  prefix.state = OCL_PINLIB_PIN_AVAILABLE;
  if (!known_aggregation(static_cast<std::uint8_t>(aggregation))) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "pin aggregation value is invalid");
  }
  prefix.aggregation = static_cast<std::uint8_t>(aggregation);
  prefix.flags = 0;
  prefix.created_at_ms = created_at_ms;
  prefix.updated_at_ms = updated_at_ms;
  prefix.expires_at_ms = expires_at_ms;
  prefix.byte_length = head_length + payload_length;
  prefix.header_length = static_cast<std::uint32_t>(head_length);
  prefix.chunk_count = chunk_count;
  prefix.payload_length = payload_length;

  const std::uint8_t* body_bytes = kEmptyMessagePackMap;
  std::size_t body_length = sizeof(kEmptyMessagePackMap);
  if (body) {
    body_bytes = body->data();
    body_length = body->size();
  }

  out->assign(kPrefixSize + body_length, 0);
  const auto rc = ocl_pinlib_encode_pin_prefix_v1(&prefix, out->data(), out->size(), error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (body_length != 0) std::memcpy(out->data() + kPrefixSize, body_bytes, body_length);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code build_material_commit_pin_value(
  const ocl_pinlib_blob_commit_options* options,
  std::vector<std::uint8_t>* out,
  ocl_pinlib_error* error
) {
  std::uint32_t chunk_count = 0;
  auto rc = required_chunk_count_impl(
    static_cast<std::uint64_t>(options->payload_length),
    &chunk_count,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  return build_pin_value_from_facts(
    options->pin_created_at_ms,
    options->pin_updated_at_ms,
    options->pin_expires_at_ms,
    static_cast<std::uint64_t>(options->head_length),
    static_cast<std::uint64_t>(options->payload_length),
    chunk_count,
    OCL_PINLIB_AGGREGATION_CONTIGUOUS,
    nullptr,
    out,
    error
  );
}

ocl_pinlib_status_code build_reader_commit_pin_value(
  const ocl_pinlib_reader_commit_options* options,
  std::vector<std::uint8_t>* out,
  ocl_pinlib_error* error
) {
  std::uint32_t chunk_count = 0;
  auto rc = required_chunk_count_impl(options->payload_length, &chunk_count, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  return build_pin_value_from_facts(
    options->pin_created_at_ms,
    options->pin_updated_at_ms,
    options->pin_expires_at_ms,
    static_cast<std::uint64_t>(options->head_length),
    options->payload_length,
    chunk_count,
    OCL_PINLIB_AGGREGATION_CONTIGUOUS,
    nullptr,
    out,
    error
  );
}

void fill_blob_commit_result(
  ocl_pinlib_blob_commit_result_v1* out,
  const ocl_pinlib_blob_commit_options& options,
  std::size_t pin_value_length,
  bool replaced_expired_lock
) {
  if (!out) return;
  out->byte_length = static_cast<std::uint64_t>(options.head_length) +
    static_cast<std::uint64_t>(options.payload_length);
  out->header_length = static_cast<std::uint64_t>(options.head_length);
  out->payload_length = static_cast<std::uint64_t>(options.payload_length);
  out->pin_value_length = static_cast<std::uint64_t>(pin_value_length);
  out->replaced_expired_lock = replaced_expired_lock ? 1u : 0u;
}

void fill_reader_commit_result(
  ocl_pinlib_blob_commit_result_v1* out,
  const ocl_pinlib_reader_commit_options& options,
  std::size_t pin_value_length,
  bool replaced_expired_lock
) {
  if (!out) return;
  out->byte_length = static_cast<std::uint64_t>(options.head_length) + options.payload_length;
  out->header_length = static_cast<std::uint64_t>(options.head_length);
  out->payload_length = options.payload_length;
  out->pin_value_length = static_cast<std::uint64_t>(pin_value_length);
  out->replaced_expired_lock = replaced_expired_lock ? 1u : 0u;
}

ocl_pinlib_status_code build_chunked_pin_value(
  const ChunkedWrite& write,
  std::vector<std::uint8_t>* out,
  ocl_pinlib_error* error
) {
  return build_pin_value_from_facts(
    write.pin_created_at_ms,
    write.pin_updated_at_ms,
    write.pin_expires_at_ms,
    write.head_length,
    write.payload_length,
    write.chunk_count,
    OCL_PINLIB_AGGREGATION_CONTIGUOUS,
    nullptr,
    out,
    error
  );
}

ocl_pinlib_status_code verify_owned_lock(
  MDB_txn* txn,
  MDB_dbi locks,
  const MDB_val& key,
  std::uint64_t now_ms,
  const std::vector<std::uint8_t>& lock_id,
  ocl_pinlib_error* error
) {
  MDB_val lookup = key;
  const auto lock_key_storage = lock_key_bytes(key.mv_data, key.mv_size);
  lookup = key_from_vector(lock_key_storage);
  MDB_val value{};
  const int rc = mdb_get(txn, locks, &lookup, &value);
  if (rc == MDB_NOTFOUND) {
    return set_error(error, OCL_PINLIB_STATUS_LOCK_CONFLICT, "object lock is missing");
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pins/lock)", rc);

  ocl_pinlib_lock_v1 lock{};
  ocl_pinlib_error decode_error{};
  const auto decode_rc = ocl_pinlib_decode_lock_v1(
    static_cast<const std::uint8_t*>(value.mv_data),
    value.mv_size,
    now_ms,
    &lock,
    &decode_error
  );
  ocl_pinlib_error_clear(&decode_error);
  if (decode_rc != OCL_PINLIB_STATUS_OK) {
    return set_error(error, OCL_PINLIB_STATUS_LOCK_CONFLICT, "object lock is malformed");
  }
  if (lock.is_expired) {
    return set_error(error, OCL_PINLIB_STATUS_LOCK_CONFLICT, "object lock expired before pin publication");
  }
  if (!lock_id_matches(lock, lock_id.data(), lock_id.size())) {
    return set_error(error, OCL_PINLIB_STATUS_LOCK_CONFLICT, "object lock belongs to another writer");
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code verify_material_write_head(
  MDB_txn* txn,
  MDB_dbi head,
  const MDB_val& object_key,
  std::uint64_t expected_length,
  ocl_pinlib_error* error
) {
  const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val lookup = key_from_vector(head_key_storage);
  MDB_val head_value{};
  const int rc = mdb_get(txn, head, &lookup, &head_value);
  if (rc == MDB_NOTFOUND) {
    return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "material write head is missing");
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(head)", rc);
  if (static_cast<std::uint64_t>(head_value.mv_size) != expected_length) {
    return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "material write head length does not match");
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code put_payload_chunks_in_txn(
  MDB_txn* txn,
  MDB_dbi chnk,
  const std::string& object,
  const std::uint8_t* bytes,
  std::size_t bytes_length,
  std::uint32_t* chunk_count,
  ocl_pinlib_error* error
) {
  if (!txn || !chunk_count) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunk write transaction and count output are required");
  }
  if (bytes_length != 0 && !bytes) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunk write bytes are missing");
  }

  *chunk_count = 0;
  std::size_t offset = 0;
  while (offset < bytes_length) {
    const std::size_t take = std::min<std::size_t>(
      bytes_length - offset,
      static_cast<std::size_t>(OCL_PINLIB_CHUNK_SIZE)
    );
    const std::string key_text = chunk_key(object, *chunk_count);
    MDB_val key = key_from_string(key_text);
    MDB_val data = val_from_bytes(bytes + offset, take);
    const int lmdb_rc = mdb_put(txn, chnk, &key, &data, 0);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(chnk)", lmdb_rc);
    offset += take;
    *chunk_count += 1;
  }

  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code put_payload_chunks_from_reader_in_txn(
  MDB_txn* txn,
  MDB_dbi chnk,
  const std::string& object,
  const ocl_pinlib_reader_commit_options& options,
  std::uint32_t* chunk_count,
  ocl_pinlib_error* error
) {
  if (!txn || !chunk_count) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader chunk write transaction and count output are required");
  }

  auto rc = required_chunk_count_impl(options.payload_length, chunk_count, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  for (std::uint32_t index = 0; index < *chunk_count; index += 1) {
    const std::uint64_t offset = static_cast<std::uint64_t>(index) * OCL_PINLIB_CHUNK_SIZE;
    const std::size_t take = static_cast<std::size_t>(
      expected_chunk_length(options.payload_length, *chunk_count, index)
    );
    const std::string key_text = chunk_key(object, index);
    MDB_val key = key_from_string(key_text);
    MDB_val data{};
    data.mv_size = take;
    data.mv_data = nullptr;
    const int reserve_rc = mdb_put(txn, chnk, &key, &data, MDB_RESERVE);
    if (reserve_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(chnk reserve)", reserve_rc);

    std::size_t read = 0;
    const int read_rc = options.read_at(
      options.user_data,
      offset,
      static_cast<std::uint8_t*>(data.mv_data),
      take,
      &read
    );
    if (read_rc != 0) {
      return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "reader commit callback failed");
    }
    if (read != take) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reader commit callback returned a short read");
    }
  }

  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code put_material_write_full_chunks(
  MaterialWrite* write,
  const std::uint8_t* bytes,
  std::size_t bytes_length,
  std::uint64_t now_ms,
  ocl_pinlib_error* error
) {
  if (bytes_length == 0) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if ((bytes_length % OCL_PINLIB_CHUNK_SIZE) != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write chunk batch is not chunk aligned");
  }

  const MDB_val object_key = key_from_string(write->object);
  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(write->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(material-write-chunks)", lmdb_rc);

  auto rc = verify_owned_lock(txn.txn, write->locks, object_key, now_ms, write->lock_id, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  rc = ensure_pin_absent(txn.txn, write->pins, object_key, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  std::uint32_t next_chunk = write->chunk_count;
  for (std::size_t offset = 0; offset < bytes_length; offset += OCL_PINLIB_CHUNK_SIZE) {
    const std::string key_text = chunk_key(write->object, next_chunk);
    MDB_val chunk_key_value = key_from_string(key_text);
    MDB_val chunk_data = val_from_bytes(bytes + offset, OCL_PINLIB_CHUNK_SIZE);
    lmdb_rc = mdb_put(txn.txn, write->chnk, &chunk_key_value, &chunk_data, 0);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(chnk)", lmdb_rc);
    next_chunk += 1;
  }

  rc = commit_txn(&txn, "mdb_txn_commit(material-write-chunks)", error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  write->chunk_count = next_chunk;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code append_material_write_chunked_bytes(
  MaterialWrite* write,
  const std::uint8_t* bytes,
  std::size_t bytes_length,
  std::uint64_t now_ms,
  ocl_pinlib_error* error
) {
  if (bytes_length == 0) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  std::size_t offset = 0;
  if (!write->chunk_buffer.empty()) {
    const std::size_t take = std::min<std::size_t>(
      bytes_length,
      static_cast<std::size_t>(OCL_PINLIB_CHUNK_SIZE) - write->chunk_buffer.size()
    );
    write->chunk_buffer.insert(write->chunk_buffer.end(), bytes, bytes + take);
    offset += take;
    if (write->chunk_buffer.size() == OCL_PINLIB_CHUNK_SIZE) {
      auto rc = put_material_write_full_chunks(
        write,
        write->chunk_buffer.data(),
        write->chunk_buffer.size(),
        now_ms,
        error
      );
      if (rc != OCL_PINLIB_STATUS_OK) return rc;
      write->chunk_buffer.clear();
    }
  }

  const std::size_t remaining = bytes_length - offset;
  const std::size_t full_bytes =
    remaining - (remaining % static_cast<std::size_t>(OCL_PINLIB_CHUNK_SIZE));
  if (full_bytes != 0) {
    auto rc = put_material_write_full_chunks(write, bytes + offset, full_bytes, now_ms, error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    offset += full_bytes;
  }

  if (offset < bytes_length) {
    write->chunk_buffer.insert(write->chunk_buffer.end(), bytes + offset, bytes + bytes_length);
  }

  write->payload_length += static_cast<std::uint64_t>(bytes_length);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code finish_material_write_chunked(
  MaterialWrite* write,
  const ocl_pinlib_material_write_finish_options* options,
  ocl_pinlib_material_write_finish_result_v1* result,
  ocl_pinlib_error* error
) {
  const MDB_val object_key = key_from_string(write->object);
  const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val lock_key = key_from_vector(lock_key_storage);
  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(write->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(material-write-finish-chunked)", lmdb_rc);

  auto rc = verify_owned_lock(txn.txn, write->locks, object_key, options->now_ms, write->lock_id, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  rc = ensure_pin_absent(txn.txn, write->pins, object_key, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  rc = verify_material_write_head(txn.txn, write->head, object_key, write->head_length, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (write->planned_payload_length != 0 &&
      write->payload_length != write->planned_payload_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write payload length does not match planned length");
  }

  if (!write->chunk_buffer.empty()) {
    const std::string key_text = chunk_key(write->object, write->chunk_count);
    MDB_val chunk_key_value = key_from_string(key_text);
    MDB_val chunk_data = val_from_bytes(write->chunk_buffer.data(), write->chunk_buffer.size());
    lmdb_rc = mdb_put(txn.txn, write->chnk, &chunk_key_value, &chunk_data, 0);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(chnk)", lmdb_rc);
    write->chunk_count += 1;
    write->chunk_buffer.clear();
  }

  std::uint32_t expected_chunk_count = 0;
  rc = required_chunk_count_impl(write->payload_length, &expected_chunk_count, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (write->chunk_count != expected_chunk_count) {
    return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "material write chunk_count does not match payload length");
  }

  for (std::uint32_t index = 0; index < write->chunk_count; index += 1) {
    const std::string key_text = chunk_key(write->object, index);
    MDB_val chunk_key_value = key_from_string(key_text);
    MDB_val chunk_value{};
    lmdb_rc = mdb_get(txn.txn, write->chnk, &chunk_key_value, &chunk_value);
    if (lmdb_rc == MDB_NOTFOUND) {
      return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "material write chunk is missing");
    }
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(chnk)", lmdb_rc);
    const std::uint64_t expected_length =
      expected_chunk_length(write->payload_length, write->chunk_count, index);
    if (static_cast<std::uint64_t>(chunk_value.mv_size) != expected_length) {
      return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "material write chunk length does not match");
    }
  }

  std::vector<std::uint8_t> pin_value;
  rc = build_pin_value_from_facts(
    write->pin_created_at_ms,
    write->pin_updated_at_ms,
    write->pin_expires_at_ms,
    write->head_length,
    write->payload_length,
    write->chunk_count,
    OCL_PINLIB_AGGREGATION_CONTIGUOUS,
    nullptr,
    &pin_value,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  MDB_val pin_data = val_from_bytes(pin_value.data(), pin_value.size());
  lmdb_rc = mdb_put(txn.txn, write->pins, const_cast<MDB_val*>(&object_key), &pin_data, MDB_NOOVERWRITE);
  if (lmdb_rc == MDB_KEYEXIST) {
    return set_error(error, OCL_PINLIB_STATUS_ALREADY_EXISTS, "pin object already exists");
  }
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins)", lmdb_rc);

  lmdb_rc = mdb_del(txn.txn, write->locks, &lock_key, nullptr);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_del(pins/lock)", lmdb_rc);

  rc = commit_txn(&txn, "mdb_txn_commit(material-write-finish-chunked)", error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  write->closed = true;
  if (result) {
    result->byte_length = write->head_length + write->payload_length;
    result->header_length = write->head_length;
    result->payload_length = write->payload_length;
    result->chunk_count = write->chunk_count;
    result->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
    result->is_contiguous = 1;
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code read_material_from_pin_value(
  MDB_txn* txn,
  MDB_dbi pins,
  bool pins_available,
  const std::string& object_text,
  const MDB_val& pin_value,
  std::uint64_t now_ms,
  bool validate_material,
  const MaterialDbiSet* dbis,
  ocl_pinlib_material_inspect_v1* out,
  std::string* source_object_out,
  ocl_pinlib_error* error
) {
  reset_material_inspect(out);
  if (source_object_out) source_object_out->clear();

  ocl_pinlib_error decode_error{};
  ocl_pinlib_pin_prefix_v1 prefix{};
  const auto decode_rc = ocl_pinlib_decode_pin_prefix_v1(
    static_cast<const std::uint8_t*>(pin_value.mv_data),
    pin_value.mv_size,
    &prefix,
    &decode_error
  );
  ocl_pinlib_error_clear(&decode_error);
  if (decode_rc != OCL_PINLIB_STATUS_OK) {
    set_material_issue(out, OCL_PINLIB_MATERIAL_CORRUPT, OCL_PINLIB_MATERIAL_REASON_INVALID_PIN);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  fill_material_prefix_facts(out, prefix, now_ms);
  if (prefix.state == OCL_PINLIB_PIN_CORRUPT) {
    set_material_issue(out, OCL_PINLIB_MATERIAL_CORRUPT, OCL_PINLIB_MATERIAL_REASON_PIN_STATE_CORRUPT);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  if (!validate_material) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  MDB_dbi head = 0;
  bool head_available = false;
  auto dbi_rc = material_dbi_for_phase(txn, dbis, GcPlanPhase::Head, &head, &head_available, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  if (!head_available) {
    set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_HEAD);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  const auto object_key = key_from_string(object_text);
  const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val head_key = key_from_vector(head_key_storage);
  MDB_val head_value{};
  int rc = mdb_get(txn, head, &head_key, &head_value);
  if (rc == MDB_NOTFOUND) {
    set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_HEAD);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(head)", rc);

  out->head_length = static_cast<std::uint64_t>(head_value.mv_size);
  if (out->head_length != prefix.header_length) {
    set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_HEAD_LENGTH_MISMATCH);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  Aggregation aggregation{};
  auto aggregation_rc = decode_pin_aggregation(prefix, pin_value, &aggregation, error);
  if (aggregation_rc != OCL_PINLIB_STATUS_OK) {
    set_material_issue(out, OCL_PINLIB_MATERIAL_CORRUPT, OCL_PINLIB_MATERIAL_REASON_INVALID_PIN);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  out->aggregation = aggregation.value;
  out->is_contiguous = aggregation.value == OCL_PINLIB_AGGREGATION_CONTIGUOUS ? 1u : 0u;
  out->is_span = aggregation.value == OCL_PINLIB_AGGREGATION_SPAN ? 1u : 0u;
  out->is_linked = aggregation.value == OCL_PINLIB_AGGREGATION_LINKED ? 1u : 0u;
  out->source_offset = aggregation.source_offset;
  out->source_length = aggregation.value == OCL_PINLIB_AGGREGATION_LINKED ?
    prefix.payload_length :
    aggregation.source_length;
  if (source_object_out) *source_object_out = aggregation.source_object;

  if (aggregation.value == OCL_PINLIB_AGGREGATION_ABSENT) {
    set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_SOURCE_ABSENT);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  MDB_dbi chnk = 0;
  bool chnk_available = false;
  dbi_rc = material_dbi_for_phase(txn, dbis, GcPlanPhase::Chnk, &chnk, &chnk_available, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;

  if (aggregation.value == OCL_PINLIB_AGGREGATION_SPAN) {
    if (!chnk_available) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_SOURCE);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    const std::string source_storage = storage_key_from_canonical_string(aggregation.source_object);
    if (!pins_available) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_SOURCE);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    MDB_val source_key = key_from_string(source_storage);
    MDB_val source_pin_value{};
    MDB_val source_lookup = source_key;
    rc = mdb_get(txn, pins, &source_lookup, &source_pin_value);
    if (rc == MDB_NOTFOUND) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_SOURCE);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(source pin)", rc);

    ocl_pinlib_pin_prefix_v1 source_prefix{};
    ocl_pinlib_error decode_error{};
    const auto source_decode_rc = ocl_pinlib_decode_pin_prefix_v1(
      static_cast<const std::uint8_t*>(source_pin_value.mv_data),
      source_pin_value.mv_size,
      &source_prefix,
      &decode_error
    );
    ocl_pinlib_error_clear(&decode_error);
    if (source_decode_rc == OCL_PINLIB_STATUS_OK && ocl_pinlib_pin_is_absent(&source_prefix)) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_SOURCE_ABSENT);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    if (source_decode_rc != OCL_PINLIB_STATUS_OK ||
        source_prefix.state != OCL_PINLIB_PIN_AVAILABLE ||
        !ocl_pinlib_pin_is_contiguous(&source_prefix)) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_INVALID_SOURCE);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    if (now_ms != 0 && source_prefix.expires_at_ms != 0 && source_prefix.expires_at_ms <= now_ms) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_SOURCE);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    if (aggregation.source_offset > source_prefix.payload_length ||
        aggregation.source_length > source_prefix.payload_length - aggregation.source_offset) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_SPAN_OUT_OF_BOUNDS);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    if (prefix.payload_length > aggregation.source_length) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_SPAN_OUT_OF_BOUNDS);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    for (std::uint32_t index = 0; index < source_prefix.chunk_count; index += 1) {
      const std::string key_text = chunk_key(source_storage, index);
      MDB_val chunk_value{};
      rc = get_string_key(txn, chnk, key_text, &chunk_value);
      if (rc == MDB_NOTFOUND) {
        out->problem_chunk_number = index;
        set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_CHUNK);
        clear_error(error);
        return OCL_PINLIB_STATUS_OK;
      }
      if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(source chnk)", rc);
      const std::uint64_t expected_length =
        expected_chunk_length(source_prefix.payload_length, source_prefix.chunk_count, index);
      if (static_cast<std::uint64_t>(chunk_value.mv_size) != expected_length) {
        out->problem_chunk_number = index;
        set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_CHUNK_LENGTH_MISMATCH);
        clear_error(error);
        return OCL_PINLIB_STATUS_OK;
      }
    }
    out->payload_bytes_present = prefix.payload_length;
    set_material_issue(out, OCL_PINLIB_MATERIAL_COMPLETE, OCL_PINLIB_MATERIAL_REASON_NONE);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  if (aggregation.value == OCL_PINLIB_AGGREGATION_LINKED) {
    const std::string source_storage = storage_key_from_canonical_string(aggregation.source_object);
    if (!pins_available) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_SOURCE);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    MDB_val source_key = key_from_string(source_storage);
    MDB_val source_pin_value{};
    MDB_val source_lookup = source_key;
    rc = mdb_get(txn, pins, &source_lookup, &source_pin_value);
    if (rc == MDB_NOTFOUND) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_SOURCE);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(linked source pin)", rc);

    ocl_pinlib_pin_prefix_v1 source_prefix{};
    ocl_pinlib_error source_decode_error{};
    const auto source_decode_rc = ocl_pinlib_decode_pin_prefix_v1(
      static_cast<const std::uint8_t*>(source_pin_value.mv_data),
      source_pin_value.mv_size,
      &source_prefix,
      &source_decode_error
    );
    ocl_pinlib_error_clear(&source_decode_error);
    if (source_decode_rc != OCL_PINLIB_STATUS_OK ||
        source_prefix.state != OCL_PINLIB_PIN_AVAILABLE ||
        source_prefix.payload_length != prefix.payload_length) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_INVALID_SOURCE);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    if (now_ms != 0 && source_prefix.expires_at_ms != 0 && source_prefix.expires_at_ms <= now_ms) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_SOURCE);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    if (ocl_pinlib_pin_is_absent(&source_prefix)) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_SOURCE_ABSENT);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }

    Aggregation source_aggregation{};
    const auto source_aggregation_rc = decode_pin_aggregation(source_prefix, source_pin_value, &source_aggregation, error);
    if (source_aggregation_rc != OCL_PINLIB_STATUS_OK) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_INVALID_SOURCE);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }

    std::string chunk_source_storage = source_storage;
    ocl_pinlib_pin_prefix_v1 chunk_source_prefix = source_prefix;
    if (source_aggregation.value == OCL_PINLIB_AGGREGATION_SPAN) {
      const std::string span_source_storage = storage_key_from_canonical_string(source_aggregation.source_object);
      MDB_val span_source_key = key_from_string(span_source_storage);
      MDB_val span_source_pin_value{};
      MDB_val span_source_lookup = span_source_key;
      rc = mdb_get(txn, pins, &span_source_lookup, &span_source_pin_value);
      if (rc == MDB_NOTFOUND) {
        set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_SOURCE);
        clear_error(error);
        return OCL_PINLIB_STATUS_OK;
      }
      if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(linked span source pin)", rc);
      ocl_pinlib_error span_source_decode_error{};
      const auto span_source_decode_rc = ocl_pinlib_decode_pin_prefix_v1(
        static_cast<const std::uint8_t*>(span_source_pin_value.mv_data),
        span_source_pin_value.mv_size,
        &chunk_source_prefix,
        &span_source_decode_error
      );
      ocl_pinlib_error_clear(&span_source_decode_error);
      if (span_source_decode_rc != OCL_PINLIB_STATUS_OK ||
          chunk_source_prefix.state != OCL_PINLIB_PIN_AVAILABLE ||
          !ocl_pinlib_pin_is_contiguous(&chunk_source_prefix)) {
        set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_INVALID_SOURCE);
        clear_error(error);
        return OCL_PINLIB_STATUS_OK;
      }
      if (source_aggregation.source_offset > chunk_source_prefix.payload_length ||
          source_aggregation.source_length > chunk_source_prefix.payload_length - source_aggregation.source_offset) {
        set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_SPAN_OUT_OF_BOUNDS);
        clear_error(error);
        return OCL_PINLIB_STATUS_OK;
      }
      chunk_source_storage = span_source_storage;
    } else if (source_aggregation.value != OCL_PINLIB_AGGREGATION_CONTIGUOUS) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_INVALID_SOURCE);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }

    if (!chnk_available) {
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_CHUNK);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    for (std::uint32_t index = 0; index < chunk_source_prefix.chunk_count; index += 1) {
      const std::string key_text = chunk_key(chunk_source_storage, index);
      MDB_val chunk_value{};
      rc = get_string_key(txn, chnk, key_text, &chunk_value);
      if (rc == MDB_NOTFOUND) {
        out->problem_chunk_number = index;
        set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_CHUNK);
        clear_error(error);
        return OCL_PINLIB_STATUS_OK;
      }
      if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(linked source chnk)", rc);
      const std::uint64_t expected_length =
        expected_chunk_length(chunk_source_prefix.payload_length, chunk_source_prefix.chunk_count, index);
      if (static_cast<std::uint64_t>(chunk_value.mv_size) != expected_length) {
        out->problem_chunk_number = index;
        set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_CHUNK_LENGTH_MISMATCH);
        clear_error(error);
        return OCL_PINLIB_STATUS_OK;
      }
    }
    out->payload_bytes_present = prefix.payload_length;
    set_material_issue(out, OCL_PINLIB_MATERIAL_COMPLETE, OCL_PINLIB_MATERIAL_REASON_NONE);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  if (!chnk_available) {
    out->problem_chunk_number = 0;
    set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_CHUNK);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  for (std::uint32_t index = 0; index < prefix.chunk_count; index += 1) {
    const std::string key_text = chunk_key(object_text, index);
    MDB_val chunk_value{};
    rc = get_string_key(txn, chnk, key_text, &chunk_value);
    if (rc == MDB_NOTFOUND) {
      out->problem_chunk_number = index;
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_MISSING_CHUNK);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(chnk)", rc);

    const bool last = index + 1 == prefix.chunk_count;
    const std::uint64_t prior_payload_bytes =
      static_cast<std::uint64_t>(index) * OCL_PINLIB_CHUNK_SIZE;
    const std::uint64_t expected_length =
      last ? prefix.payload_length - prior_payload_bytes : OCL_PINLIB_CHUNK_SIZE;

    out->checked_chunk_count = index + 1;
    out->payload_bytes_present += static_cast<std::uint64_t>(chunk_value.mv_size);
    if (static_cast<std::uint64_t>(chunk_value.mv_size) != expected_length) {
      out->problem_chunk_number = index;
      set_material_issue(out, OCL_PINLIB_MATERIAL_INCOMPLETE, OCL_PINLIB_MATERIAL_REASON_CHUNK_LENGTH_MISMATCH);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
  }

  set_material_issue(out, OCL_PINLIB_MATERIAL_COMPLETE, OCL_PINLIB_MATERIAL_REASON_NONE);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code inspect_material_by_storage_key(
  MDB_txn* txn,
  MDB_dbi pins,
  bool pins_available,
  const MaterialDbiSet& dbis,
  const std::string& object_storage,
  std::uint64_t now_ms,
  ocl_pinlib_material_inspect_v1* out,
  ocl_pinlib_error* error
) {
  reset_material_inspect(out);
  if (!pins_available) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  MDB_val key = key_from_string(object_storage);
  MDB_val lookup = key;
  MDB_val pin_value{};
  const int rc = mdb_get(txn, pins, &lookup, &pin_value);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(audit pin)", rc);
  return read_material_from_pin_value(
    txn,
    pins,
    pins_available,
    object_storage,
    pin_value,
    now_ms,
    true,
    &dbis,
    out,
    nullptr,
    error
  );
}

ocl_pinlib_status_code load_reverse_dependency_fact(
  MDB_txn* txn,
  MDB_dbi pins,
  bool pins_available,
  const MaterialDbiSet& dbis,
  const std::string& target_storage,
  std::uint64_t now_ms,
  ReverseDependencyFact* out,
  ocl_pinlib_error* error
) {
  if (!out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reverse dependency fact output is required");
  }
  *out = {};
  out->target_storage = target_storage;
  out->target_canonical = canonical_key_from_storage_bytes(target_storage.data(), target_storage.size());
  reset_material_inspect(&out->target_material);
  reset_material_inspect(&out->source_material);

  if (!pins_available) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  MDB_val key = key_from_string(target_storage);
  MDB_val lookup = key;
  MDB_val pin_value{};
  int rc = mdb_get(txn, pins, &lookup, &pin_value);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(audit target pin)", rc);
  out->exists = true;

  auto material_rc = read_material_from_pin_value(
    txn,
    pins,
    pins_available,
    target_storage,
    pin_value,
    now_ms,
    true,
    &dbis,
    &out->target_material,
    nullptr,
    error
  );
  if (material_rc != OCL_PINLIB_STATUS_OK) return material_rc;

  if (!material_has_decoded_pin(out->target_material) ||
      (!out->target_material.is_span && !out->target_material.is_linked)) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  ocl_pinlib_error decode_error{};
  const auto aggregation_rc = decode_pin_aggregation(
    out->target_material.pin,
    pin_value,
    &out->aggregation,
    &decode_error
  );
  ocl_pinlib_error_clear(&decode_error);
  if (aggregation_rc != OCL_PINLIB_STATUS_OK) {
    out->malformed_dependency = true;
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  out->has_dependency = true;
  out->source_canonical = out->aggregation.source_object;
  out->source_storage = storage_key_from_canonical_string(out->source_canonical);
  material_rc = inspect_material_by_storage_key(
    txn,
    pins,
    pins_available,
    dbis,
    out->source_storage,
    now_ms,
    &out->source_material,
    error
  );
  if (material_rc != OCL_PINLIB_STATUS_OK) return material_rc;
  if (material_has_decoded_pin(out->source_material) &&
      (out->source_material.is_span || out->source_material.is_linked)) {
    MDB_val source_key = key_from_string(out->source_storage);
    MDB_val source_lookup = source_key;
    MDB_val source_pin_value{};
    rc = mdb_get(txn, pins, &source_lookup, &source_pin_value);
    if (rc == MDB_SUCCESS) {
      ocl_pinlib_error source_decode_error{};
      const auto source_aggregation_rc = decode_pin_aggregation(
        out->source_material.pin,
        source_pin_value,
        &out->source_aggregation,
        &source_decode_error
      );
      ocl_pinlib_error_clear(&source_decode_error);
      if (source_aggregation_rc == OCL_PINLIB_STATUS_OK) out->source_has_dependency = true;
    } else if (rc != MDB_NOTFOUND) {
      return set_lmdb_error(error, "mdb_get(audit source pin)", rc);
    }
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ReverseAuditRow reverse_audit_row_from_fact(
  std::uint32_t reason,
  const ReverseDependencyFact& fact,
  const std::string& indexed_source_storage = std::string(),
  const std::string& indexed_target_storage = std::string()
) {
  ReverseAuditRow row{};
  row.reason = reason;
  row.aggregation = fact.has_dependency ? fact.aggregation.value : OCL_PINLIB_AGGREGATION_NONE;
  row.source_object = fact.source_canonical;
  row.target_object = fact.target_canonical;
  if (!indexed_source_storage.empty()) {
    row.indexed_source_object =
      canonical_key_from_storage_bytes(indexed_source_storage.data(), indexed_source_storage.size());
  }
  if (!indexed_target_storage.empty()) {
    row.indexed_target_object =
      canonical_key_from_storage_bytes(indexed_target_storage.data(), indexed_target_storage.size());
  }
  row.source_offset = fact.aggregation.source_offset;
  row.source_length = fact.aggregation.value == OCL_PINLIB_AGGREGATION_LINKED ?
    fact.target_material.pin.payload_length :
    fact.aggregation.source_length;
  row.target_material = fact.target_material;
  row.source_material = fact.source_material;
  return row;
}

ReverseAuditRow reverse_audit_index_row(
  std::uint32_t reason,
  const std::string& indexed_source_storage,
  const std::string& indexed_target_storage
) {
  ReverseAuditRow row{};
  row.reason = reason;
  row.aggregation = OCL_PINLIB_AGGREGATION_NONE;
  row.source_object = canonical_key_from_storage_bytes(indexed_source_storage.data(), indexed_source_storage.size());
  row.target_object = canonical_key_from_storage_bytes(indexed_target_storage.data(), indexed_target_storage.size());
  row.indexed_source_object = row.source_object;
  row.indexed_target_object = row.target_object;
  reset_material_inspect(&row.target_material);
  reset_material_inspect(&row.source_material);
  return row;
}

std::uint32_t dependency_shape_audit_reason(const ReverseDependencyFact& fact) {
  if (!fact.has_dependency) return OCL_PINLIB_REVERSE_AUDIT_REASON_NONE;
  if (fact.source_storage == fact.target_storage) return OCL_PINLIB_REVERSE_AUDIT_REASON_CYCLE;
  if (fact.source_has_dependency &&
      storage_key_from_canonical_string(fact.source_aggregation.source_object) == fact.target_storage) {
    return OCL_PINLIB_REVERSE_AUDIT_REASON_CYCLE;
  }
  if (fact.target_material.reason == OCL_PINLIB_MATERIAL_REASON_MISSING_SOURCE) {
    return OCL_PINLIB_REVERSE_AUDIT_REASON_DANGLING_SOURCE;
  }
  if (fact.target_material.reason == OCL_PINLIB_MATERIAL_REASON_SPAN_OUT_OF_BOUNDS) {
    return OCL_PINLIB_REVERSE_AUDIT_REASON_INVALID_SPAN;
  }
  if (fact.target_material.reason == OCL_PINLIB_MATERIAL_REASON_INVALID_SOURCE) {
    if (material_has_decoded_pin(fact.source_material)) {
      if (fact.aggregation.value == OCL_PINLIB_AGGREGATION_SPAN &&
          !fact.source_material.is_contiguous &&
          fact.source_material.aggregation != OCL_PINLIB_AGGREGATION_ABSENT) {
        return OCL_PINLIB_REVERSE_AUDIT_REASON_DEPTH_VIOLATION;
      }
      if (fact.aggregation.value == OCL_PINLIB_AGGREGATION_LINKED &&
          fact.source_material.is_linked) {
        return OCL_PINLIB_REVERSE_AUDIT_REASON_DEPTH_VIOLATION;
      }
    }
    return OCL_PINLIB_REVERSE_AUDIT_REASON_DEPTH_VIOLATION;
  }
  if (fact.aggregation.value == OCL_PINLIB_AGGREGATION_LINKED && fact.source_material.is_linked) {
    return OCL_PINLIB_REVERSE_AUDIT_REASON_DEPTH_VIOLATION;
  }
  if (fact.aggregation.value == OCL_PINLIB_AGGREGATION_SPAN &&
      material_has_decoded_pin(fact.source_material) &&
      !fact.source_material.is_contiguous &&
      fact.source_material.aggregation != OCL_PINLIB_AGGREGATION_ABSENT) {
    return OCL_PINLIB_REVERSE_AUDIT_REASON_DEPTH_VIOLATION;
  }
  return OCL_PINLIB_REVERSE_AUDIT_REASON_NONE;
}

ocl_pinlib_status_code build_reverse_audit_rows(
  EnvHandle* handle,
  const std::string& source_prefix,
  std::uint64_t now_ms,
  std::vector<ReverseAuditRow>* rows,
  ocl_pinlib_error* error
) {
  if (!handle || !rows) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reverse audit rows arguments are required");
  }
  rows->clear();
  if (!handle->pins_available && !handle->rvrs_available) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  TxnGuard txn;
  int rc = mdb_txn_begin(handle->env, nullptr, MDB_RDONLY, &txn.txn);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(reverse-audit)", rc);

  const MaterialDbiSet dbis = material_dbi_set_from_handle(*handle);
  std::map<std::string, ReverseDependencyFact> facts_by_target;
  std::set<std::pair<std::string, std::string>> indexed_edges;

  if (handle->pins_available) {
    CursorGuard cursor;
    rc = mdb_cursor_open(txn.txn, handle->pins, &cursor.cursor);
    if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_open(audit pins)", rc);
    bool started = false;
    while (true) {
      MDB_val key{};
      MDB_val value{};
      bool done = false;
      const auto scan_rc = cursor_next_with_prefix(
        cursor.cursor,
        &started,
        std::string(),
        &key,
        &value,
        &done,
        error
      );
      if (scan_rc != OCL_PINLIB_STATUS_OK) return scan_rc;
      if (done) break;
      if (is_lock_storage_key(key)) continue;

      const std::string target_storage = string_from_key(key);
      ReverseDependencyFact fact{};
      const auto fact_rc = load_reverse_dependency_fact(
        txn.txn,
        handle->pins,
        handle->pins_available,
        dbis,
        target_storage,
        now_ms,
        &fact,
        error
      );
      if (fact_rc != OCL_PINLIB_STATUS_OK) return fact_rc;
      if (fact.malformed_dependency) {
        if (source_prefix.empty()) {
          rows->push_back(reverse_audit_row_from_fact(
            OCL_PINLIB_REVERSE_AUDIT_REASON_MALFORMED_REF,
            fact
          ));
        }
        facts_by_target[fact.target_storage] = std::move(fact);
        continue;
      }
      if (!fact.has_dependency) continue;
      if (!key_starts_with(key_from_string(fact.source_storage), source_prefix)) continue;
      facts_by_target[fact.target_storage] = std::move(fact);
    }
  }

  if (handle->rvrs_available) {
    CursorGuard cursor;
    rc = mdb_cursor_open(txn.txn, handle->rvrs, &cursor.cursor);
    if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_open(audit rvrs)", rc);
    bool started = false;
    while (true) {
      MDB_val key{};
      MDB_val value{};
      bool done = false;
      const auto scan_rc = cursor_next_with_prefix(
        cursor.cursor,
        &started,
        source_prefix,
        &key,
        &value,
        &done,
        error
      );
      if (scan_rc != OCL_PINLIB_STATUS_OK) return scan_rc;
      if (done) break;

      const std::string indexed_source_storage = string_from_key(key);
      const std::string indexed_target_storage = string_from_key(value);
      if (indexed_source_storage.empty() || indexed_target_storage.empty()) {
        rows->push_back(reverse_audit_index_row(
          OCL_PINLIB_REVERSE_AUDIT_REASON_MALFORMED_REF,
          indexed_source_storage,
          indexed_target_storage
        ));
        continue;
      }

      indexed_edges.insert({ indexed_source_storage, indexed_target_storage });
      auto fact_it = facts_by_target.find(indexed_target_storage);
      if (fact_it == facts_by_target.end()) {
        ReverseDependencyFact fact{};
        const auto fact_rc = load_reverse_dependency_fact(
          txn.txn,
          handle->pins,
          handle->pins_available,
          dbis,
          indexed_target_storage,
          now_ms,
          &fact,
          error
        );
        if (fact_rc != OCL_PINLIB_STATUS_OK) return fact_rc;
        fact_it = facts_by_target.emplace(indexed_target_storage, std::move(fact)).first;
      }
      ReverseDependencyFact& fact = fact_it->second;
      if (fact.malformed_dependency) {
        rows->push_back(reverse_audit_row_from_fact(
          OCL_PINLIB_REVERSE_AUDIT_REASON_MALFORMED_REF,
          fact,
          indexed_source_storage,
          indexed_target_storage
        ));
      } else if (!fact.exists || !fact.has_dependency) {
        rows->push_back(reverse_audit_index_row(
          OCL_PINLIB_REVERSE_AUDIT_REASON_STALE_REF,
          indexed_source_storage,
          indexed_target_storage
        ));
      } else if (fact.source_storage != indexed_source_storage) {
        rows->push_back(reverse_audit_row_from_fact(
          OCL_PINLIB_REVERSE_AUDIT_REASON_WRONG_SOURCE,
          fact,
          indexed_source_storage,
          indexed_target_storage
        ));
      }
    }
  }

  for (const auto& entry : facts_by_target) {
    const ReverseDependencyFact& fact = entry.second;
    if (!fact.has_dependency) continue;
    if (!source_prefix.empty() && !key_starts_with(key_from_string(fact.source_storage), source_prefix)) continue;
    if (indexed_edges.find({ fact.source_storage, fact.target_storage }) == indexed_edges.end()) {
      rows->push_back(reverse_audit_row_from_fact(
        OCL_PINLIB_REVERSE_AUDIT_REASON_MISSING_REF,
        fact
      ));
    }
    const std::uint32_t shape_reason = dependency_shape_audit_reason(fact);
    if (shape_reason != OCL_PINLIB_REVERSE_AUDIT_REASON_NONE) {
      rows->push_back(reverse_audit_row_from_fact(shape_reason, fact));
    }
  }

  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code delete_key_if_exists(
  MDB_txn* txn,
  MDB_dbi dbi,
  MDB_val key,
  std::uint32_t* deleted,
  std::uint64_t* deleted_value_bytes,
  ocl_pinlib_error* error
) {
  MDB_val lookup = key;
  MDB_val value{};
  int rc = mdb_get(txn, dbi, &lookup, &value);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(delete)", rc);

  rc = mdb_del(txn, dbi, &key, nullptr);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_del(delete)", rc);

  if (deleted) *deleted += 1;
  if (deleted_value_bytes) *deleted_value_bytes += static_cast<std::uint64_t>(value.mv_size);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code put_reverse_dependency(
  MDB_txn* txn,
  MDB_dbi rvrs,
  const std::string& source_storage,
  const std::string& target_storage,
  ocl_pinlib_error* error
) {
  MDB_val key = key_from_string(source_storage);
  MDB_val value = key_from_string(target_storage);
  const int rc = mdb_put(txn, rvrs, &key, &value, MDB_NODUPDATA);
  if (rc == MDB_KEYEXIST) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(rvrs)", rc);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code delete_reverse_dependency(
  MDB_txn* txn,
  MDB_dbi rvrs,
  const std::string& source_storage,
  const std::string& target_storage,
  ocl_pinlib_error* error
) {
  MDB_val key = key_from_string(source_storage);
  MDB_val value = key_from_string(target_storage);
  const int rc = mdb_del(txn, rvrs, &key, &value);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_del(rvrs)", rc);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code reverse_dependency_exists(
  MDB_txn* txn,
  MDB_dbi rvrs,
  const std::string& source_storage,
  const std::string& target_storage,
  bool* exists,
  ocl_pinlib_error* error
) {
  if (!exists) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reverse dependency existence output is required");
  }
  *exists = false;
  MDB_cursor* cursor = nullptr;
  int rc = mdb_cursor_open(txn, rvrs, &cursor);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_open(rvrs)", rc);
  MDB_val key = key_from_string(source_storage);
  MDB_val value = key_from_string(target_storage);
  rc = mdb_cursor_get(cursor, &key, &value, MDB_GET_BOTH);
  mdb_cursor_close(cursor);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_get(rvrs)", rc);
  *exists = true;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code reverse_entry_names_source(
  MDB_txn* txn,
  MDB_dbi pins,
  const std::string& source_storage,
  const std::string& target_storage,
  bool* names_source,
  ocl_pinlib_error* error
) {
  if (!names_source) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reverse entry output is required");
  }
  *names_source = false;
  MDB_val target_key = key_from_string(target_storage);
  MDB_val target_pin_value{};
  MDB_val target_lookup = target_key;
  int rc = mdb_get(txn, pins, &target_lookup, &target_pin_value);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(rvrs target pin)", rc);

  ocl_pinlib_pin_prefix_v1 target_prefix{};
  ocl_pinlib_error decode_error{};
  const auto decode_rc = ocl_pinlib_decode_pin_prefix_v1(
    static_cast<const std::uint8_t*>(target_pin_value.mv_data),
    target_pin_value.mv_size,
    &target_prefix,
    &decode_error
  );
  ocl_pinlib_error_clear(&decode_error);
  if (decode_rc != OCL_PINLIB_STATUS_OK || target_prefix.state != OCL_PINLIB_PIN_AVAILABLE) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "reverse dependency target pin is invalid");
  }
  if (!ocl_pinlib_pin_is_span(&target_prefix) && !ocl_pinlib_pin_is_linked(&target_prefix)) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  Aggregation target_aggregation{};
  const auto aggregation_rc = decode_pin_aggregation(target_prefix, target_pin_value, &target_aggregation, error);
  if (aggregation_rc != OCL_PINLIB_STATUS_OK) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "reverse dependency target aggregation is invalid");
  }
  const std::string target_source_storage =
    storage_key_from_canonical_string(target_aggregation.source_object);
  *names_source = target_source_storage == source_storage;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code object_has_reverse_dependants(
  MDB_txn* txn,
  MDB_dbi pins,
  MDB_dbi rvrs,
  const std::string& source_storage,
  bool* referenced,
  ocl_pinlib_error* error
) {
  if (!referenced) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reverse dependency output is required");
  }
  *referenced = false;
  MDB_cursor* cursor = nullptr;
  int rc = mdb_cursor_open(txn, rvrs, &cursor);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_open(rvrs)", rc);

  MDB_val key = key_from_string(source_storage);
  MDB_val value{};
  rc = mdb_cursor_get(cursor, &key, &value, MDB_SET);
  while (rc == MDB_SUCCESS) {
    const std::string target_storage(
      static_cast<const char*>(value.mv_data),
      static_cast<std::size_t>(value.mv_size)
    );
    bool names_source = false;
    const auto entry_rc = reverse_entry_names_source(
      txn,
      pins,
      source_storage,
      target_storage,
      &names_source,
      error
    );
    if (entry_rc != OCL_PINLIB_STATUS_OK) {
      mdb_cursor_close(cursor);
      return entry_rc;
    }
    if (names_source) {
      *referenced = true;
      mdb_cursor_close(cursor);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    const int del_rc = mdb_cursor_del(cursor, 0);
    if (del_rc != MDB_SUCCESS) {
      mdb_cursor_close(cursor);
      return set_lmdb_error(error, "mdb_cursor_del(rvrs)", del_rc);
    }
    key = key_from_string(source_storage);
    rc = mdb_cursor_get(cursor, &key, &value, MDB_SET);
  }
  mdb_cursor_close(cursor);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_get(rvrs)", rc);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code delete_existing_reverse_dependency_for_target(
  MDB_txn* txn,
  MDB_dbi rvrs,
  const std::string& target_storage,
  const MDB_val& pin_value,
  ocl_pinlib_error* error
) {
  ocl_pinlib_pin_prefix_v1 prefix{};
  ocl_pinlib_error decode_error{};
  const auto decode_rc = ocl_pinlib_decode_pin_prefix_v1(
    static_cast<const std::uint8_t*>(pin_value.mv_data),
    pin_value.mv_size,
    &prefix,
    &decode_error
  );
  ocl_pinlib_error_clear(&decode_error);
  if (decode_rc != OCL_PINLIB_STATUS_OK ||
      (!ocl_pinlib_pin_is_span(&prefix) && !ocl_pinlib_pin_is_linked(&prefix))) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  Aggregation aggregation{};
  const auto aggregation_rc = decode_pin_aggregation(prefix, pin_value, &aggregation, error);
  if (aggregation_rc != OCL_PINLIB_STATUS_OK) return aggregation_rc;
  const std::string source_storage = storage_key_from_canonical_string(aggregation.source_object);
  return delete_reverse_dependency(txn, rvrs, source_storage, target_storage, error);
}

bool write_overwrite_requested(std::uint32_t flags) {
  return (flags & OCL_PINLIB_WRITE_OVERWRITE) != 0;
}

ocl_pinlib_status_code reverse_dependants_compatible_with_replacement(
  MDB_txn* txn,
  MDB_dbi pins,
  MDB_dbi rvrs,
  const std::string& source_storage,
  std::uint32_t replacement_aggregation,
  std::uint64_t replacement_payload_length,
  bool* compatible,
  ocl_pinlib_error* error
) {
  if (!compatible) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "replacement compatibility output is required");
  }
  *compatible = true;
  MDB_cursor* cursor = nullptr;
  int rc = mdb_cursor_open(txn, rvrs, &cursor);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_open(rvrs)", rc);

  MDB_val key = key_from_string(source_storage);
  MDB_val value{};
  rc = mdb_cursor_get(cursor, &key, &value, MDB_SET);
  while (rc == MDB_SUCCESS) {
    const std::string target_storage(
      static_cast<const char*>(value.mv_data),
      static_cast<std::size_t>(value.mv_size)
    );
    bool names_source = false;
    const auto entry_rc = reverse_entry_names_source(
      txn,
      pins,
      source_storage,
      target_storage,
      &names_source,
      error
    );
    if (entry_rc != OCL_PINLIB_STATUS_OK) {
      mdb_cursor_close(cursor);
      return entry_rc;
    }
    if (!names_source) {
      const int del_rc = mdb_cursor_del(cursor, 0);
      if (del_rc != MDB_SUCCESS) {
        mdb_cursor_close(cursor);
        return set_lmdb_error(error, "mdb_cursor_del(rvrs)", del_rc);
      }
      key = key_from_string(source_storage);
      rc = mdb_cursor_get(cursor, &key, &value, MDB_SET);
      continue;
    }

    MDB_val target_key = key_from_string(target_storage);
    MDB_val target_lookup = target_key;
    MDB_val target_pin_value{};
    const int target_rc = mdb_get(txn, pins, &target_lookup, &target_pin_value);
    if (target_rc != MDB_SUCCESS) {
      mdb_cursor_close(cursor);
      return target_rc == MDB_NOTFOUND ?
        set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "reverse dependency target pin disappeared") :
        set_lmdb_error(error, "mdb_get(rvrs target pin)", target_rc);
    }

    ocl_pinlib_pin_prefix_v1 target_prefix{};
    ocl_pinlib_error decode_error{};
    const auto decode_rc = ocl_pinlib_decode_pin_prefix_v1(
      static_cast<const std::uint8_t*>(target_pin_value.mv_data),
      target_pin_value.mv_size,
      &target_prefix,
      &decode_error
    );
    ocl_pinlib_error_clear(&decode_error);
    if (decode_rc != OCL_PINLIB_STATUS_OK) {
      mdb_cursor_close(cursor);
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "reverse dependency target pin is invalid");
    }

    Aggregation target_aggregation{};
    const auto aggregation_rc = decode_pin_aggregation(target_prefix, target_pin_value, &target_aggregation, error);
    if (aggregation_rc != OCL_PINLIB_STATUS_OK) {
      mdb_cursor_close(cursor);
      return aggregation_rc;
    }

    bool ok = false;
    if (target_aggregation.value == OCL_PINLIB_AGGREGATION_SPAN) {
      ok = (replacement_aggregation == OCL_PINLIB_AGGREGATION_CONTIGUOUS ||
            replacement_aggregation == OCL_PINLIB_AGGREGATION_ABSENT) &&
        target_aggregation.source_offset <= replacement_payload_length &&
        target_aggregation.source_length <= replacement_payload_length - target_aggregation.source_offset;
    } else if (target_aggregation.value == OCL_PINLIB_AGGREGATION_LINKED) {
      ok = replacement_aggregation != OCL_PINLIB_AGGREGATION_LINKED &&
        replacement_payload_length == target_prefix.payload_length;
    }
    if (!ok) {
      *compatible = false;
      mdb_cursor_close(cursor);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    rc = mdb_cursor_get(cursor, &key, &value, MDB_NEXT_DUP);
  }
  mdb_cursor_close(cursor);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  return set_lmdb_error(error, "mdb_cursor_get(rvrs)", rc);
}

bool value_bytes_equal(const MDB_val& value, const std::uint8_t* bytes, std::size_t length) {
  if (value.mv_size != length) return false;
  if (length == 0) return true;
  return std::memcmp(value.mv_data, bytes, length) == 0;
}

bool value_vector_equal(const MDB_val& value, const std::vector<std::uint8_t>& bytes) {
  return value_bytes_equal(value, bytes.data(), bytes.size());
}

ocl_pinlib_status_code existing_dependency_publish_matches(
  MDB_txn* txn,
  MDB_dbi pins,
  MDB_dbi head,
  MDB_dbi rvrs,
  const MDB_val& object_key,
  const std::string& object_storage,
  const std::vector<std::uint8_t>& expected_pin_value,
  const std::uint8_t* expected_head,
  std::size_t expected_head_length,
  const std::string& source_storage,
  bool* matches,
  ocl_pinlib_error* error
) {
  if (!matches) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "existing publish match output is required");
  }
  *matches = false;

  MDB_val pin_lookup = object_key;
  MDB_val existing_pin{};
  int rc = mdb_get(txn, pins, &pin_lookup, &existing_pin);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(existing pin)", rc);
  if (!value_vector_equal(existing_pin, expected_pin_value)) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val head_key = key_from_vector(head_key_storage);
  MDB_val head_lookup = head_key;
  MDB_val existing_head{};
  rc = mdb_get(txn, head, &head_lookup, &existing_head);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(existing head)", rc);
  if (!value_bytes_equal(existing_head, expected_head, expected_head_length)) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  bool edge_exists = false;
  const auto edge_rc = reverse_dependency_exists(
    txn,
    rvrs,
    source_storage,
    object_storage,
    &edge_exists,
    error
  );
  if (edge_rc != OCL_PINLIB_STATUS_OK) return edge_rc;
  *matches = edge_exists;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code delete_existing_material_for_overwrite(
  MDB_txn* txn,
  EnvHandle* handle,
  const std::string& object_text,
  MDB_val object_key,
  std::uint64_t now_ms,
  std::uint32_t replacement_aggregation,
  std::uint64_t replacement_payload_length,
  ocl_pinlib_error* error
) {
  (void)now_ms;
  bool source_referenced = false;
  auto rc = object_has_reverse_dependants(
    txn,
    handle->pins,
    handle->rvrs,
    object_text,
    &source_referenced,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (source_referenced) {
    bool compatible = false;
    rc = reverse_dependants_compatible_with_replacement(
      txn,
      handle->pins,
      handle->rvrs,
      object_text,
      replacement_aggregation,
      replacement_payload_length,
      &compatible,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (!compatible) {
      return set_error(error, OCL_PINLIB_STATUS_REFERENCED, "material is referenced by incompatible span or linked pins");
    }
  }

  bool delete_chunks = false;
  std::uint32_t chunk_count = 0;
  bool have_existing_pin = false;
  MDB_val existing_pin_value{};
  MDB_val lookup = object_key;
  MDB_val pin_value{};
  int lmdb_rc = mdb_get(txn, handle->pins, &lookup, &pin_value);
  if (lmdb_rc == MDB_SUCCESS) {
    have_existing_pin = true;
    existing_pin_value = pin_value;
    ocl_pinlib_pin_prefix_v1 prefix{};
    ocl_pinlib_error decode_error{};
    const auto decode_rc = ocl_pinlib_decode_pin_prefix_v1(
      static_cast<const std::uint8_t*>(pin_value.mv_data),
      pin_value.mv_size,
      &prefix,
      &decode_error
    );
    ocl_pinlib_error_clear(&decode_error);
    if (decode_rc == OCL_PINLIB_STATUS_OK) {
      delete_chunks = ocl_pinlib_pin_is_contiguous(&prefix) != 0;
      chunk_count = prefix.chunk_count;
    }
  } else if (lmdb_rc != MDB_NOTFOUND) {
    return set_lmdb_error(error, "mdb_get(pins/overwrite)", lmdb_rc);
  }

  if (have_existing_pin) {
    rc = delete_existing_reverse_dependency_for_target(txn, handle->rvrs, object_text, existing_pin_value, error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
  }

  std::uint32_t deleted = 0;
  std::uint64_t bytes = 0;
  rc = delete_key_if_exists(txn, handle->pins, object_key, &deleted, &bytes, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val head_key = key_from_vector(head_key_storage);
  deleted = 0;
  bytes = 0;
  rc = delete_key_if_exists(txn, handle->head, head_key, &deleted, &bytes, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  if (delete_chunks) {
    for (std::uint32_t index = 0; index < chunk_count; index += 1) {
      const std::string key_text = chunk_key(object_text, index);
      MDB_val chunk_key_value = key_from_string(key_text);
      deleted = 0;
      bytes = 0;
      rc = delete_key_if_exists(txn, handle->chnk, chunk_key_value, &deleted, &bytes, error);
      if (rc != OCL_PINLIB_STATUS_OK) return rc;
    }
  }

  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

void mark_gc_execute_skipped(ocl_pinlib_gc_execute_result_v1* out) {
  if (!out) return;
  out->skipped = 1;
}

void mark_gc_execute_applied(
  ocl_pinlib_gc_execute_result_v1* out,
  std::uint32_t reason,
  std::uint32_t target
) {
  if (!out) return;
  out->applied = 1;
  out->skipped = 0;
  out->reason = reason;
  out->target = target;
}

ocl_pinlib_status_code delete_pin_material_sidecars(
  MDB_txn* txn,
  const MaterialDbiSet& dbis,
  const std::string& object_text,
  const ocl_pinlib_material_inspect_v1& material,
  ocl_pinlib_gc_execute_result_v1* out,
  ocl_pinlib_error* error
) {
  if (!material_has_decoded_pin(material)) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  if (out) {
    out->deleted_byte_length = material.pin.byte_length;
    out->deleted_payload_length = material.pin.payload_length;
  }

  if (dbis.head_available) {
    MDB_val object_key = key_from_string(object_text);
    const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
    MDB_val key = key_from_vector(head_key_storage);
    std::uint32_t deleted = 0;
    std::uint64_t bytes = 0;
    const auto rc = delete_key_if_exists(txn, dbis.head, key, &deleted, &bytes, error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (out) {
      out->deleted_head += deleted;
      out->deleted_value_bytes += bytes;
    }
  }

  if (!dbis.chnk_available) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  for (std::uint32_t index = 0; index < material.pin.chunk_count; index += 1) {
    const std::string key_text = chunk_key(object_text, index);
    MDB_val key = key_from_string(key_text);
    std::uint32_t deleted = 0;
    std::uint64_t bytes = 0;
    const auto rc = delete_key_if_exists(txn, dbis.chnk, key, &deleted, &bytes, error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (out) {
      out->deleted_chunk_count += deleted;
      out->deleted_value_bytes += bytes;
    }
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code execute_pin_gc(
  MDB_txn* txn,
  MDB_dbi pins,
  MDB_dbi rvrs,
  bool locks_available,
  MDB_dbi locks,
  const MaterialDbiSet& dbis,
  const ocl_pinlib_gc_execute_options* options,
  ocl_pinlib_gc_execute_result_v1* out,
  ocl_pinlib_error* error
) {
  const std::string object_text = storage_key_from_canonical_bytes(options->object, options->object_length);
  MDB_val object_key = key_from_string(object_text);

  bool active_lock = false;
  auto rc = active_lock_exists_for_object(
    txn,
    locks_available,
    locks,
    object_key.mv_data,
    object_key.mv_size,
    options->now_ms,
    &active_lock,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (active_lock) {
    mark_gc_execute_skipped(out);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  bool source_referenced = false;
  rc = object_has_reverse_dependants(
    txn,
    pins,
    rvrs,
    object_text,
    &source_referenced,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (source_referenced) {
    mark_gc_execute_skipped(out);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  MDB_val pin_value{};
  MDB_val lookup = object_key;
  int lmdb_rc = mdb_get(txn, pins, &lookup, &pin_value);
  if (lmdb_rc == MDB_NOTFOUND) {
    mark_gc_execute_skipped(out);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pins)", lmdb_rc);

  ocl_pinlib_material_inspect_v1 material{};
  rc = read_material_from_pin_value(
    txn,
    pins,
    true,
    object_text,
    pin_value,
    options->now_ms,
    true,
    &dbis,
    &material,
    nullptr,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  const auto current_reason = gc_reason_for_material(material);
  if (current_reason != options->reason) {
    mark_gc_execute_skipped(out);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  rc = delete_pin_material_sidecars(txn, dbis, object_text, material, out, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  rc = delete_existing_reverse_dependency_for_target(txn, rvrs, object_text, pin_value, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  std::uint32_t deleted = 0;
  std::uint64_t bytes = 0;
  rc = delete_key_if_exists(txn, pins, object_key, &deleted, &bytes, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (deleted == 0) {
    mark_gc_execute_skipped(out);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (out) {
    out->deleted_pin += deleted;
    out->deleted_value_bytes += bytes;
  }
  mark_gc_execute_applied(out, options->reason, options->target);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

struct MaterialClosureDeleteState {
  std::map<std::string, std::uint8_t> visit_state;
  std::vector<std::string> deletion_order;
  std::vector<std::pair<std::string, std::string>> stale_edges;
  std::uint64_t max_object_count = 0;
};

struct LinkedDependantRelinkTarget {
  std::string target_storage;
  std::vector<std::uint8_t> pin_value;
};

ocl_pinlib_status_code collect_material_delete_closure(
  MDB_txn* txn,
  MDB_dbi pins,
  MDB_dbi rvrs,
  const std::string& source_storage,
  MaterialClosureDeleteState* state,
  ocl_pinlib_error* error
) {
  if (!state) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material closure state is required");
  }
  auto found = state->visit_state.find(source_storage);
  if (found != state->visit_state.end()) {
    if (found->second == 1) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "material closure contains dependency cycle");
    }
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (state->visit_state.size() >= state->max_object_count) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material closure exceeds max_object_count");
  }
  state->visit_state[source_storage] = 1;

  CursorGuard cursor;
  int rc = mdb_cursor_open(txn, rvrs, &cursor.cursor);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_open(material closure rvrs)", rc);
  MDB_val key = key_from_string(source_storage);
  MDB_val value{};
  rc = mdb_cursor_get(cursor.cursor, &key, &value, MDB_SET);
  while (rc == MDB_SUCCESS) {
    const std::string target_storage = string_from_key(value);
    bool names_source = false;
    const auto names_rc = reverse_entry_names_source(
      txn,
      pins,
      source_storage,
      target_storage,
      &names_source,
      error
    );
    if (names_rc != OCL_PINLIB_STATUS_OK) return names_rc;
    if (names_source) {
      const auto collect_rc = collect_material_delete_closure(
        txn,
        pins,
        rvrs,
        target_storage,
        state,
        error
      );
      if (collect_rc != OCL_PINLIB_STATUS_OK) return collect_rc;
    } else {
      state->stale_edges.push_back({ source_storage, target_storage });
    }
    rc = mdb_cursor_get(cursor.cursor, &key, &value, MDB_NEXT_DUP);
  }
  if (rc != MDB_NOTFOUND) return set_lmdb_error(error, "mdb_cursor_get(material closure rvrs)", rc);

  state->visit_state[source_storage] = 2;
  state->deletion_order.push_back(source_storage);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code delete_material_object_in_txn(
  MDB_txn* txn,
  MDB_dbi pins,
  MDB_dbi rvrs,
  const MaterialDbiSet& dbis,
  const std::string& object_text,
  std::uint64_t now_ms,
  ocl_pinlib_material_closure_delete_result_v1* out,
  ocl_pinlib_error* error
) {
  MDB_val object_key = key_from_string(object_text);
  MDB_val lookup = object_key;
  MDB_val pin_value{};
  int rc = mdb_get(txn, pins, &lookup, &pin_value);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(material closure pin)", rc);

  ocl_pinlib_material_inspect_v1 material{};
  auto status = read_material_from_pin_value(
    txn,
    pins,
    true,
    object_text,
    pin_value,
    now_ms,
    true,
    &dbis,
    &material,
    nullptr,
    error
  );
  if (status != OCL_PINLIB_STATUS_OK) return status;

  std::uint32_t deleted_head = 0;
  std::uint64_t deleted_head_bytes = 0;
  if (dbis.head_available) {
    const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
    MDB_val head_key = key_from_vector(head_key_storage);
    status = delete_key_if_exists(txn, dbis.head, head_key, &deleted_head, &deleted_head_bytes, error);
    if (status != OCL_PINLIB_STATUS_OK) return status;
  }

  std::uint32_t deleted_chunk_count = 0;
  std::uint64_t deleted_payload_bytes = 0;
  if (dbis.chnk_available && material.is_contiguous) {
    for (std::uint32_t index = 0; index < material.pin.chunk_count; index += 1) {
      const std::string key_text = chunk_key(object_text, index);
      MDB_val chunk_key_value = key_from_string(key_text);
      std::uint32_t deleted_chunk = 0;
      std::uint64_t deleted_chunk_bytes = 0;
      status = delete_key_if_exists(txn, dbis.chnk, chunk_key_value, &deleted_chunk, &deleted_chunk_bytes, error);
      if (status != OCL_PINLIB_STATUS_OK) return status;
      deleted_chunk_count += deleted_chunk;
      deleted_payload_bytes += deleted_chunk_bytes;
    }
  }

  status = delete_existing_reverse_dependency_for_target(txn, rvrs, object_text, pin_value, error);
  if (status != OCL_PINLIB_STATUS_OK) return status;

  MDB_val source_key = key_from_string(object_text);
  const int outgoing_rc = mdb_del(txn, rvrs, &source_key, nullptr);
  if (outgoing_rc != MDB_SUCCESS && outgoing_rc != MDB_NOTFOUND) {
    return set_lmdb_error(error, "mdb_del(material closure outgoing rvrs)", outgoing_rc);
  }

  std::uint32_t deleted = 0;
  std::uint64_t bytes = 0;
  status = delete_key_if_exists(txn, pins, object_key, &deleted, &bytes, error);
  if (status != OCL_PINLIB_STATUS_OK) return status;
  if (deleted == 0) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  if (out) {
    out->deleted_object_count += 1;
    out->deleted_pin += deleted;
    out->deleted_pin_value_bytes += bytes;
    out->deleted_head += deleted_head;
    out->deleted_chunk_count += deleted_chunk_count;
    out->deleted_head_bytes += deleted_head_bytes;
    out->deleted_payload_bytes += deleted_payload_bytes;
    out->deleted_value_bytes += bytes + deleted_head_bytes + deleted_payload_bytes;
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code relink_linked_dependants_in_txn(
  MDB_txn* txn,
  EnvHandle* handle,
  const std::string& source_storage,
  const std::string& replacement_source_storage,
  const std::string& replacement_source_canonical,
  const std::string& target_prefix_storage,
  std::uint64_t now_ms,
  std::uint64_t pin_updated_at_ms,
  std::uint64_t max_target_count,
  ocl_pinlib_linked_dependants_relink_result_v1* out,
  ocl_pinlib_error* error
) {
  MDB_val replacement_source_key = key_from_string(replacement_source_storage);
  MDB_val replacement_lookup = replacement_source_key;
  MDB_val replacement_pin_value{};
  int rc = mdb_get(txn, handle->pins, &replacement_lookup, &replacement_pin_value);
  if (rc == MDB_NOTFOUND) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "linked dependant replacement source pin is missing");
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(relink replacement source)", rc);

  ocl_pinlib_pin_prefix_v1 replacement_prefix{};
  auto status = ocl_pinlib_decode_pin_prefix_v1(
    static_cast<const std::uint8_t*>(replacement_pin_value.mv_data),
    replacement_pin_value.mv_size,
    &replacement_prefix,
    error
  );
  if (status != OCL_PINLIB_STATUS_OK) return status;
  if (replacement_prefix.state != OCL_PINLIB_PIN_AVAILABLE) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "linked dependant replacement source pin is not available");
  }
  if (now_ms != 0 && replacement_prefix.expires_at_ms != 0 && replacement_prefix.expires_at_ms <= now_ms) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "linked dependant replacement source pin is expired");
  }
  if (ocl_pinlib_pin_is_linked(&replacement_prefix)) {
    return set_error(error, OCL_PINLIB_STATUS_UNSUPPORTED, "linked dependant replacement source must not be linked");
  }

  Aggregation replacement_aggregation{};
  if (ocl_pinlib_pin_is_span(&replacement_prefix)) {
    const auto aggregation_rc = decode_pin_aggregation(
      replacement_prefix,
      replacement_pin_value,
      &replacement_aggregation,
      error
    );
    if (aggregation_rc != OCL_PINLIB_STATUS_OK) return aggregation_rc;
  }

  std::vector<LinkedDependantRelinkTarget> relink_targets;
  std::vector<std::pair<std::string, std::string>> stale_edges;
  std::uint64_t visited_ref_count = 0;
  std::uint64_t incompatible_count = 0;

  CursorGuard cursor;
  rc = mdb_cursor_open(txn, handle->rvrs, &cursor.cursor);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_open(relink rvrs)", rc);

  MDB_val key = key_from_string(source_storage);
  MDB_val value{};
  rc = mdb_cursor_get(cursor.cursor, &key, &value, MDB_SET);
  while (rc == MDB_SUCCESS) {
    visited_ref_count += 1;
    if (out) out->visited_ref_count = visited_ref_count;
    if (visited_ref_count > max_target_count) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked dependant relink exceeds max_target_count");
    }

    const std::string target_storage = string_from_key(value);
    bool names_source = false;
    const auto names_rc = reverse_entry_names_source(
      txn,
      handle->pins,
      source_storage,
      target_storage,
      &names_source,
      error
    );
    if (names_rc != OCL_PINLIB_STATUS_OK) return names_rc;
    if (!names_source) {
      stale_edges.push_back({ source_storage, target_storage });
      rc = mdb_cursor_get(cursor.cursor, &key, &value, MDB_NEXT_DUP);
      continue;
    }

    MDB_val target_key = key_from_string(target_storage);
    if (!target_prefix_storage.empty() && !key_starts_with(target_key, target_prefix_storage)) {
      if (out) out->skipped_target_count += 1;
      rc = mdb_cursor_get(cursor.cursor, &key, &value, MDB_NEXT_DUP);
      continue;
    }

    MDB_val target_lookup = target_key;
    MDB_val target_pin_value{};
    const int target_rc = mdb_get(txn, handle->pins, &target_lookup, &target_pin_value);
    if (target_rc != MDB_SUCCESS) {
      return target_rc == MDB_NOTFOUND ?
        set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked dependant target pin disappeared") :
        set_lmdb_error(error, "mdb_get(relink target pin)", target_rc);
    }

    ocl_pinlib_pin_prefix_v1 target_prefix{};
    ocl_pinlib_error decode_error{};
    const auto decode_rc = ocl_pinlib_decode_pin_prefix_v1(
      static_cast<const std::uint8_t*>(target_pin_value.mv_data),
      target_pin_value.mv_size,
      &target_prefix,
      &decode_error
    );
    ocl_pinlib_error_clear(&decode_error);
    if (decode_rc != OCL_PINLIB_STATUS_OK || target_prefix.state != OCL_PINLIB_PIN_AVAILABLE) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked dependant target pin is invalid");
    }

    Aggregation target_aggregation{};
    const auto target_aggregation_rc = decode_pin_aggregation(
      target_prefix,
      target_pin_value,
      &target_aggregation,
      error
    );
    if (target_aggregation_rc != OCL_PINLIB_STATUS_OK) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "linked dependant target aggregation is invalid");
    }
    if (target_aggregation.value != OCL_PINLIB_AGGREGATION_LINKED ||
        replacement_source_storage == target_storage ||
        replacement_prefix.payload_length != target_prefix.payload_length ||
        (ocl_pinlib_pin_is_span(&replacement_prefix) &&
         storage_key_from_canonical_string(replacement_aggregation.source_object) == target_storage)) {
      incompatible_count += 1;
      rc = mdb_cursor_get(cursor.cursor, &key, &value, MDB_NEXT_DUP);
      continue;
    }
    if (pin_updated_at_ms < target_prefix.created_at_ms) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked dependant relink updated_at_ms is before target created_at_ms");
    }

    bool lock_found = false;
    ocl_pinlib_lock_v1 lock{};
    const auto lock_rc = read_lock_for_key(
      txn,
      handle->locks,
      target_key,
      now_ms,
      &lock_found,
      &lock,
      error
    );
    if (lock_rc != OCL_PINLIB_STATUS_OK) return lock_rc;
    if (lock_found && !lock.is_expired) {
      return set_error(error, OCL_PINLIB_STATUS_LOCKED, "linked dependant target has active lock");
    }

    const auto pin_body = encode_linked_pin_body(replacement_source_canonical);
    LinkedDependantRelinkTarget target;
    target.target_storage = target_storage;
    const auto build_rc = build_pin_value_from_facts(
      target_prefix.created_at_ms,
      pin_updated_at_ms,
      target_prefix.expires_at_ms,
      target_prefix.header_length,
      replacement_prefix.payload_length,
      0,
      OCL_PINLIB_AGGREGATION_LINKED,
      &pin_body,
      &target.pin_value,
      error
    );
    if (build_rc != OCL_PINLIB_STATUS_OK) return build_rc;
    relink_targets.push_back(std::move(target));
    rc = mdb_cursor_get(cursor.cursor, &key, &value, MDB_NEXT_DUP);
  }
  if (rc != MDB_NOTFOUND) return set_lmdb_error(error, "mdb_cursor_get(relink rvrs)", rc);

  if (out) out->incompatible_target_count = incompatible_count;
  if (incompatible_count != 0) {
    return set_error(error, OCL_PINLIB_STATUS_REFERENCED, "linked dependant relink has incompatible targets");
  }

  for (const auto& edge : stale_edges) {
    const auto stale_rc = delete_reverse_dependency(txn, handle->rvrs, edge.first, edge.second, error);
    if (stale_rc != OCL_PINLIB_STATUS_OK) return stale_rc;
    if (out) out->stale_ref_count += 1;
  }

  for (const LinkedDependantRelinkTarget& target : relink_targets) {
    const auto put_edge_rc = put_reverse_dependency(
      txn,
      handle->rvrs,
      replacement_source_storage,
      target.target_storage,
      error
    );
    if (put_edge_rc != OCL_PINLIB_STATUS_OK) return put_edge_rc;

    MDB_val target_key = key_from_string(target.target_storage);
    MDB_val pin_data = val_from_bytes(target.pin_value.data(), target.pin_value.size());
    rc = mdb_put(txn, handle->pins, &target_key, &pin_data, 0);
    if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(relinked target pin)", rc);

    const auto delete_edge_rc = delete_reverse_dependency(
      txn,
      handle->rvrs,
      source_storage,
      target.target_storage,
      error
    );
    if (delete_edge_rc != OCL_PINLIB_STATUS_OK) return delete_edge_rc;
    if (out) out->relinked_target_count += 1;
  }

  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code execute_sidecar_gc(
  MDB_txn* txn,
  bool pins_available,
  MDB_dbi pins,
  bool locks_available,
  MDB_dbi locks,
  const MaterialDbiSet& dbis,
  const ocl_pinlib_gc_execute_options* options,
  ocl_pinlib_gc_execute_result_v1* out,
  ocl_pinlib_error* error
) {
  const auto target = static_cast<ocl_pinlib_gc_target>(options->target);
  GcPlanPhase phase = GcPlanPhase::Head;
  MDB_dbi dbi = 0;
  bool dbi_available = false;
  if (target == OCL_PINLIB_GC_TARGET_HEAD) {
    phase = GcPlanPhase::Head;
  } else if (target == OCL_PINLIB_GC_TARGET_CHNK) {
    phase = GcPlanPhase::Chnk;
  } else {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "GC sidecar target is invalid");
  }

  auto rc = material_dbi_for_phase(txn, &dbis, phase, &dbi, &dbi_available, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (!dbi_available) {
    mark_gc_execute_skipped(out);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  const MDB_val target_key = val_from_bytes(options->target_key, options->target_key_length);
  MDB_val object_key = target_key;
  bool orphan = false;
  if (phase == GcPlanPhase::Chnk) {
    std::uint32_t chunk_number = 0;
    std::size_t object_length = target_key.mv_size;
    if (!parse_chunk_key(target_key, &object_length, &chunk_number)) {
      orphan = true;
    } else {
      object_key.mv_size = object_length;
      bool referenced = false;
      rc = chunk_is_referenced_by_pin(
        txn,
        pins_available,
        pins,
        object_key.mv_data,
        object_key.mv_size,
        chunk_number,
        &referenced,
        error
      );
      if (rc != OCL_PINLIB_STATUS_OK) return rc;
      orphan = !referenced;
    }
  } else if (phase == GcPlanPhase::Head) {
    bool pin_exists = false;
    rc = pin_exists_for_object(
      txn,
      pins_available,
      pins,
      object_key.mv_data,
      object_key.mv_size,
      &pin_exists,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    orphan = !pin_exists;
  }

  const std::string requested_object = storage_key_from_canonical_bytes(options->object, options->object_length);
  if (object_key.mv_size != requested_object.size() ||
      std::memcmp(object_key.mv_data, requested_object.data(), object_key.mv_size) != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "GC execute object does not match target key");
  }
  if (!orphan) {
    mark_gc_execute_skipped(out);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  bool active_lock = false;
  rc = active_lock_exists_for_object(
    txn,
    locks_available,
    locks,
    object_key.mv_data,
    object_key.mv_size,
    options->now_ms,
    &active_lock,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (active_lock) {
    mark_gc_execute_skipped(out);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  std::uint32_t deleted = 0;
  std::uint64_t bytes = 0;
  rc = delete_key_if_exists(txn, dbi, target_key, &deleted, &bytes, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (deleted == 0) {
    mark_gc_execute_skipped(out);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  if (out) {
    if (target == OCL_PINLIB_GC_TARGET_HEAD) out->deleted_head += deleted;
    if (target == OCL_PINLIB_GC_TARGET_CHNK) {
      out->deleted_chunk_count += deleted;
      out->deleted_payload_length += bytes;
    }
    out->deleted_value_bytes += bytes;
  }
  mark_gc_execute_applied(out, options->reason, options->target);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

void count_gc_reason(
  ocl_pinlib_material_summary_v1* out,
  ocl_pinlib_gc_reason reason
) {
  if (reason == OCL_PINLIB_GC_REASON_NONE) return;
  out->gc_candidate_count += 1;
  if (static_cast<std::uint32_t>(reason) < OCL_PINLIB_GC_REASON_COUNT) {
    out->gc_reason_counts[reason] += 1;
  }
}

void count_pin_material(
  ocl_pinlib_material_summary_v1* out,
  const ocl_pinlib_material_inspect_v1& material,
  std::uint64_t pin_value_length
) {
  out->pin_count += 1;
  out->pin_value_bytes += pin_value_length;
  if (material.status < OCL_PINLIB_MATERIAL_STATUS_COUNT) {
    out->material_status_counts[material.status] += 1;
  }
  if (material.reason < OCL_PINLIB_MATERIAL_REASON_COUNT) {
    out->material_reason_counts[material.reason] += 1;
  }

  if (material_has_decoded_pin(material)) {
    out->decoded_pin_count += 1;
    if (material.pin.state < OCL_PINLIB_PIN_STATE_COUNT) {
      out->pin_state_counts[material.pin.state] += 1;
    }
    out->logical_bytes += material.pin.byte_length;
    out->header_bytes += material.pin.header_length;
    out->payload_bytes += material.pin.payload_length;
    if (material.is_contiguous) {
      out->contiguous_pin_count += 1;
      out->contiguous_payload_bytes += material.pin.payload_length;
      out->planned_chunk_count += material.pin.chunk_count;
    } else if (material.is_span) {
      out->span_pin_count += 1;
      out->span_payload_bytes += material.pin.payload_length;
    } else if (material.is_linked) {
      out->linked_pin_count += 1;
      out->linked_payload_bytes += material.pin.payload_length;
    }
  } else if (material.status == OCL_PINLIB_MATERIAL_CORRUPT &&
             material.reason == OCL_PINLIB_MATERIAL_REASON_INVALID_PIN) {
    out->invalid_pin_count += 1;
  }

  count_gc_reason(out, gc_reason_for_material(material));
}

void count_sidecar(
  ocl_pinlib_material_summary_v1* out,
  GcPlanPhase phase,
  std::uint64_t value_length
) {
  if (phase == GcPlanPhase::Head) {
    out->sidecar_head_count += 1;
    out->sidecar_head_bytes += value_length;
  } else if (phase == GcPlanPhase::Chnk) {
    out->sidecar_chunk_count += 1;
    out->sidecar_chunk_bytes += value_length;
  }
}

void count_orphan_sidecar(
  ocl_pinlib_material_summary_v1* out,
  GcPlanPhase phase,
  std::uint64_t value_length
) {
  if (phase == GcPlanPhase::Head) {
    out->orphan_head_count += 1;
    out->orphan_head_bytes += value_length;
  } else if (phase == GcPlanPhase::Chnk) {
    out->orphan_chunk_count += 1;
    out->orphan_chunk_bytes += value_length;
  }
  count_gc_reason(out, orphan_reason_for_gc_phase(phase));
}

ocl_pinlib_status_code summarize_pins(
  MDB_txn* txn,
  MDB_dbi pins,
  const MaterialDbiSet& dbis,
  const std::string& prefix,
  std::uint64_t now_ms,
  ocl_pinlib_material_summary_v1* out,
  ocl_pinlib_error* error
) {
  MDB_cursor* cursor = nullptr;
  int rc = mdb_cursor_open(txn, pins, &cursor);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_open(summary-pins)", rc);

  bool started = false;
  while (true) {
    MDB_val key{};
    MDB_val value{};
    bool done = false;
    const auto scan_rc = cursor_next_with_prefix(
      cursor,
      &started,
      prefix,
      &key,
      &value,
      &done,
      error
    );
    if (scan_rc != OCL_PINLIB_STATUS_OK) {
      mdb_cursor_close(cursor);
      return scan_rc;
    }
    if (done) break;
    if (is_lock_storage_key(key)) continue;

    ocl_pinlib_material_inspect_v1 material{};
    const std::string object_text = string_from_key(key);
    const auto read_rc = read_material_from_pin_value(
      txn,
      pins,
      true,
      object_text,
      value,
      now_ms,
      true,
      &dbis,
      &material,
      nullptr,
      error
    );
    if (read_rc != OCL_PINLIB_STATUS_OK) {
      mdb_cursor_close(cursor);
      return read_rc;
    }
    count_pin_material(out, material, static_cast<std::uint64_t>(value.mv_size));
  }

  mdb_cursor_close(cursor);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code summarize_sidecars(
  MDB_txn* txn,
  bool pins_available,
  MDB_dbi pins,
  bool locks_available,
  MDB_dbi locks,
  const MaterialDbiSet& dbis,
  GcPlanPhase phase,
  const std::string& prefix,
  std::uint64_t now_ms,
  ocl_pinlib_material_summary_v1* out,
  ocl_pinlib_error* error
) {
  MDB_dbi dbi = 0;
  bool available = false;
  const auto dbi_rc = material_dbi_for_phase(txn, &dbis, phase, &dbi, &available, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  if (!available) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  MDB_cursor* cursor = nullptr;
  int rc = mdb_cursor_open(txn, dbi, &cursor);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_open(summary-sidecar)", rc);

  std::string scan_prefix = prefix;
  if (phase == GcPlanPhase::Head) {
    scan_prefix = head_scan_prefix(prefix);
  }

  bool started = false;
  while (true) {
    MDB_val key{};
    MDB_val value{};
    bool done = false;
    const auto scan_rc = cursor_next_with_prefix(
      cursor,
      &started,
      scan_prefix,
      &key,
      &value,
      &done,
      error
    );
    if (scan_rc != OCL_PINLIB_STATUS_OK) {
      mdb_cursor_close(cursor);
      return scan_rc;
    }
    if (done) break;

    count_sidecar(out, phase, static_cast<std::uint64_t>(value.mv_size));

    bool orphan = false;
    MDB_val object_key = key;
    if (phase == GcPlanPhase::Chnk) {
      std::uint32_t chunk_number = 0;
      std::size_t object_length = key.mv_size;
      if (!parse_chunk_key(key, &object_length, &chunk_number)) {
        orphan = true;
      } else {
        object_key.mv_size = object_length;
        bool referenced = false;
        const auto referenced_rc = chunk_is_referenced_by_pin(
          txn,
          pins_available,
          pins,
          object_key.mv_data,
          object_key.mv_size,
          chunk_number,
          &referenced,
          error
        );
        if (referenced_rc != OCL_PINLIB_STATUS_OK) {
          mdb_cursor_close(cursor);
          return referenced_rc;
        }
      orphan = !referenced;
    }
  } else if (phase == GcPlanPhase::Head) {
      bool pin_exists = false;
      const auto exists_rc = pin_exists_for_object(
        txn,
        pins_available,
        pins,
        object_key.mv_data,
        object_key.mv_size,
        &pin_exists,
        error
      );
      if (exists_rc != OCL_PINLIB_STATUS_OK) {
        mdb_cursor_close(cursor);
        return exists_rc;
      }
      orphan = !pin_exists;
    } else {
      bool pin_exists = false;
      const auto exists_rc = pin_exists_for_object(
        txn,
        pins_available,
        pins,
        object_key.mv_data,
        object_key.mv_size,
        &pin_exists,
        error
      );
      if (exists_rc != OCL_PINLIB_STATUS_OK) {
        mdb_cursor_close(cursor);
        return exists_rc;
      }
      orphan = !pin_exists;
    }

    if (orphan) {
      bool active_lock_exists = false;
      const auto lock_rc = active_lock_exists_for_object(
        txn,
        locks_available,
        locks,
        object_key.mv_data,
        object_key.mv_size,
        now_ms,
        &active_lock_exists,
        error
      );
      if (lock_rc != OCL_PINLIB_STATUS_OK) {
        mdb_cursor_close(cursor);
        return lock_rc;
      }
      if (active_lock_exists) continue;
      count_orphan_sidecar(out, phase, static_cast<std::uint64_t>(value.mv_size));
    }
  }

  mdb_cursor_close(cursor);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

} // namespace

extern "C" {

uint32_t ocl_pinlib_abi_version(void) {
  return OCL_PINLIB_ABI_VERSION;
}

uint64_t ocl_pinlib_chunk_size(void) {
  return OCL_PINLIB_CHUNK_SIZE;
}

void ocl_pinlib_error_clear(ocl_pinlib_error* error) {
  clear_error(error);
}

ocl_pinlib_status_code ocl_pinlib_env_open(
  const ocl_pinlib_env_options* options,
  ocl_pinlib_env** out,
  ocl_pinlib_error* error
) {
  if (!options || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "options and out are required");
  }
  *out = nullptr;
  if (options->version != OCL_PINLIB_ABI_VERSION ||
      options->size < sizeof(ocl_pinlib_env_options)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported env options version or size");
  }
  if (!options->path || options->path[0] == '\0') {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env path is required");
  }
  const std::uint32_t known_flags = OCL_PINLIB_ENV_READONLY | OCL_PINLIB_ENV_RAW;
  if ((options->flags & ~known_flags) != 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown env option flags are set");
  }

  const bool readonly = (options->flags & OCL_PINLIB_ENV_READONLY) != 0;
  const bool raw = (options->flags & OCL_PINLIB_ENV_RAW) != 0;
  if (!readonly && !raw) {
    std::error_code ec;
    std::filesystem::create_directories(options->path, ec);
    if (ec) {
      return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "failed to create LMDB environment directory: " + ec.message());
    }
  }

  EnvCreateGuard guard;
  int rc = mdb_env_create(&guard.env);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_env_create", rc);

  rc = mdb_env_set_mapsize(guard.env, static_cast<size_t>(options->map_size ? options->map_size : kDefaultMapSize));
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_env_set_mapsize", rc);

  rc = mdb_env_set_maxdbs(guard.env, options->max_dbs ? options->max_dbs : kDefaultMaxDbs);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_env_set_maxdbs", rc);

  unsigned int lmdb_flags = MDB_NOTLS;
  if (readonly) lmdb_flags |= MDB_RDONLY;
  if (raw) lmdb_flags |= MDB_NOSUBDIR;
  rc = mdb_env_open(guard.env, options->path, lmdb_flags, 0664);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_env_open", rc);

  EnvHandle* handle = new (std::nothrow) EnvHandle();
  if (!handle) {
    return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "failed to allocate Pinlib env handle");
  }

  handle->env = guard.env;
  const auto dbi_rc = initialize_env_dbis(handle, !readonly, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) {
    delete handle;
    return dbi_rc;
  }

  handle->env = guard.release();
  *out = reinterpret_cast<ocl_pinlib_env*>(handle);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

void ocl_pinlib_env_close(ocl_pinlib_env* env) {
  if (!env) return;
  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (handle->env) mdb_env_close(handle->env);
  delete handle;
}

ocl_pinlib_status_code ocl_pinlib_decode_pin_prefix_v1(
  const uint8_t* value,
  size_t value_length,
  ocl_pinlib_pin_prefix_v1* out,
  ocl_pinlib_error* error
) {
  if (!value || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "value and out are required");
  }
  if (value_length < kPrefixSize) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "native pin value is shorter than the v1 prefix");
  }
  if (value[0] != kMagic[0] || value[1] != kMagic[1] || value[2] != kMagic[2]) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "native pin magic is not PIN");
  }
  if (value[3] != OCL_PINLIB_NATIVE_PIN_HEADER_VERSION) {
    return set_error(error, OCL_PINLIB_STATUS_UNSUPPORTED, "unsupported native pin header version");
  }

  ocl_pinlib_pin_prefix_v1 prefix{};
  prefix.version = OCL_PINLIB_NATIVE_PIN_HEADER_VERSION;
  prefix.size = sizeof(ocl_pinlib_pin_prefix_v1);
  prefix.state = value[4];
  prefix.aggregation = value[5];
  prefix.flags = read_u16be(value + 6);
  prefix.created_at_ms = read_u64be(value + 8);
  prefix.updated_at_ms = read_u64be(value + 16);
  prefix.expires_at_ms = read_u64be(value + 24);
  prefix.byte_length = read_u64be(value + 32);
  prefix.header_length = read_u32be(value + 40);
  prefix.chunk_count = read_u32be(value + 44);
  prefix.payload_length = prefix.byte_length - prefix.header_length;
  prefix.body_offset = kPrefixSize;
  prefix.body_length = value_length - kPrefixSize;

  const auto rc = validate_prefix(prefix, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  *out = prefix;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_encode_pin_prefix_v1(
  const ocl_pinlib_pin_prefix_v1* prefix,
  uint8_t* out,
  size_t out_length,
  ocl_pinlib_error* error
) {
  if (!prefix || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "prefix and out are required");
  }
  if (prefix->version != OCL_PINLIB_NATIVE_PIN_HEADER_VERSION ||
      prefix->size < sizeof(ocl_pinlib_pin_prefix_v1)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported pin prefix struct version or size");
  }
  if (out_length < kPrefixSize) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "out buffer is shorter than the v1 prefix");
  }

  ocl_pinlib_pin_prefix_v1 checked = *prefix;
  checked.payload_length = checked.byte_length - checked.header_length;
  const auto rc = validate_prefix(checked, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  out[0] = kMagic[0];
  out[1] = kMagic[1];
  out[2] = kMagic[2];
  out[3] = OCL_PINLIB_NATIVE_PIN_HEADER_VERSION;
  out[4] = checked.state;
  out[5] = checked.aggregation;
  write_u16be(out + 6, checked.flags);
  write_u64be(out + 8, checked.created_at_ms);
  write_u64be(out + 16, checked.updated_at_ms);
  write_u64be(out + 24, checked.expires_at_ms);
  write_u64be(out + 32, checked.byte_length);
  write_u32be(out + 40, checked.header_length);
  write_u32be(out + 44, checked.chunk_count);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_decode_lock_v1(
  const uint8_t* value,
  size_t value_length,
  uint64_t now_ms,
  ocl_pinlib_lock_v1* out,
  ocl_pinlib_error* error
) {
  if (!value || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "value and out are required");
  }
  reset_lock(out);
  if (value_length < kLockPrefixSize) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_LOCK, "native lock value is shorter than the v1 prefix");
  }
  if (value[0] != kLockMagic[0] || value[1] != kLockMagic[1] || value[2] != kLockMagic[2]) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_LOCK, "native lock magic is not LCK");
  }
  if (value[3] != OCL_PINLIB_NATIVE_LOCK_HEADER_VERSION) {
    return set_error(error, OCL_PINLIB_STATUS_UNSUPPORTED, "unsupported native lock header version");
  }

  ocl_pinlib_lock_v1 lock{};
  reset_lock(&lock);
  lock.flags = read_u32be(value + 4);
  lock.created_at_ms = read_u64be(value + 8);
  lock.expires_at_ms = read_u64be(value + 16);
  lock.lock_id_length = read_u32be(value + 24);
  if (value_length < kLockPrefixSize + lock.lock_id_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_LOCK, "native lock value is shorter than lock_id_length");
  }
  lock.lock_id = value + kLockPrefixSize;
  lock.body_offset = kLockPrefixSize + lock.lock_id_length;
  lock.body_length = value_length - lock.body_offset;
  if (now_ms != 0 && lock.expires_at_ms <= now_ms) {
    lock.is_expired = 1;
  }

  const auto rc = validate_lock(lock, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  *out = lock;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_encode_lock_v1(
  const ocl_pinlib_lock_v1* lock,
  uint8_t* out,
  size_t out_length,
  ocl_pinlib_error* error
) {
  if (!lock || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "lock and out are required");
  }
  if (lock->version != OCL_PINLIB_NATIVE_LOCK_HEADER_VERSION ||
      lock->size < sizeof(ocl_pinlib_lock_v1)) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported lock struct version or size");
  }

  const auto rc = validate_lock(*lock, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (out_length < kLockPrefixSize + lock->lock_id_length) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "out buffer is shorter than the v1 lock value");
  }

  out[0] = kLockMagic[0];
  out[1] = kLockMagic[1];
  out[2] = kLockMagic[2];
  out[3] = OCL_PINLIB_NATIVE_LOCK_HEADER_VERSION;
  write_u32be(out + 4, lock->flags);
  write_u64be(out + 8, lock->created_at_ms);
  write_u64be(out + 16, lock->expires_at_ms);
  write_u32be(out + 24, static_cast<std::uint32_t>(lock->lock_id_length));
  std::memcpy(out + kLockPrefixSize, lock->lock_id, lock->lock_id_length);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_required_chunk_count(
  uint64_t payload_length,
  uint32_t* out,
  ocl_pinlib_error* error
) {
  const auto rc = required_chunk_count_impl(payload_length, out, error);
  if (rc == OCL_PINLIB_STATUS_OK) clear_error(error);
  return rc;
}

uint32_t ocl_pinlib_pin_is_contiguous(
  const ocl_pinlib_pin_prefix_v1* prefix
) {
  return prefix && is_contiguous_aggregation(prefix->aggregation) ? 1u : 0u;
}

uint32_t ocl_pinlib_pin_is_span(
  const ocl_pinlib_pin_prefix_v1* prefix
) {
  return prefix && is_span_aggregation(prefix->aggregation) ? 1u : 0u;
}

uint32_t ocl_pinlib_pin_is_linked(
  const ocl_pinlib_pin_prefix_v1* prefix
) {
  return prefix && is_linked_aggregation(prefix->aggregation) ? 1u : 0u;
}

uint32_t ocl_pinlib_pin_is_absent(
  const ocl_pinlib_pin_prefix_v1* prefix
) {
  return prefix && is_absent_aggregation(prefix->aggregation) ? 1u : 0u;
}

ocl_pinlib_status_code ocl_pinlib_read_pin_prefix_v1(
  ocl_pinlib_env* env,
  const char* object,
  ocl_pinlib_pin_prefix_v1* out,
  ocl_pinlib_error* error
) {
  if (!env || !object || object[0] == '\0' || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env, object, and out are required");
  }
  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  if (!handle->pins_available) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "pins DBI is missing");
  }

  TxnGuard txn;
  int rc = mdb_txn_begin(handle->env, nullptr, MDB_RDONLY, &txn.txn);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(read-pin)", rc);

  const std::string storage_key = storage_key_from_c_string(object);
  MDB_val key = key_from_string(storage_key);
  MDB_val value{};
  rc = mdb_get(txn.txn, handle->pins, &key, &value);
  if (rc == MDB_NOTFOUND) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "pin object is missing");
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pin)", rc);

  const auto decode_rc = ocl_pinlib_decode_pin_prefix_v1(
    static_cast<const std::uint8_t*>(value.mv_data),
    value.mv_size,
    out,
    error
  );
  if (decode_rc != OCL_PINLIB_STATUS_OK) return decode_rc;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_inspect_material_v1(
  ocl_pinlib_env* env,
  const char* object,
  const ocl_pinlib_material_inspect_options* options,
  ocl_pinlib_material_inspect_v1* out,
  ocl_pinlib_error* error
) {
  if (!env || !object || object[0] == '\0' || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env, object, and out are required");
  }
  std::uint64_t now_ms = 0;
  if (options) {
    if (options->version != OCL_PINLIB_ABI_VERSION ||
        options->size < sizeof(ocl_pinlib_material_inspect_options)) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported material inspect options version or size");
    }
    now_ms = options->now_ms;
  }

  reset_material_inspect(out);
  const std::string object_text = storage_key_from_c_string(object);
  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  if (!handle->pins_available) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  TxnGuard txn;
  int rc = mdb_txn_begin(handle->env, nullptr, MDB_RDONLY, &txn.txn);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(inspect-material)", rc);

  MDB_val pin_value{};
  rc = get_string_key(txn.txn, handle->pins, object_text, &pin_value);
  if (rc == MDB_NOTFOUND) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pin)", rc);

  const MaterialDbiSet dbis = material_dbi_set_from_handle(*handle);
  return read_material_from_pin_value(txn.txn, handle->pins, handle->pins_available, object_text, pin_value, now_ms, true, &dbis, out, nullptr, error);
}

ocl_pinlib_status_code ocl_pinlib_material_scan_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_scan_options* options,
  ocl_pinlib_material_scan** out,
  ocl_pinlib_error* error
) {
  if (!env || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env and out are required");
  }
  *out = nullptr;

  const std::uint32_t known_flags = OCL_PINLIB_SCAN_VALIDATE_MATERIAL;
  const std::uint8_t* prefix = nullptr;
  std::size_t prefix_length = 0;
  std::uint64_t now_ms = 0;
  std::uint32_t flags = 0;
  if (options) {
    if (options->version != OCL_PINLIB_ABI_VERSION ||
        options->size < sizeof(ocl_pinlib_material_scan_options)) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported material scan options version or size");
    }
    if (options->prefix_length != 0 && !options->prefix) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "scan prefix is missing");
    }
    if ((options->flags & ~known_flags) != 0) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown material scan option flags are set");
    }
    prefix = options->prefix;
    prefix_length = options->prefix_length;
    now_ms = options->now_ms;
    flags = options->flags;
  }

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }

  MaterialScan* scan = new (std::nothrow) MaterialScan();
  if (!scan) {
    return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "failed to allocate material scan handle");
  }
  if (prefix_length != 0) scan->prefix = storage_prefix_from_canonical_bytes(prefix, prefix_length);
  scan->now_ms = now_ms;
  scan->validate = (flags & OCL_PINLIB_SCAN_VALIDATE_MATERIAL) != 0;
  scan->pins = handle->pins;
  scan->pins_available = handle->pins_available;
  scan->dbis = material_dbi_set_from_handle(*handle);

  if (!handle->pins_available) {
    scan->done = true;
    *out = reinterpret_cast<ocl_pinlib_material_scan*>(scan);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  int rc = mdb_txn_begin(handle->env, nullptr, MDB_RDONLY, &scan->txn);
  if (rc != MDB_SUCCESS) {
    delete scan;
    return set_lmdb_error(error, "mdb_txn_begin(material-scan)", rc);
  }

  rc = mdb_cursor_open(scan->txn, handle->pins, &scan->cursor);
  if (rc != MDB_SUCCESS) {
    delete scan;
    return set_lmdb_error(error, "mdb_cursor_open(pins)", rc);
  }

  *out = reinterpret_cast<ocl_pinlib_material_scan*>(scan);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_material_scan_next(
  ocl_pinlib_material_scan* scan,
  ocl_pinlib_material_scan_item_v1* out,
  ocl_pinlib_error* error
) {
  if (!scan || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "scan and out are required");
  }

  MaterialScan* handle = reinterpret_cast<MaterialScan*>(scan);
  reset_material_scan_item(out);
  if (handle->done || !handle->cursor) {
    clear_error(error);
    return OCL_PINLIB_STATUS_DONE;
  }

  while (true) {
    MDB_val key{};
    MDB_val value{};
    int rc = MDB_SUCCESS;
    if (!handle->started) {
      handle->started = true;
      if (handle->prefix.empty()) {
        rc = mdb_cursor_get(handle->cursor, &key, &value, MDB_FIRST);
      } else {
        key.mv_size = handle->prefix.size();
        key.mv_data = const_cast<char*>(handle->prefix.data());
        rc = mdb_cursor_get(handle->cursor, &key, &value, MDB_SET_RANGE);
      }
    } else {
      rc = mdb_cursor_get(handle->cursor, &key, &value, MDB_NEXT);
    }

    if (rc == MDB_NOTFOUND) {
      handle->done = true;
      handle->close_resources();
      clear_error(error);
      return OCL_PINLIB_STATUS_DONE;
    }
    if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_get(pins)", rc);

    if (!key_starts_with(key, handle->prefix)) {
      handle->done = true;
      handle->close_resources();
      clear_error(error);
      return OCL_PINLIB_STATUS_DONE;
    }
    if (is_lock_storage_key(key)) continue;

    const std::string object_text = string_from_key(key);
    handle->object_scratch = canonical_key_from_storage_bytes(key.mv_data, key.mv_size);
    out->object = reinterpret_cast<const std::uint8_t*>(handle->object_scratch.data());
    out->object_length = handle->object_scratch.size();
    const auto read_rc = read_material_from_pin_value(
      handle->txn,
      handle->pins,
      handle->pins_available,
      object_text,
      value,
      handle->now_ms,
      handle->validate,
      &handle->dbis,
      &out->material,
      &handle->source_object_scratch,
      error
    );
    if (read_rc != OCL_PINLIB_STATUS_OK) return read_rc;
    out->source_object =
      reinterpret_cast<const std::uint8_t*>(handle->source_object_scratch.data());
    out->source_object_length = handle->source_object_scratch.size();
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
}

void ocl_pinlib_material_scan_close(ocl_pinlib_material_scan* scan) {
  if (!scan) return;
  delete reinterpret_cast<MaterialScan*>(scan);
}

ocl_pinlib_status_code ocl_pinlib_gc_plan_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_gc_plan_options* options,
  ocl_pinlib_gc_plan** out,
  ocl_pinlib_error* error
) {
  if (!env || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env and out are required");
  }
  *out = nullptr;

  const std::uint8_t* prefix = nullptr;
  std::size_t prefix_length = 0;
  std::uint64_t now_ms = 0;
  if (options) {
    if (options->version != OCL_PINLIB_ABI_VERSION ||
        options->size < sizeof(ocl_pinlib_gc_plan_options)) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported GC plan options version or size");
    }
    if (options->prefix_length != 0 && !options->prefix) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "GC plan prefix is missing");
    }
    if (options->flags != 0) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown GC plan option flags are set");
    }
    prefix = options->prefix;
    prefix_length = options->prefix_length;
    now_ms = options->now_ms;
  }

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }

  GcPlan* plan = new (std::nothrow) GcPlan();
  if (!plan) {
    return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "failed to allocate GC plan handle");
  }
  std::string object_prefix;
  if (prefix_length != 0) object_prefix = storage_prefix_from_canonical_bytes(prefix, prefix_length);
  plan->prefix = object_prefix;
  plan->now_ms = now_ms;
  plan->pins = handle->pins;
  plan->locks = handle->locks;
  plan->pins_available = handle->pins_available;
  plan->locks_available = handle->locks_available;
  plan->dbis = material_dbi_set_from_handle(*handle);

  int rc = mdb_txn_begin(handle->env, nullptr, MDB_RDONLY, &plan->txn);
  if (rc != MDB_SUCCESS) {
    delete plan;
    return set_lmdb_error(error, "mdb_txn_begin(gc-plan)", rc);
  }

  if (!plan->pins_available) {
    plan->phase = GcPlanPhase::Head;
  } else {
    rc = mdb_cursor_open(plan->txn, plan->pins, &plan->cursor);
    if (rc != MDB_SUCCESS) {
      delete plan;
      return set_lmdb_error(error, "mdb_cursor_open(pins)", rc);
    }
  }

  *out = reinterpret_cast<ocl_pinlib_gc_plan*>(plan);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_gc_plan_next(
  ocl_pinlib_gc_plan* plan,
  ocl_pinlib_gc_plan_item_v1* out,
  ocl_pinlib_error* error
) {
  if (!plan || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "plan and out are required");
  }
  reset_gc_plan_item(out);

  GcPlan* handle = reinterpret_cast<GcPlan*>(plan);
  if (!handle->txn || handle->phase == GcPlanPhase::Done) {
    clear_error(error);
    return OCL_PINLIB_STATUS_DONE;
  }

  while (true) {
    if (handle->phase == GcPlanPhase::Done) {
      handle->close_resources();
      clear_error(error);
      return OCL_PINLIB_STATUS_DONE;
    }

    if (!handle->cursor) {
      MDB_dbi dbi = 0;
      bool available = false;
      const auto dbi_rc = material_dbi_for_phase(
        handle->txn,
        &handle->dbis,
        handle->phase,
        &dbi,
        &available,
        error
      );
      if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
      if (!available) {
        handle->phase = next_gc_phase(handle->phase);
        continue;
      }
      const int cursor_rc = mdb_cursor_open(handle->txn, dbi, &handle->cursor);
      if (cursor_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_open(gc-phase)", cursor_rc);
      handle->started = false;
    }

    MDB_val key{};
    MDB_val value{};
    bool done = false;
    std::string scan_prefix = handle->prefix;
    if (handle->phase == GcPlanPhase::Head) {
      scan_prefix = head_scan_prefix(handle->prefix);
    }
    const auto scan_rc = cursor_next_with_prefix(
      handle->cursor,
      &handle->started,
      scan_prefix,
      &key,
      &value,
      &done,
      error
    );
    if (scan_rc != OCL_PINLIB_STATUS_OK) return scan_rc;
    if (done) {
      handle->close_cursor();
      handle->phase = next_gc_phase(handle->phase);
      continue;
    }

    if (handle->phase == GcPlanPhase::Pins) {
      if (is_lock_storage_key(key)) continue;
      ocl_pinlib_material_scan_item_v1 scan_item{};
      reset_material_scan_item(&scan_item);
      const std::string object_text = string_from_key(key);
      handle->object_scratch = canonical_key_from_storage_bytes(key.mv_data, key.mv_size);
      scan_item.object = reinterpret_cast<const std::uint8_t*>(handle->object_scratch.data());
      scan_item.object_length = handle->object_scratch.size();
      const auto read_rc = read_material_from_pin_value(
        handle->txn,
        handle->pins,
        handle->pins_available,
        object_text,
        value,
        handle->now_ms,
        true,
        &handle->dbis,
        &scan_item.material,
        nullptr,
        error
      );
      if (read_rc != OCL_PINLIB_STATUS_OK) return read_rc;

      const auto reason = gc_reason_for_material(scan_item.material);
      if (reason == OCL_PINLIB_GC_REASON_NONE) continue;

      fill_gc_plan_item(out, scan_item, reason, static_cast<std::uint64_t>(value.mv_size));
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }

    MDB_val object_key = key;
    bool orphan = false;
    if (handle->phase == GcPlanPhase::Chnk) {
      std::uint32_t chunk_number = 0;
      std::size_t object_length = key.mv_size;
      if (!parse_chunk_key(key, &object_length, &chunk_number)) {
        orphan = true;
      } else {
        object_key.mv_size = object_length;
        bool referenced = false;
        const auto referenced_rc = chunk_is_referenced_by_pin(
          handle->txn,
          handle->pins_available,
          handle->pins,
          object_key.mv_data,
          object_key.mv_size,
          chunk_number,
          &referenced,
          error
        );
        if (referenced_rc != OCL_PINLIB_STATUS_OK) return referenced_rc;
      orphan = !referenced;
    }
  } else if (handle->phase == GcPlanPhase::Head) {
      bool pin_exists = false;
      const auto exists_rc = pin_exists_for_object(
        handle->txn,
        handle->pins_available,
        handle->pins,
        object_key.mv_data,
        object_key.mv_size,
        &pin_exists,
        error
      );
      if (exists_rc != OCL_PINLIB_STATUS_OK) return exists_rc;
      orphan = !pin_exists;
    } else {
      bool pin_exists = false;
      const auto exists_rc = pin_exists_for_object(
        handle->txn,
        handle->pins_available,
        handle->pins,
        object_key.mv_data,
        object_key.mv_size,
        &pin_exists,
        error
      );
      if (exists_rc != OCL_PINLIB_STATUS_OK) return exists_rc;
      orphan = !pin_exists;
    }
    if (!orphan) continue;

    bool active_lock_exists = false;
    const auto lock_rc = active_lock_exists_for_object(
      handle->txn,
      handle->locks_available,
      handle->locks,
      object_key.mv_data,
      object_key.mv_size,
      handle->now_ms,
      &active_lock_exists,
      error
    );
    if (lock_rc != OCL_PINLIB_STATUS_OK) return lock_rc;
    if (active_lock_exists) continue;

    handle->object_scratch = canonical_key_from_storage_bytes(object_key.mv_data, object_key.mv_size);
    fill_gc_orphan_plan_item(
      out,
      handle->object_scratch,
      key,
      value,
      orphan_reason_for_gc_phase(handle->phase),
      target_for_gc_phase(handle->phase)
    );
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
}

void ocl_pinlib_gc_plan_close(ocl_pinlib_gc_plan* plan) {
  if (!plan) return;
  delete reinterpret_cast<GcPlan*>(plan);
}

ocl_pinlib_status_code ocl_pinlib_reverse_audit_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_reverse_audit_options* options,
  ocl_pinlib_reverse_audit** out,
  ocl_pinlib_error* error
) {
  if (!env || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env and out are required");
  }
  *out = nullptr;

  const std::uint8_t* prefix = nullptr;
  std::size_t prefix_length = 0;
  std::uint64_t now_ms = 0;
  if (options) {
    if (options->version != OCL_PINLIB_ABI_VERSION ||
        options->size < sizeof(ocl_pinlib_reverse_audit_options)) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported reverse audit options version or size");
    }
    if (options->prefix_length != 0 && !options->prefix) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "reverse audit source prefix is missing");
    }
    if (options->flags != 0) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown reverse audit option flags are set");
    }
    prefix = options->prefix;
    prefix_length = options->prefix_length;
    now_ms = options->now_ms;
  }

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }

  ReverseAudit* audit = new (std::nothrow) ReverseAudit();
  if (!audit) {
    return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "failed to allocate reverse audit handle");
  }
  const std::string source_prefix = prefix_length == 0 ?
    std::string() :
    storage_prefix_from_canonical_bytes(prefix, prefix_length);
  const auto build_rc = build_reverse_audit_rows(handle, source_prefix, now_ms, &audit->rows, error);
  if (build_rc != OCL_PINLIB_STATUS_OK) {
    delete audit;
    return build_rc;
  }

  *out = reinterpret_cast<ocl_pinlib_reverse_audit*>(audit);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_reverse_audit_next(
  ocl_pinlib_reverse_audit* audit,
  ocl_pinlib_reverse_audit_item_v1* out,
  ocl_pinlib_error* error
) {
  if (!audit || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "audit and out are required");
  }
  reset_reverse_audit_item(out);

  ReverseAudit* handle = reinterpret_cast<ReverseAudit*>(audit);
  if (handle->next_index >= handle->rows.size()) {
    clear_error(error);
    return OCL_PINLIB_STATUS_DONE;
  }

  handle->current = std::move(handle->rows[handle->next_index]);
  handle->next_index += 1;
  out->reason = handle->current.reason;
  out->aggregation = handle->current.aggregation;
  out->source_object = reinterpret_cast<const std::uint8_t*>(handle->current.source_object.data());
  out->source_object_length = handle->current.source_object.size();
  out->target_object = reinterpret_cast<const std::uint8_t*>(handle->current.target_object.data());
  out->target_object_length = handle->current.target_object.size();
  out->indexed_source_object =
    reinterpret_cast<const std::uint8_t*>(handle->current.indexed_source_object.data());
  out->indexed_source_object_length = handle->current.indexed_source_object.size();
  out->indexed_target_object =
    reinterpret_cast<const std::uint8_t*>(handle->current.indexed_target_object.data());
  out->indexed_target_object_length = handle->current.indexed_target_object.size();
  out->source_offset = handle->current.source_offset;
  out->source_length = handle->current.source_length;
  out->target_material = handle->current.target_material;
  out->source_material = handle->current.source_material;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

void ocl_pinlib_reverse_audit_close(ocl_pinlib_reverse_audit* audit) {
  if (!audit) return;
  delete reinterpret_cast<ReverseAudit*>(audit);
}

ocl_pinlib_status_code ocl_pinlib_rebuild_reverse_index_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_reverse_rebuild_options* options,
  ocl_pinlib_reverse_rebuild_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_reverse_rebuild_result(out);
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }
  if (options) {
    if (options->version != OCL_PINLIB_ABI_VERSION ||
        options->size < sizeof(ocl_pinlib_reverse_rebuild_options)) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported reverse rebuild options version or size");
    }
    if (options->flags != 0) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown reverse rebuild option flags are set");
    }
  }

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  const auto dbi_rc = require_cached_dbi(handle->rvrs_available, kRvrsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;

  TxnGuard txn;
  int rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(reverse-rebuild)", rc);

  std::vector<std::pair<std::string, std::string>> reverse_edges;
  std::uint64_t old_ref_count = 0;
  std::uint64_t scanned_pin_count = 0;
  std::uint64_t skipped_pin_count = 0;
  std::uint64_t dependency_pin_count = 0;
  std::uint64_t inserted_ref_count = 0;
  std::uint64_t malformed_pin_count = 0;

  if (handle->pins_available) {
    CursorGuard cursor;
    rc = mdb_cursor_open(txn.txn, handle->pins, &cursor.cursor);
    if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_cursor_open(reverse-rebuild pins)", rc);
    bool started = false;
    while (true) {
      MDB_val key{};
      MDB_val value{};
      bool done = false;
      const auto scan_rc = cursor_next_with_prefix(
        cursor.cursor,
        &started,
        std::string(),
        &key,
        &value,
        &done,
        error
      );
      if (scan_rc != OCL_PINLIB_STATUS_OK) return scan_rc;
      if (done) break;
      if (is_lock_storage_key(key)) {
        skipped_pin_count += 1;
        continue;
      }
      scanned_pin_count += 1;

      ocl_pinlib_pin_prefix_v1 prefix{};
      ocl_pinlib_error decode_error{};
      const auto decode_rc = ocl_pinlib_decode_pin_prefix_v1(
        static_cast<const std::uint8_t*>(value.mv_data),
        value.mv_size,
        &prefix,
        &decode_error
      );
      ocl_pinlib_error_clear(&decode_error);
      if (decode_rc != OCL_PINLIB_STATUS_OK) {
        malformed_pin_count += 1;
        if (out) {
          out->scanned_pin_count = scanned_pin_count;
          out->skipped_pin_count = skipped_pin_count;
          out->malformed_pin_count = malformed_pin_count;
        }
        return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "reverse rebuild encountered malformed pin");
      }

      if (prefix.state != OCL_PINLIB_PIN_AVAILABLE ||
          (!ocl_pinlib_pin_is_span(&prefix) && !ocl_pinlib_pin_is_linked(&prefix))) {
        skipped_pin_count += 1;
        continue;
      }

      Aggregation aggregation{};
      const auto aggregation_rc = decode_pin_aggregation(prefix, value, &aggregation, error);
      if (aggregation_rc != OCL_PINLIB_STATUS_OK) {
        malformed_pin_count += 1;
        if (out) {
          out->scanned_pin_count = scanned_pin_count;
          out->skipped_pin_count = skipped_pin_count;
          out->malformed_pin_count = malformed_pin_count;
        }
        return set_error(error, OCL_PINLIB_STATUS_INVALID_PIN, "reverse rebuild encountered malformed dependency pin");
      }

      const std::string source_storage = storage_key_from_canonical_string(aggregation.source_object);
      const std::string target_storage = string_from_key(key);
      reverse_edges.push_back({ source_storage, target_storage });
      dependency_pin_count += 1;
    }
  }

  MDB_stat rvrs_stat{};
  rc = mdb_stat(txn.txn, handle->rvrs, &rvrs_stat);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_stat(rvrs)", rc);
  old_ref_count = static_cast<std::uint64_t>(rvrs_stat.ms_entries);

  rc = mdb_drop(txn.txn, handle->rvrs, 0);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_drop(rvrs)", rc);

  for (const auto& edge : reverse_edges) {
    const auto put_rc = put_reverse_dependency(
      txn.txn,
      handle->rvrs,
      edge.first,
      edge.second,
      error
    );
    if (put_rc != OCL_PINLIB_STATUS_OK) return put_rc;
    inserted_ref_count += 1;
  }

  const auto commit_rc = commit_txn(&txn, "mdb_txn_commit(reverse-rebuild)", error);
  if (commit_rc != OCL_PINLIB_STATUS_OK) return commit_rc;
  if (out) {
    out->scanned_pin_count = scanned_pin_count;
    out->skipped_pin_count = skipped_pin_count;
    out->dependency_pin_count = dependency_pin_count;
    out->inserted_ref_count = inserted_ref_count;
    out->deleted_ref_count = old_ref_count;
    out->malformed_pin_count = malformed_pin_count;
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_gc_execute_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_gc_execute_options* options,
  ocl_pinlib_gc_execute_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_gc_execute_result(out);
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }
  const auto options_rc = validate_gc_execute_options(options, error);
  if (options_rc != OCL_PINLIB_STATUS_OK) return options_rc;
  if (out) {
    out->reason = options->reason;
    out->target = options->target;
  }

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }

  TxnGuard txn;
  int rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(gc-execute)", rc);

  const bool pins_available = handle->pins_available;
  const bool locks_available = handle->locks_available;
  const MaterialDbiSet dbis = material_dbi_set_from_handle(*handle);

  ocl_pinlib_status_code execute_rc = OCL_PINLIB_STATUS_OK;
  if (options->target == OCL_PINLIB_GC_TARGET_PIN) {
    if (!pins_available) {
      mark_gc_execute_skipped(out);
    } else {
      execute_rc = execute_pin_gc(
        txn.txn,
        handle->pins,
        handle->rvrs,
        locks_available,
        handle->locks,
        dbis,
        options,
        out,
        error
      );
    }
  } else {
    execute_rc = execute_sidecar_gc(
      txn.txn,
      pins_available,
      handle->pins,
      locks_available,
      handle->locks,
      dbis,
      options,
      out,
      error
    );
  }
  if (execute_rc != OCL_PINLIB_STATUS_OK) return execute_rc;

  const auto commit_rc = commit_txn(&txn, "mdb_txn_commit(gc-execute)", error);
  if (commit_rc != OCL_PINLIB_STATUS_OK) return commit_rc;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_delete_material_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_delete_options* options,
  ocl_pinlib_material_delete_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_material_delete_result(out);
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }
  const auto options_rc = validate_material_delete_options(options, error);
  if (options_rc != OCL_PINLIB_STATUS_OK) return options_rc;

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }

  TxnGuard txn;
  int rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(material-delete)", rc);

  const bool pins_available = handle->pins_available;
  const MaterialDbiSet dbis = material_dbi_set_from_handle(*handle);

  const std::string object_text = storage_key_from_canonical_bytes(options->object, options->object_length);
  MDB_val object_key = key_from_string(object_text);

  bool source_referenced = false;
  if (pins_available) {
    const auto dependency_rc = object_has_reverse_dependants(
      txn.txn,
      handle->pins,
      handle->rvrs,
      object_text,
      &source_referenced,
      error
    );
    if (dependency_rc != OCL_PINLIB_STATUS_OK) return dependency_rc;
  }
  if (source_referenced) {
    return set_error(error, OCL_PINLIB_STATUS_REFERENCED, "material is referenced by span or linked pins");
  }

  bool delete_chunks = options->is_contiguous == 1;
  std::uint32_t chunk_count = options->chunk_count;
  bool have_existing_pin = false;
  MDB_val existing_pin_value{};
  if (pins_available) {
    MDB_val lookup = object_key;
    MDB_val pin_value{};
    rc = mdb_get(txn.txn, handle->pins, &lookup, &pin_value);
    if (rc == MDB_SUCCESS) {
      have_existing_pin = true;
      existing_pin_value = pin_value;
      ocl_pinlib_pin_prefix_v1 prefix{};
      ocl_pinlib_error decode_error{};
      const auto decode_rc = ocl_pinlib_decode_pin_prefix_v1(
        static_cast<const std::uint8_t*>(pin_value.mv_data),
        pin_value.mv_size,
        &prefix,
        &decode_error
      );
      ocl_pinlib_error_clear(&decode_error);
      if (decode_rc == OCL_PINLIB_STATUS_OK) {
        delete_chunks = ocl_pinlib_pin_is_contiguous(&prefix) != 0;
        chunk_count = prefix.chunk_count;
      }
    } else if (rc != MDB_NOTFOUND) {
      return set_lmdb_error(error, "mdb_get(pins)", rc);
    }
  }

  if (have_existing_pin) {
    const auto reverse_rc = delete_existing_reverse_dependency_for_target(
      txn.txn,
      handle->rvrs,
      object_text,
      existing_pin_value,
      error
    );
    if (reverse_rc != OCL_PINLIB_STATUS_OK) return reverse_rc;
  }

  if (pins_available) {
    std::uint32_t deleted = 0;
    std::uint64_t bytes = 0;
    const auto delete_rc = delete_key_if_exists(txn.txn, handle->pins, object_key, &deleted, &bytes, error);
    if (delete_rc != OCL_PINLIB_STATUS_OK) return delete_rc;
    if (out) {
      out->deleted_pin += deleted;
      out->deleted_pin_value_bytes += bytes;
      out->deleted_value_bytes += bytes;
    }
  }

  if (dbis.head_available) {
    std::uint32_t deleted = 0;
    std::uint64_t bytes = 0;
    const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
    MDB_val key = key_from_vector(head_key_storage);
    const auto delete_rc = delete_key_if_exists(txn.txn, dbis.head, key, &deleted, &bytes, error);
    if (delete_rc != OCL_PINLIB_STATUS_OK) return delete_rc;
    if (out) {
      out->deleted_head += deleted;
      out->deleted_head_bytes += bytes;
      out->deleted_value_bytes += bytes;
    }
  }

  if (dbis.chnk_available && delete_chunks) {
    for (std::uint32_t index = 0; index < chunk_count; index += 1) {
      const std::string key_text = chunk_key(object_text, index);
      MDB_val key = key_from_string(key_text);
      std::uint32_t deleted = 0;
      std::uint64_t bytes = 0;
      const auto delete_rc = delete_key_if_exists(txn.txn, dbis.chnk, key, &deleted, &bytes, error);
      if (delete_rc != OCL_PINLIB_STATUS_OK) return delete_rc;
      if (out) {
        out->deleted_chunk_count += deleted;
        out->deleted_payload_bytes += bytes;
        out->deleted_value_bytes += bytes;
      }
    }
  }

  const auto commit_rc = commit_txn(&txn, "mdb_txn_commit(material-delete)", error);
  if (commit_rc != OCL_PINLIB_STATUS_OK) return commit_rc;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_delete_material_closure_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_closure_delete_options* options,
  ocl_pinlib_material_closure_delete_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_material_closure_delete_result(out);
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }
  const auto options_rc = validate_material_closure_delete_options(options, error);
  if (options_rc != OCL_PINLIB_STATUS_OK) return options_rc;

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  auto dbi_rc = require_cached_dbi(handle->pins_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->rvrs_available, kRvrsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;

  TxnGuard txn;
  int rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(material-closure-delete)", rc);

  const std::string object_text = storage_key_from_canonical_bytes(options->object, options->object_length);
  MaterialClosureDeleteState state{};
  state.max_object_count = options->max_object_count;
  const auto collect_rc = collect_material_delete_closure(
    txn.txn,
    handle->pins,
    handle->rvrs,
    object_text,
    &state,
    error
  );
  if (collect_rc != OCL_PINLIB_STATUS_OK) return collect_rc;
  if (out) out->visited_object_count = static_cast<std::uint64_t>(state.deletion_order.size());

  for (const auto& edge : state.stale_edges) {
    const auto stale_rc = delete_reverse_dependency(txn.txn, handle->rvrs, edge.first, edge.second, error);
    if (stale_rc != OCL_PINLIB_STATUS_OK) return stale_rc;
    if (out) out->stale_ref_count += 1;
  }

  const MaterialDbiSet dbis = material_dbi_set_from_handle(*handle);
  for (const std::string& object : state.deletion_order) {
    const auto delete_rc = delete_material_object_in_txn(
      txn.txn,
      handle->pins,
      handle->rvrs,
      dbis,
      object,
      options->now_ms,
      out,
      error
    );
    if (delete_rc != OCL_PINLIB_STATUS_OK) return delete_rc;
  }

  const auto commit_rc = commit_txn(&txn, "mdb_txn_commit(material-closure-delete)", error);
  if (commit_rc != OCL_PINLIB_STATUS_OK) return commit_rc;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_relink_linked_dependants_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_linked_dependants_relink_options* options,
  ocl_pinlib_linked_dependants_relink_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_linked_dependants_relink_result(out);
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }
  const auto options_rc = validate_linked_dependants_relink_options(options, error);
  if (options_rc != OCL_PINLIB_STATUS_OK) return options_rc;

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  auto dbi_rc = require_cached_dbi(handle->pins_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->locks_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->rvrs_available, kRvrsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;

  const std::string source_storage =
    storage_key_from_canonical_bytes(options->source_object, options->source_object_length);
  const std::string replacement_source_canonical(
    reinterpret_cast<const char*>(options->replacement_source_object),
    options->replacement_source_object_length
  );
  const std::string replacement_source_storage =
    storage_key_from_canonical_string(replacement_source_canonical);
  const std::string target_prefix_storage = options->target_prefix_length == 0 ?
    std::string() :
    storage_prefix_from_canonical_bytes(options->target_prefix, options->target_prefix_length);

  TxnGuard txn;
  int rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(linked-dependants-relink)", rc);

  const auto relink_rc = relink_linked_dependants_in_txn(
    txn.txn,
    handle,
    source_storage,
    replacement_source_storage,
    replacement_source_canonical,
    target_prefix_storage,
    options->now_ms,
    options->pin_updated_at_ms,
    options->max_target_count,
    out,
    error
  );
  if (relink_rc != OCL_PINLIB_STATUS_OK) return relink_rc;

  const auto commit_rc = commit_txn(&txn, "mdb_txn_commit(linked-dependants-relink)", error);
  if (commit_rc != OCL_PINLIB_STATUS_OK) return commit_rc;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_summarize_material_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_summary_options* options,
  ocl_pinlib_material_summary_v1* out,
  ocl_pinlib_error* error
) {
  if (!env || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env and out are required");
  }
  reset_material_summary(out);

  const std::uint8_t* prefix = nullptr;
  std::size_t prefix_length = 0;
  std::uint64_t now_ms = 0;
  if (options) {
    if (options->version != OCL_PINLIB_ABI_VERSION ||
        options->size < sizeof(ocl_pinlib_material_summary_options)) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported material summary options version or size");
    }
    if (options->prefix_length != 0 && !options->prefix) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "summary prefix is missing");
    }
    if (options->flags != 0) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown material summary option flags are set");
    }
    prefix = options->prefix;
    prefix_length = options->prefix_length;
    now_ms = options->now_ms;
  }

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }

  std::string prefix_text;
  if (prefix_length != 0) prefix_text = storage_prefix_from_canonical_bytes(prefix, prefix_length);

  TxnGuard txn;
  int rc = mdb_txn_begin(handle->env, nullptr, MDB_RDONLY, &txn.txn);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(material-summary)", rc);

  const bool pins_available = handle->pins_available;
  const bool locks_available = handle->locks_available;
  const MaterialDbiSet dbis = material_dbi_set_from_handle(*handle);

  if (pins_available) {
    const auto pins_rc = summarize_pins(
      txn.txn,
      handle->pins,
      dbis,
      prefix_text,
      now_ms,
      out,
      error
    );
    if (pins_rc != OCL_PINLIB_STATUS_OK) return pins_rc;
  }

  const GcPlanPhase phases[] = { GcPlanPhase::Head, GcPlanPhase::Chnk };
  for (const auto phase : phases) {
    const auto sidecar_rc = summarize_sidecars(
      txn.txn,
      pins_available,
      handle->pins,
      locks_available,
      handle->locks,
      dbis,
      phase,
      prefix_text,
      now_ms,
      out,
      error
    );
    if (sidecar_rc != OCL_PINLIB_STATUS_OK) return sidecar_rc;
  }

  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_read_material_range_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_read_options* options,
  ocl_pinlib_material_read_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_material_read_result(out);
  if (!env || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env and out are required");
  }
  auto rc = validate_material_read_options(options, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  if (!handle->pins_available) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "pins DBI is missing");
  }
  if (!handle->head_available) {
    return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "head DBI is missing");
  }

  const std::string object_text = storage_key_from_canonical_bytes(options->object, options->object_length);
  const MDB_val object_key = key_from_string(object_text);

  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(handle->env, nullptr, MDB_RDONLY, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(material-read)", lmdb_rc);

  ocl_pinlib_pin_prefix_v1 prefix{};
  rc = read_published_pin_prefix(txn.txn, handle->pins, object_key, options->now_ms, &prefix, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  MDB_val pin_lookup = object_key;
  MDB_val pin_value{};
  lmdb_rc = mdb_get(txn.txn, handle->pins, &pin_lookup, &pin_value);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pins)", lmdb_rc);
  Aggregation aggregation{};
  rc = decode_pin_aggregation(prefix, pin_value, &aggregation, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  std::size_t written = 0;
  rc = copy_material_logical_window(
    txn.txn,
    handle->pins,
    handle->pins_available,
    handle->head,
    handle->head_available,
    handle->chnk,
    handle->chnk_available,
    object_text,
    object_key,
    prefix,
    aggregation,
    options->offset,
    options->out,
    options->out_length,
    &written,
    options->now_ms,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  fill_material_read_result(out, prefix, options->offset, written);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_material_read_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_read_begin_options* options,
  ocl_pinlib_material_read** out,
  ocl_pinlib_material_read_result_v1* result,
  ocl_pinlib_error* error
) {
  reset_material_read_begin_result(result);
  if (!out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material read out handle is required");
  }
  *out = nullptr;
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }
  auto rc = validate_material_read_begin_options(options, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  if (!handle->pins_available) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "pins DBI is missing");
  }
  if (!handle->head_available) {
    return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "head DBI is missing");
  }

  const std::string object_text = storage_key_from_canonical_bytes(options->object, options->object_length);
  const MDB_val object_key = key_from_string(object_text);

  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(handle->env, nullptr, MDB_RDONLY, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(material-read-handle)", lmdb_rc);

  ocl_pinlib_pin_prefix_v1 prefix{};
  rc = read_published_pin_prefix(txn.txn, handle->pins, object_key, options->now_ms, &prefix, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  MDB_val pin_lookup = object_key;
  MDB_val pin_value{};
  lmdb_rc = mdb_get(txn.txn, handle->pins, &pin_lookup, &pin_value);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pins)", lmdb_rc);
  Aggregation aggregation{};
  rc = decode_pin_aggregation(prefix, pin_value, &aggregation, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  std::size_t written = 0;
  rc = copy_material_logical_window(
    txn.txn,
    handle->pins,
    handle->pins_available,
    handle->head,
    handle->head_available,
    handle->chnk,
    handle->chnk_available,
    object_text,
    object_key,
    prefix,
    aggregation,
    0,
    nullptr,
    0,
    &written,
    options->now_ms,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  std::unique_ptr<MaterialRead> read(new (std::nothrow) MaterialRead());
  if (!read) {
    return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "failed to allocate material read handle");
  }
  read->txn = txn.txn;
  txn.txn = nullptr;
  read->pins = handle->pins;
  read->head = handle->head;
  read->chnk = handle->chnk;
  read->pins_available = handle->pins_available;
  read->chnk_available = handle->chnk_available;
  read->object = object_text;
  read->aggregation = std::move(aggregation);
  read->prefix = prefix;
  read->now_ms = options->now_ms;

  fill_material_read_result(result, prefix, 0, 0, &read->aggregation);
  *out = reinterpret_cast<ocl_pinlib_material_read*>(read.release());
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_material_read_at_v1(
  ocl_pinlib_material_read* read_handle,
  const ocl_pinlib_material_read_at_options* options,
  ocl_pinlib_material_read_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_material_read_at_result(out);
  if (!out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material read-at result is required");
  }
  MaterialRead* read = reinterpret_cast<MaterialRead*>(read_handle);
  auto rc = validate_material_read_at_options(read, options, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  MDB_val object_key = key_from_string(read->object);
  std::size_t written = 0;
  rc = copy_material_logical_window(
    read->txn,
    read->pins,
    read->pins_available,
    read->head,
    true,
    read->chnk,
    read->chnk_available,
    read->object,
    object_key,
    read->prefix,
    read->aggregation,
    options->offset,
    options->out,
    options->out_length,
    &written,
    read->now_ms,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  fill_material_read_result(out, read->prefix, options->offset, written, &read->aggregation);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

void ocl_pinlib_material_read_close(ocl_pinlib_material_read* read) {
  if (!read) return;
  MaterialRead* handle = reinterpret_cast<MaterialRead*>(read);
  delete handle;
}

ocl_pinlib_status_code ocl_pinlib_read_material_head_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_value_read_options* options,
  ocl_pinlib_value_read_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_value_read_result(out);
  if (!env || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env and out are required");
  }
  auto rc = validate_value_read_options(options, "material head read", error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }

  TxnGuard txn;
  const int lmdb_rc = mdb_txn_begin(handle->env, nullptr, MDB_RDONLY, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(material-head-read)", lmdb_rc);

  const std::string object_storage = storage_key_from_canonical_bytes(options->key, options->key_length);
  const auto head_key_storage = head_key_bytes(object_storage.data(), object_storage.size());
  const MDB_val key = key_from_vector(head_key_storage);
  return copy_stored_value_window(
    txn.txn,
    handle->head,
    handle->head_available,
    key,
    "head",
    options->offset,
    options->out,
    options->out_length,
    out,
    error
  );
}

ocl_pinlib_status_code ocl_pinlib_read_chunk_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_value_read_options* options,
  ocl_pinlib_value_read_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_value_read_result(out);
  if (!env || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env and out are required");
  }
  auto rc = validate_value_read_options(options, "chunk read", error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }

  TxnGuard txn;
  const int lmdb_rc = mdb_txn_begin(handle->env, nullptr, MDB_RDONLY, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(chunk-read)", lmdb_rc);

  const MDB_val key = val_from_bytes(options->key, options->key_length);
  return copy_stored_value_window(
    txn.txn,
    handle->chnk,
    handle->chnk_available,
    key,
    "chnk",
    options->offset,
    options->out,
    options->out_length,
    out,
    error
  );
}

ocl_pinlib_status_code ocl_pinlib_publish_absent_material_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_absent_material_publish_options* options,
  ocl_pinlib_absent_material_publish_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_absent_material_publish_result(out);
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }
  auto rc = validate_absent_material_publish_options(options, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  auto dbi_rc = require_cached_dbi(handle->pins_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->locks_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->head_available, kHeadDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;

  std::vector<std::uint8_t> lock_value;
  rc = build_lock_value_from(
    options->lock_id,
    options->lock_id_length,
    options->now_ms,
    options->lock_expires_at_ms,
    &lock_value,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  std::vector<std::uint8_t> pin_value;
  rc = build_pin_value_from_facts(
    options->pin_created_at_ms,
    options->pin_updated_at_ms,
    options->pin_expires_at_ms,
    static_cast<std::uint64_t>(options->head_length),
    options->payload_length,
    0,
    OCL_PINLIB_AGGREGATION_ABSENT,
    nullptr,
    &pin_value,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  const std::string object_storage = storage_key_from_canonical_bytes(options->object, options->object_length);
  const MDB_val object_key = key_from_string(object_storage);
  const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val lock_key = key_from_vector(lock_key_storage);
  const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val head_key = key_from_vector(head_key_storage);
  bool replaced_expired_lock = false;
  const bool overwrite = write_overwrite_requested(options->flags);

  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(absent-publish)", lmdb_rc);

  if (!overwrite) {
    rc = ensure_pin_absent(txn.txn, handle->pins, object_key, error);
    if (rc != OCL_PINLIB_STATUS_OK) {
      if (rc != OCL_PINLIB_STATUS_ALREADY_EXISTS) return rc;
      if (out) {
        out->byte_length = static_cast<std::uint64_t>(options->head_length) + options->payload_length;
        out->header_length = static_cast<std::uint64_t>(options->head_length);
        out->payload_length = options->payload_length;
        out->chunk_count = 0;
        out->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
        out->replaced_expired_lock = 0;
      }
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
  }

  bool existing_lock_found = false;
  ocl_pinlib_lock_v1 existing_lock{};
  rc = read_lock_for_key(
    txn.txn,
    handle->locks,
    object_key,
    options->now_ms,
    &existing_lock_found,
    &existing_lock,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (existing_lock_found && !existing_lock.is_expired) {
    return set_error(error, OCL_PINLIB_STATUS_LOCKED, "active object lock already exists");
  }
  replaced_expired_lock = existing_lock_found && existing_lock.is_expired;

  if (overwrite) {
    rc = delete_existing_material_for_overwrite(
      txn.txn,
      handle,
      object_storage,
      object_key,
      options->now_ms,
      OCL_PINLIB_AGGREGATION_ABSENT,
      options->payload_length,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
  }

  MDB_val lock_data = val_from_bytes(lock_value.data(), lock_value.size());
  lmdb_rc = mdb_put(txn.txn, handle->locks, &lock_key, &lock_data, 0);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins/lock)", lmdb_rc);

  MDB_val head_data = val_from_bytes(options->head, options->head_length);
  lmdb_rc = mdb_put(txn.txn, handle->head, &head_key, &head_data, 0);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(head)", lmdb_rc);

  MDB_val pin_data = val_from_bytes(pin_value.data(), pin_value.size());
  lmdb_rc = mdb_put(txn.txn, handle->pins, const_cast<MDB_val*>(&object_key), &pin_data, MDB_NOOVERWRITE);
  if (lmdb_rc == MDB_KEYEXIST) {
    if (out) {
      out->byte_length = static_cast<std::uint64_t>(options->head_length) + options->payload_length;
      out->header_length = static_cast<std::uint64_t>(options->head_length);
      out->payload_length = options->payload_length;
      out->chunk_count = 0;
      out->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
      out->replaced_expired_lock = 0;
    }
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins)", lmdb_rc);

  lmdb_rc = mdb_del(txn.txn, handle->locks, &lock_key, nullptr);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_del(pins/lock)", lmdb_rc);

  rc = commit_txn(&txn, "mdb_txn_commit(absent-publish)", error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  if (out) {
    out->byte_length = static_cast<std::uint64_t>(options->head_length) + options->payload_length;
    out->header_length = static_cast<std::uint64_t>(options->head_length);
    out->payload_length = options->payload_length;
    out->chunk_count = 0;
    out->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
    out->replaced_expired_lock = replaced_expired_lock ? 1u : 0u;
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_lock_plan_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_lock_plan_options* options,
  ocl_pinlib_lock_plan** out,
  ocl_pinlib_error* error
) {
  if (!env || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env and out are required");
  }
  *out = nullptr;

  const std::uint8_t* prefix = nullptr;
  std::size_t prefix_length = 0;
  std::uint64_t now_ms = 0;
  if (options) {
    if (options->version != OCL_PINLIB_ABI_VERSION ||
        options->size < sizeof(ocl_pinlib_lock_plan_options)) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unsupported lock plan options version or size");
    }
    if (options->prefix_length != 0 && !options->prefix) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "lock plan prefix is missing");
    }
    if (options->flags != 0) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "unknown lock plan option flags are set");
    }
    prefix = options->prefix;
    prefix_length = options->prefix_length;
    now_ms = options->now_ms;
  }
  if (now_ms == 0) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "lock plan now_ms is required");
  }

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }

  LockPlan* plan = new (std::nothrow) LockPlan();
  if (!plan) {
    return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "failed to allocate lock plan handle");
  }
  std::string object_prefix;
  if (prefix_length != 0) object_prefix = storage_prefix_from_canonical_bytes(prefix, prefix_length);
  plan->prefix = lock_scan_prefix(object_prefix);
  plan->now_ms = now_ms;

  if (!handle->locks_available) {
    plan->done = true;
    *out = reinterpret_cast<ocl_pinlib_lock_plan*>(plan);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  int rc = mdb_txn_begin(handle->env, nullptr, MDB_RDONLY, &plan->txn);
  if (rc != MDB_SUCCESS) {
    delete plan;
    return set_lmdb_error(error, "mdb_txn_begin(lock-plan)", rc);
  }

  rc = mdb_cursor_open(plan->txn, handle->locks, &plan->cursor);
  if (rc != MDB_SUCCESS) {
    delete plan;
    return set_lmdb_error(error, "mdb_cursor_open(pins/lock)", rc);
  }

  *out = reinterpret_cast<ocl_pinlib_lock_plan*>(plan);
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_lock_plan_next(
  ocl_pinlib_lock_plan* plan,
  ocl_pinlib_lock_plan_item_v1* out,
  ocl_pinlib_error* error
) {
  if (!plan || !out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "plan and out are required");
  }
  LockPlan* handle = reinterpret_cast<LockPlan*>(plan);
  reset_lock_plan_item(out);
  if (handle->done || !handle->cursor) {
    clear_error(error);
    return OCL_PINLIB_STATUS_DONE;
  }

  while (true) {
    MDB_val key{};
    MDB_val value{};
    bool done = false;
    const auto scan_rc = cursor_next_with_prefix(
      handle->cursor,
      &handle->started,
      handle->prefix,
      &key,
      &value,
      &done,
      error
    );
    if (scan_rc != OCL_PINLIB_STATUS_OK) return scan_rc;
    if (done) {
      handle->done = true;
      handle->close_resources();
      clear_error(error);
      return OCL_PINLIB_STATUS_DONE;
    }

    MDB_val object_key{};
    if (!strip_key_prefix(key, kLockKeyPrefix, sizeof(kLockKeyPrefix), &object_key)) continue;

    ocl_pinlib_lock_v1 lock{};
    ocl_pinlib_error decode_error{};
    const auto decode_rc = ocl_pinlib_decode_lock_v1(
      static_cast<const std::uint8_t*>(value.mv_data),
      value.mv_size,
      handle->now_ms,
      &lock,
      &decode_error
    );
    ocl_pinlib_error_clear(&decode_error);
    if (decode_rc != OCL_PINLIB_STATUS_OK) {
      handle->object_scratch = canonical_key_from_storage_bytes(object_key.mv_data, object_key.mv_size);
      fill_lock_plan_item(out, handle->object_scratch, value, OCL_PINLIB_LOCK_PLAN_REASON_INVALID_LOCK, nullptr);
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    if (!lock.is_expired) continue;

    handle->object_scratch = canonical_key_from_storage_bytes(object_key.mv_data, object_key.mv_size);
    fill_lock_plan_item(out, handle->object_scratch, value, OCL_PINLIB_LOCK_PLAN_REASON_EXPIRED, &lock);
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
}

void ocl_pinlib_lock_plan_close(ocl_pinlib_lock_plan* plan) {
  if (!plan) return;
  delete reinterpret_cast<LockPlan*>(plan);
}

ocl_pinlib_status_code ocl_pinlib_cleanup_lock_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_lock_cleanup_options* options,
  ocl_pinlib_lock_cleanup_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_lock_cleanup_result(out);
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }
  const auto options_rc = validate_lock_cleanup_options(options, error);
  if (options_rc != OCL_PINLIB_STATUS_OK) return options_rc;

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  if (!handle->locks_available) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  TxnGuard txn;
  int rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(lock-cleanup)", rc);

  const std::string object_text = storage_key_from_canonical_bytes(options->object, options->object_length);
  MDB_val object_key = key_from_string(object_text);
  const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val lock_key = key_from_vector(lock_key_storage);
  MDB_val lookup = lock_key;
  MDB_val value{};
  rc = mdb_get(txn.txn, handle->locks, &lookup, &value);
  if (rc == MDB_NOTFOUND) {
    const auto commit_rc = commit_txn(&txn, "mdb_txn_commit(lock-cleanup-missing)", error);
    if (commit_rc != OCL_PINLIB_STATUS_OK) return commit_rc;
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(pins/lock)", rc);

  ocl_pinlib_lock_v1 lock{};
  ocl_pinlib_error decode_error{};
  const auto decode_rc = ocl_pinlib_decode_lock_v1(
    static_cast<const std::uint8_t*>(value.mv_data),
    value.mv_size,
    options->now_ms,
    &lock,
    &decode_error
  );
  ocl_pinlib_error_clear(&decode_error);

  std::uint32_t reason = OCL_PINLIB_LOCK_PLAN_REASON_NONE;
  if (decode_rc != OCL_PINLIB_STATUS_OK) {
    reason = OCL_PINLIB_LOCK_PLAN_REASON_INVALID_LOCK;
  } else if (lock.is_expired) {
    reason = OCL_PINLIB_LOCK_PLAN_REASON_EXPIRED;
  } else {
    const auto commit_rc = commit_txn(&txn, "mdb_txn_commit(lock-cleanup-active)", error);
    if (commit_rc != OCL_PINLIB_STATUS_OK) return commit_rc;
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  rc = mdb_del(txn.txn, handle->locks, &lock_key, nullptr);
  if (rc == MDB_NOTFOUND) {
    const auto commit_rc = commit_txn(&txn, "mdb_txn_commit(lock-cleanup-raced)", error);
    if (commit_rc != OCL_PINLIB_STATUS_OK) return commit_rc;
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }
  if (rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_del(pins/lock)", rc);

  if (out) {
    out->deleted_lock = 1;
    out->reason = reason;
    out->target_value_length = static_cast<std::uint64_t>(value.mv_size);
  }

  const auto commit_rc = commit_txn(&txn, "mdb_txn_commit(lock-cleanup)", error);
  if (commit_rc != OCL_PINLIB_STATUS_OK) return commit_rc;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_commit_blob_material_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_blob_commit_options* options,
  ocl_pinlib_blob_commit_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_blob_commit_result(out);
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  const auto options_rc = validate_blob_commit_options(options, error);
  if (options_rc != OCL_PINLIB_STATUS_OK) return options_rc;
  auto dbi_rc = require_cached_dbi(handle->pins_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->locks_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->head_available, kHeadDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->chnk_available, kChnkDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->rvrs_available, kRvrsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;

  std::vector<std::uint8_t> lock_value;
  auto rc = build_lock_value(options, &lock_value, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  std::vector<std::uint8_t> pin_value;
  rc = build_material_commit_pin_value(options, &pin_value, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  const std::string object_storage = storage_key_from_canonical_bytes(options->object, options->object_length);
  const MDB_val object_key = key_from_string(object_storage);
  const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val lock_key = key_from_vector(lock_key_storage);
  const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val head_key = key_from_vector(head_key_storage);
  bool replaced_expired_lock = false;
  const bool overwrite = write_overwrite_requested(options->flags);

  if (!overwrite) {
    TxnGuard txn;
    int lmdb_rc = mdb_txn_begin(handle->env, nullptr, MDB_RDONLY, &txn.txn);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(single-shot-conflict-check)", lmdb_rc);
    bool exists = false;
    rc = pin_exists(txn.txn, handle->pins, object_key, &exists, error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (exists) {
      if (out) {
        out->byte_length = static_cast<std::uint64_t>(options->head_length) +
          static_cast<std::uint64_t>(options->payload_length);
        out->header_length = static_cast<std::uint64_t>(options->head_length);
        out->payload_length = static_cast<std::uint64_t>(options->payload_length);
        out->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
        out->replaced_expired_lock = 0;
      }
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
  }

  {
    TxnGuard txn;
    int lmdb_rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(single-shot-lock)", lmdb_rc);

    if (!overwrite) {
      rc = ensure_pin_absent(txn.txn, handle->pins, object_key, error);
      if (rc != OCL_PINLIB_STATUS_OK) {
        if (rc != OCL_PINLIB_STATUS_ALREADY_EXISTS) return rc;
        if (out) {
          out->byte_length = static_cast<std::uint64_t>(options->head_length) +
            static_cast<std::uint64_t>(options->payload_length);
          out->header_length = static_cast<std::uint64_t>(options->head_length);
          out->payload_length = static_cast<std::uint64_t>(options->payload_length);
          out->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
          out->replaced_expired_lock = 0;
        }
        clear_error(error);
        return OCL_PINLIB_STATUS_OK;
      }
    }

    bool existing_lock_found = false;
    ocl_pinlib_lock_v1 existing_lock{};
    rc = read_lock_for_key(
      txn.txn,
      handle->locks,
      object_key,
      options->now_ms,
      &existing_lock_found,
      &existing_lock,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (existing_lock_found && !existing_lock.is_expired) {
      return set_error(error, OCL_PINLIB_STATUS_LOCKED, "active object lock already exists");
    }
    replaced_expired_lock = existing_lock_found && existing_lock.is_expired;

    if (overwrite) {
      clear_error(error);
    }

    MDB_val lock_data = val_from_bytes(lock_value.data(), lock_value.size());
    lmdb_rc = mdb_put(txn.txn, handle->locks, &lock_key, &lock_data, 0);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins/lock)", lmdb_rc);

    rc = commit_txn(&txn, "mdb_txn_commit(single-shot-lock)", error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
  }

  {
    TxnGuard txn;
    int lmdb_rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(single-shot-commit)", lmdb_rc);

    bool lock_found = false;
    ocl_pinlib_lock_v1 lock{};
    rc = read_lock_for_key(
      txn.txn,
      handle->locks,
      object_key,
      options->now_ms,
      &lock_found,
      &lock,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (!lock_found ||
        lock.is_expired ||
        !lock_id_matches(lock, options->lock_id, options->lock_id_length)) {
      return set_error(error, OCL_PINLIB_STATUS_LOCK_CONFLICT, "object lock changed before pin publication");
    }

    if (overwrite) {
      rc = delete_existing_material_for_overwrite(
        txn.txn,
        handle,
        object_storage,
        object_key,
        options->now_ms,
        OCL_PINLIB_AGGREGATION_CONTIGUOUS,
        options->payload_length,
        error
      );
      if (rc != OCL_PINLIB_STATUS_OK) return rc;
    } else {
      rc = ensure_pin_absent(txn.txn, handle->pins, object_key, error);
      if (rc != OCL_PINLIB_STATUS_OK) {
        if (rc != OCL_PINLIB_STATUS_ALREADY_EXISTS) return rc;
        const int del_rc = mdb_del(txn.txn, handle->locks, &lock_key, nullptr);
        if (del_rc != MDB_SUCCESS && del_rc != MDB_NOTFOUND) {
          return set_lmdb_error(error, "mdb_del(pins/lock)", del_rc);
        }
        const auto cleanup_rc = commit_txn(&txn, "mdb_txn_commit(single-shot-commit-cleanup)", error);
        if (cleanup_rc != OCL_PINLIB_STATUS_OK) return cleanup_rc;
        if (out) {
          out->byte_length = static_cast<std::uint64_t>(options->head_length) +
            static_cast<std::uint64_t>(options->payload_length);
          out->header_length = static_cast<std::uint64_t>(options->head_length);
          out->payload_length = static_cast<std::uint64_t>(options->payload_length);
          out->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
          out->replaced_expired_lock = 0;
        }
        clear_error(error);
        return OCL_PINLIB_STATUS_OK;
      }
    }

    MDB_val head_data = val_from_bytes(options->head, options->head_length);
    lmdb_rc = mdb_put(txn.txn, handle->head, &head_key, &head_data, 0);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(head)", lmdb_rc);

    std::uint32_t written_chunk_count = 0;
    rc = put_payload_chunks_in_txn(
      txn.txn,
      handle->chnk,
      object_storage,
      options->payload,
      options->payload_length,
      &written_chunk_count,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;

    std::uint32_t expected_chunk_count = 0;
    rc = required_chunk_count_impl(
      static_cast<std::uint64_t>(options->payload_length),
      &expected_chunk_count,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (written_chunk_count != expected_chunk_count) {
      return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "material commit chunk_count changed during write");
    }

    MDB_val pin_data = val_from_bytes(pin_value.data(), pin_value.size());
    lmdb_rc = mdb_put(txn.txn, handle->pins, const_cast<MDB_val*>(&object_key), &pin_data, MDB_NOOVERWRITE);
    if (lmdb_rc == MDB_KEYEXIST) {
      MDB_txn* abort_txn = txn.txn;
      txn.txn = nullptr;
      mdb_txn_abort(abort_txn);

      TxnGuard cleanup_txn;
      lmdb_rc = mdb_txn_begin(handle->env, nullptr, 0, &cleanup_txn.txn);
      if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(single-shot-conflict-cleanup)", lmdb_rc);
      const int del_rc = mdb_del(cleanup_txn.txn, handle->locks, &lock_key, nullptr);
      if (del_rc != MDB_SUCCESS && del_rc != MDB_NOTFOUND) {
        return set_lmdb_error(error, "mdb_del(pins/lock)", del_rc);
      }
      const auto cleanup_rc = commit_txn(&cleanup_txn, "mdb_txn_commit(single-shot-conflict-cleanup)", error);
      if (cleanup_rc != OCL_PINLIB_STATUS_OK) return cleanup_rc;
      if (out) {
        out->byte_length = static_cast<std::uint64_t>(options->head_length) +
          static_cast<std::uint64_t>(options->payload_length);
        out->header_length = static_cast<std::uint64_t>(options->head_length);
        out->payload_length = static_cast<std::uint64_t>(options->payload_length);
        out->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
        out->replaced_expired_lock = 0;
      }
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins)", lmdb_rc);

    lmdb_rc = mdb_del(txn.txn, handle->locks, &lock_key, nullptr);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_del(pins/lock)", lmdb_rc);

    rc = commit_txn(&txn, "mdb_txn_commit(single-shot-commit)", error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
  }

  if (out) {
    out->byte_length = static_cast<std::uint64_t>(options->head_length) +
      static_cast<std::uint64_t>(options->payload_length);
    out->header_length = static_cast<std::uint64_t>(options->head_length);
    out->payload_length = static_cast<std::uint64_t>(options->payload_length);
    out->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
    out->replaced_expired_lock = replaced_expired_lock ? 1u : 0u;
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_commit_blob_material_batch_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_blob_commit_batch_options* options,
  ocl_pinlib_blob_commit_batch_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_blob_commit_batch_result(out);
  if (options && options->results) {
    for (std::size_t i = 0; i < options->results_count; ++i) {
      reset_blob_commit_result(&options->results[i]);
    }
  }
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  const auto options_rc = validate_blob_commit_batch_options(options, error);
  if (options_rc != OCL_PINLIB_STATUS_OK) return options_rc;
  if (out) {
    out->item_count = options->item_count;
  }
  if (options->item_count == 0) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  auto dbi_rc = require_cached_dbi(handle->pins_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->locks_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->head_available, kHeadDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->chnk_available, kChnkDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->rvrs_available, kRvrsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;

  struct PreparedBlobCommit {
    std::string object_storage;
    std::vector<std::uint8_t> pin_value;
  };
  std::vector<PreparedBlobCommit> prepared;
  prepared.reserve(options->item_count);
  for (std::size_t i = 0; i < options->item_count; ++i) {
    PreparedBlobCommit item;
    item.object_storage = storage_key_from_canonical_bytes(
      options->items[i].object,
      options->items[i].object_length
    );
    const auto rc = build_material_commit_pin_value(&options->items[i], &item.pin_value, error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    prepared.push_back(std::move(item));
  }

  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(batch-blob-commit)", lmdb_rc);

  for (std::size_t i = 0; i < options->item_count; ++i) {
    const ocl_pinlib_blob_commit_options& item = options->items[i];
    const PreparedBlobCommit& material = prepared[i];
    ocl_pinlib_blob_commit_result_v1* item_result =
      options->results ? &options->results[i] : nullptr;
    const MDB_val object_key = key_from_string(material.object_storage);
    const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
    MDB_val lock_key = key_from_vector(lock_key_storage);
    const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
    MDB_val head_key = key_from_vector(head_key_storage);
    const bool overwrite = write_overwrite_requested(item.flags);

    if (!overwrite) {
      bool exists = false;
      const auto exists_rc = pin_exists(txn.txn, handle->pins, object_key, &exists, error);
      if (exists_rc != OCL_PINLIB_STATUS_OK) return exists_rc;
      if (exists) {
        fill_blob_commit_result(item_result, item, material.pin_value.size(), false);
        if (out) {
          ++out->existing_count;
          out->byte_length += static_cast<std::uint64_t>(item.head_length) +
            static_cast<std::uint64_t>(item.payload_length);
          out->header_length += static_cast<std::uint64_t>(item.head_length);
          out->payload_length += static_cast<std::uint64_t>(item.payload_length);
          out->pin_value_length += static_cast<std::uint64_t>(material.pin_value.size());
        }
        continue;
      }
    }

    bool existing_lock_found = false;
    ocl_pinlib_lock_v1 existing_lock{};
    auto rc = read_lock_for_key(
      txn.txn,
      handle->locks,
      object_key,
      item.now_ms,
      &existing_lock_found,
      &existing_lock,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (existing_lock_found && !existing_lock.is_expired) {
      return set_error(error, OCL_PINLIB_STATUS_LOCKED, "active object lock already exists");
    }
    const bool replaced_expired_lock = existing_lock_found && existing_lock.is_expired;
    if (replaced_expired_lock) {
      lmdb_rc = mdb_del(txn.txn, handle->locks, &lock_key, nullptr);
      if (lmdb_rc != MDB_SUCCESS && lmdb_rc != MDB_NOTFOUND) {
        return set_lmdb_error(error, "mdb_del(pins/lock)", lmdb_rc);
      }
    }
    if (overwrite) {
      clear_error(error);
      rc = delete_existing_material_for_overwrite(
        txn.txn,
        handle,
        material.object_storage,
        object_key,
        item.now_ms,
        OCL_PINLIB_AGGREGATION_CONTIGUOUS,
        item.payload_length,
        error
      );
      if (rc != OCL_PINLIB_STATUS_OK) return rc;
    } else {
      rc = ensure_pin_absent(txn.txn, handle->pins, object_key, error);
      if (rc != OCL_PINLIB_STATUS_OK) {
        if (rc != OCL_PINLIB_STATUS_ALREADY_EXISTS) return rc;
        fill_blob_commit_result(item_result, item, material.pin_value.size(), false);
        if (out) {
          ++out->existing_count;
          out->byte_length += static_cast<std::uint64_t>(item.head_length) +
            static_cast<std::uint64_t>(item.payload_length);
          out->header_length += static_cast<std::uint64_t>(item.head_length);
          out->payload_length += static_cast<std::uint64_t>(item.payload_length);
          out->pin_value_length += static_cast<std::uint64_t>(material.pin_value.size());
        }
        clear_error(error);
        continue;
      }
    }

    MDB_val head_data = val_from_bytes(item.head, item.head_length);
    lmdb_rc = mdb_put(txn.txn, handle->head, &head_key, &head_data, 0);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(head)", lmdb_rc);

    std::uint32_t written_chunk_count = 0;
    rc = put_payload_chunks_in_txn(
      txn.txn,
      handle->chnk,
      material.object_storage,
      item.payload,
      item.payload_length,
      &written_chunk_count,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;

    std::uint32_t expected_chunk_count = 0;
    rc = required_chunk_count_impl(
      static_cast<std::uint64_t>(item.payload_length),
      &expected_chunk_count,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (written_chunk_count != expected_chunk_count) {
      return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "material commit chunk_count changed during write");
    }

    MDB_val pin_data = val_from_bytes(material.pin_value.data(), material.pin_value.size());
    lmdb_rc = mdb_put(txn.txn, handle->pins, const_cast<MDB_val*>(&object_key), &pin_data, MDB_NOOVERWRITE);
    if (lmdb_rc == MDB_KEYEXIST && !overwrite) {
      fill_blob_commit_result(item_result, item, material.pin_value.size(), false);
      if (out) {
        ++out->existing_count;
        out->byte_length += static_cast<std::uint64_t>(item.head_length) +
          static_cast<std::uint64_t>(item.payload_length);
        out->header_length += static_cast<std::uint64_t>(item.head_length);
        out->payload_length += static_cast<std::uint64_t>(item.payload_length);
        out->pin_value_length += static_cast<std::uint64_t>(material.pin_value.size());
      }
      clear_error(error);
      continue;
    }
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins)", lmdb_rc);

    fill_blob_commit_result(item_result, item, material.pin_value.size(), replaced_expired_lock);
    if (out) {
      ++out->committed_count;
      out->byte_length += static_cast<std::uint64_t>(item.head_length) +
        static_cast<std::uint64_t>(item.payload_length);
      out->header_length += static_cast<std::uint64_t>(item.head_length);
      out->payload_length += static_cast<std::uint64_t>(item.payload_length);
      out->pin_value_length += static_cast<std::uint64_t>(material.pin_value.size());
      if (replaced_expired_lock) ++out->replaced_expired_lock_count;
    }
  }

  const auto commit_rc = commit_txn(&txn, "mdb_txn_commit(batch-blob-commit)", error);
  if (commit_rc != OCL_PINLIB_STATUS_OK) return commit_rc;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_commit_reader_material_batch_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_reader_commit_batch_options* options,
  ocl_pinlib_blob_commit_batch_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_blob_commit_batch_result(out);
  if (options && options->results) {
    for (std::size_t i = 0; i < options->results_count; ++i) {
      reset_blob_commit_result(&options->results[i]);
    }
  }
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  const auto options_rc = validate_reader_commit_batch_options(options, error);
  if (options_rc != OCL_PINLIB_STATUS_OK) return options_rc;
  if (out) {
    out->item_count = options->item_count;
  }
  if (options->item_count == 0) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  auto dbi_rc = require_cached_dbi(handle->pins_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->locks_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->head_available, kHeadDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->chnk_available, kChnkDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->rvrs_available, kRvrsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;

  struct PreparedReaderCommit {
    std::string object_storage;
    std::vector<std::uint8_t> pin_value;
  };
  std::vector<PreparedReaderCommit> prepared;
  prepared.reserve(options->item_count);
  for (std::size_t i = 0; i < options->item_count; ++i) {
    PreparedReaderCommit item;
    item.object_storage = storage_key_from_canonical_bytes(
      options->items[i].object,
      options->items[i].object_length
    );
    const auto rc = build_reader_commit_pin_value(&options->items[i], &item.pin_value, error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    prepared.push_back(std::move(item));
  }

  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(batch-reader-commit)", lmdb_rc);

  for (std::size_t i = 0; i < options->item_count; ++i) {
    const ocl_pinlib_reader_commit_options& item = options->items[i];
    const PreparedReaderCommit& material = prepared[i];
    ocl_pinlib_blob_commit_result_v1* item_result =
      options->results ? &options->results[i] : nullptr;
    const MDB_val object_key = key_from_string(material.object_storage);
    const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
    MDB_val lock_key = key_from_vector(lock_key_storage);
    const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
    MDB_val head_key = key_from_vector(head_key_storage);
    const bool overwrite = write_overwrite_requested(item.flags);

    if (!overwrite) {
      bool exists = false;
      const auto exists_rc = pin_exists(txn.txn, handle->pins, object_key, &exists, error);
      if (exists_rc != OCL_PINLIB_STATUS_OK) return exists_rc;
      if (exists) {
        fill_reader_commit_result(item_result, item, material.pin_value.size(), false);
        if (out) {
          ++out->existing_count;
          out->byte_length += static_cast<std::uint64_t>(item.head_length) + item.payload_length;
          out->header_length += static_cast<std::uint64_t>(item.head_length);
          out->payload_length += item.payload_length;
          out->pin_value_length += static_cast<std::uint64_t>(material.pin_value.size());
        }
        continue;
      }
    }

    bool existing_lock_found = false;
    ocl_pinlib_lock_v1 existing_lock{};
    auto rc = read_lock_for_key(
      txn.txn,
      handle->locks,
      object_key,
      item.now_ms,
      &existing_lock_found,
      &existing_lock,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (existing_lock_found && !existing_lock.is_expired) {
      return set_error(error, OCL_PINLIB_STATUS_LOCKED, "active object lock already exists");
    }
    const bool replaced_expired_lock = existing_lock_found && existing_lock.is_expired;
    if (replaced_expired_lock) {
      lmdb_rc = mdb_del(txn.txn, handle->locks, &lock_key, nullptr);
      if (lmdb_rc != MDB_SUCCESS && lmdb_rc != MDB_NOTFOUND) {
        return set_lmdb_error(error, "mdb_del(pins/lock)", lmdb_rc);
      }
    }
    if (overwrite) {
      clear_error(error);
      rc = delete_existing_material_for_overwrite(
        txn.txn,
        handle,
        material.object_storage,
        object_key,
        item.now_ms,
        OCL_PINLIB_AGGREGATION_CONTIGUOUS,
        item.payload_length,
        error
      );
      if (rc != OCL_PINLIB_STATUS_OK) return rc;
    } else {
      rc = ensure_pin_absent(txn.txn, handle->pins, object_key, error);
      if (rc != OCL_PINLIB_STATUS_OK) {
        if (rc != OCL_PINLIB_STATUS_ALREADY_EXISTS) return rc;
        fill_reader_commit_result(item_result, item, material.pin_value.size(), false);
        if (out) {
          ++out->existing_count;
          out->byte_length += static_cast<std::uint64_t>(item.head_length) + item.payload_length;
          out->header_length += static_cast<std::uint64_t>(item.head_length);
          out->payload_length += item.payload_length;
          out->pin_value_length += static_cast<std::uint64_t>(material.pin_value.size());
        }
        clear_error(error);
        continue;
      }
    }

    MDB_val head_data = val_from_bytes(item.head, item.head_length);
    lmdb_rc = mdb_put(txn.txn, handle->head, &head_key, &head_data, 0);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(head)", lmdb_rc);

    std::uint32_t written_chunk_count = 0;
    rc = put_payload_chunks_from_reader_in_txn(
      txn.txn,
      handle->chnk,
      material.object_storage,
      item,
      &written_chunk_count,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;

    std::uint32_t expected_chunk_count = 0;
    rc = required_chunk_count_impl(item.payload_length, &expected_chunk_count, error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (written_chunk_count != expected_chunk_count) {
      return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "reader commit chunk_count changed during write");
    }

    MDB_val pin_data = val_from_bytes(material.pin_value.data(), material.pin_value.size());
    lmdb_rc = mdb_put(txn.txn, handle->pins, const_cast<MDB_val*>(&object_key), &pin_data, MDB_NOOVERWRITE);
    if (lmdb_rc == MDB_KEYEXIST && !overwrite) {
      fill_reader_commit_result(item_result, item, material.pin_value.size(), false);
      if (out) {
        ++out->existing_count;
        out->byte_length += static_cast<std::uint64_t>(item.head_length) + item.payload_length;
        out->header_length += static_cast<std::uint64_t>(item.head_length);
        out->payload_length += item.payload_length;
        out->pin_value_length += static_cast<std::uint64_t>(material.pin_value.size());
      }
      clear_error(error);
      continue;
    }
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins)", lmdb_rc);

    fill_reader_commit_result(item_result, item, material.pin_value.size(), replaced_expired_lock);
    if (out) {
      ++out->committed_count;
      out->byte_length += static_cast<std::uint64_t>(item.head_length) + item.payload_length;
      out->header_length += static_cast<std::uint64_t>(item.head_length);
      out->payload_length += item.payload_length;
      out->pin_value_length += static_cast<std::uint64_t>(material.pin_value.size());
      if (replaced_expired_lock) ++out->replaced_expired_lock_count;
    }
  }

  const auto commit_rc = commit_txn(&txn, "mdb_txn_commit(batch-reader-commit)", error);
  if (commit_rc != OCL_PINLIB_STATUS_OK) return commit_rc;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_publish_span_material_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_span_publish_options* options,
  ocl_pinlib_span_publish_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_span_publish_result(out);
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  const auto options_rc = validate_span_publish_options(options, error);
  if (options_rc != OCL_PINLIB_STATUS_OK) return options_rc;
  const std::uint64_t payload_length = span_publish_payload_length(options);
  auto dbi_rc = require_cached_dbi(handle->pins_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->locks_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->head_available, kHeadDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->chnk_available, kChnkDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->rvrs_available, kRvrsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;

  const std::string object_storage =
    storage_key_from_canonical_bytes(options->object, options->object_length);
  const std::string source_object(
    reinterpret_cast<const char*>(options->source_object),
    options->source_object_length
  );
  const std::string source_storage = storage_key_from_canonical_string(source_object);
  if (object_storage == source_storage) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span material cannot source itself");
  }

  std::vector<std::uint8_t> lock_value;
  auto rc = build_lock_value_from(
    options->lock_id,
    options->lock_id_length,
    options->now_ms,
    options->lock_expires_at_ms,
    &lock_value,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  const auto pin_body = encode_span_pin_body(
    source_object,
    options->source_offset,
    options->source_length
  );
  std::vector<std::uint8_t> pin_value;
  rc = build_pin_value_from_facts(
    options->pin_created_at_ms,
    options->pin_updated_at_ms,
    options->pin_expires_at_ms,
    static_cast<std::uint64_t>(options->head_length),
    payload_length,
    0,
    OCL_PINLIB_AGGREGATION_SPAN,
    &pin_body,
    &pin_value,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  const MDB_val object_key = key_from_string(object_storage);
  const MDB_val source_key = key_from_string(source_storage);
  const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val lock_key = key_from_vector(lock_key_storage);
  const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val head_key = key_from_vector(head_key_storage);
  bool replaced_expired_lock = false;
  const bool overwrite = write_overwrite_requested(options->flags);

  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(span-publish)", lmdb_rc);

  if (!overwrite) {
    rc = ensure_pin_absent(txn.txn, handle->pins, object_key, error);
    if (rc != OCL_PINLIB_STATUS_OK) {
      if (rc != OCL_PINLIB_STATUS_ALREADY_EXISTS) return rc;
      bool matches = false;
      const auto match_rc = existing_dependency_publish_matches(
        txn.txn,
        handle->pins,
        handle->head,
        handle->rvrs,
        object_key,
        object_storage,
        pin_value,
        options->head,
        options->head_length,
        source_storage,
        &matches,
        error
      );
      if (match_rc != OCL_PINLIB_STATUS_OK) return match_rc;
      if (!matches) {
        return set_error(error, OCL_PINLIB_STATUS_ALREADY_EXISTS, "pin object already exists with different span material facts");
      }
      if (out) {
        out->byte_length = static_cast<std::uint64_t>(options->head_length) + payload_length;
        out->header_length = static_cast<std::uint64_t>(options->head_length);
        out->payload_length = payload_length;
        out->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
        out->replaced_expired_lock = 0;
      }
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
  }

  bool existing_lock_found = false;
  ocl_pinlib_lock_v1 existing_lock{};
  rc = read_lock_for_key(
    txn.txn,
    handle->locks,
    object_key,
    options->now_ms,
    &existing_lock_found,
    &existing_lock,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (existing_lock_found && !existing_lock.is_expired) {
    return set_error(error, OCL_PINLIB_STATUS_LOCKED, "active object lock already exists");
  }
  replaced_expired_lock = existing_lock_found && existing_lock.is_expired;

  MDB_val source_pin_value{};
  MDB_val source_lookup = source_key;
  lmdb_rc = mdb_get(txn.txn, handle->pins, &source_lookup, &source_pin_value);
  if (lmdb_rc == MDB_NOTFOUND) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "span source pin is missing");
  }
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(source pin)", lmdb_rc);
  ocl_pinlib_pin_prefix_v1 source_prefix{};
  rc = ocl_pinlib_decode_pin_prefix_v1(
    static_cast<const std::uint8_t*>(source_pin_value.mv_data),
    source_pin_value.mv_size,
    &source_prefix,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (source_prefix.state != OCL_PINLIB_PIN_AVAILABLE) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "span source pin is not available");
  }
  if (options->now_ms != 0 && source_prefix.expires_at_ms != 0 && source_prefix.expires_at_ms <= options->now_ms) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "span source pin is expired");
  }
  if (!ocl_pinlib_pin_is_contiguous(&source_prefix) && !ocl_pinlib_pin_is_absent(&source_prefix)) {
    return set_error(error, OCL_PINLIB_STATUS_UNSUPPORTED, "span source material must be contiguous or absent");
  }
  if (options->source_offset > source_prefix.payload_length ||
      options->source_length > source_prefix.payload_length - options->source_offset) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span is outside source payload");
  }

  if (overwrite) {
    rc = delete_existing_material_for_overwrite(
      txn.txn,
      handle,
      object_storage,
      object_key,
      options->now_ms,
      OCL_PINLIB_AGGREGATION_SPAN,
      payload_length,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
  }

  MDB_val lock_data = val_from_bytes(lock_value.data(), lock_value.size());
  lmdb_rc = mdb_put(txn.txn, handle->locks, &lock_key, &lock_data, 0);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins/lock)", lmdb_rc);

  MDB_val head_data = val_from_bytes(options->head, options->head_length);
  lmdb_rc = mdb_put(txn.txn, handle->head, &head_key, &head_data, 0);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(head)", lmdb_rc);

  rc = put_reverse_dependency(txn.txn, handle->rvrs, source_storage, object_storage, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  MDB_val pin_data = val_from_bytes(pin_value.data(), pin_value.size());
  lmdb_rc = mdb_put(txn.txn, handle->pins, const_cast<MDB_val*>(&object_key), &pin_data, MDB_NOOVERWRITE);
  if (lmdb_rc == MDB_KEYEXIST) {
    return set_error(error, OCL_PINLIB_STATUS_ALREADY_EXISTS, "pin object already exists during span publication");
  }
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins)", lmdb_rc);

  lmdb_rc = mdb_del(txn.txn, handle->locks, &lock_key, nullptr);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_del(pins/lock)", lmdb_rc);

  rc = commit_txn(&txn, "mdb_txn_commit(span-publish)", error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  if (out) {
    out->byte_length = static_cast<std::uint64_t>(options->head_length) + payload_length;
    out->header_length = static_cast<std::uint64_t>(options->head_length);
    out->payload_length = payload_length;
    out->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
    out->replaced_expired_lock = replaced_expired_lock ? 1u : 0u;
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_publish_span_material_batch_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_span_publish_batch_options* options,
  ocl_pinlib_span_publish_batch_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_span_publish_batch_result(out);
  if (options && options->results) {
    for (std::size_t i = 0; i < options->results_count; ++i) {
      reset_span_publish_result(&options->results[i]);
    }
  }
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  const auto options_rc = validate_span_publish_batch_options(options, error);
  if (options_rc != OCL_PINLIB_STATUS_OK) return options_rc;
  if (out) {
    out->item_count = options->item_count;
  }
  if (options->item_count == 0) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  auto dbi_rc = require_cached_dbi(handle->pins_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->locks_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->head_available, kHeadDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->chnk_available, kChnkDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->rvrs_available, kRvrsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;

  struct PreparedSpanPublish {
    std::string object_storage;
    std::string source_object;
    std::string source_storage;
    std::vector<std::uint8_t> lock_value;
    std::vector<std::uint8_t> pin_value;
    std::uint64_t payload_length = 0;
  };
  std::vector<PreparedSpanPublish> prepared;
  prepared.reserve(options->item_count);
  for (std::size_t i = 0; i < options->item_count; ++i) {
    const ocl_pinlib_span_publish_options& item = options->items[i];
    PreparedSpanPublish material;
    material.object_storage =
      storage_key_from_canonical_bytes(item.object, item.object_length);
    material.source_object = std::string(
      reinterpret_cast<const char*>(item.source_object),
      item.source_object_length
    );
    material.source_storage = storage_key_from_canonical_string(material.source_object);
    if (material.object_storage == material.source_storage) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span material cannot source itself");
    }
    material.payload_length = span_publish_payload_length(&item);
    auto rc = build_lock_value_from(
      item.lock_id,
      item.lock_id_length,
      item.now_ms,
      item.lock_expires_at_ms,
      &material.lock_value,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    const auto pin_body = encode_span_pin_body(
      material.source_object,
      item.source_offset,
      item.source_length
    );
    rc = build_pin_value_from_facts(
      item.pin_created_at_ms,
      item.pin_updated_at_ms,
      item.pin_expires_at_ms,
      static_cast<std::uint64_t>(item.head_length),
      material.payload_length,
      0,
      OCL_PINLIB_AGGREGATION_SPAN,
      &pin_body,
      &material.pin_value,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    prepared.push_back(std::move(material));
  }

  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(batch-span-publish)", lmdb_rc);

  for (std::size_t i = 0; i < options->item_count; ++i) {
    const ocl_pinlib_span_publish_options& item = options->items[i];
    const PreparedSpanPublish& material = prepared[i];
    ocl_pinlib_span_publish_result_v1* item_result =
      options->results ? &options->results[i] : nullptr;
    MDB_val object_key = key_from_string(material.object_storage);
    MDB_val source_key = key_from_string(material.source_storage);
    const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
    MDB_val lock_key = key_from_vector(lock_key_storage);
    const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
    MDB_val head_key = key_from_vector(head_key_storage);
    const bool overwrite = write_overwrite_requested(item.flags);

    if (!overwrite) {
      auto rc = ensure_pin_absent(txn.txn, handle->pins, object_key, error);
      if (rc != OCL_PINLIB_STATUS_OK) {
        if (rc != OCL_PINLIB_STATUS_ALREADY_EXISTS) return rc;
        bool matches = false;
        const auto match_rc = existing_dependency_publish_matches(
          txn.txn,
          handle->pins,
          handle->head,
          handle->rvrs,
          object_key,
          material.object_storage,
          material.pin_value,
          item.head,
          item.head_length,
          material.source_storage,
          &matches,
          error
        );
        if (match_rc != OCL_PINLIB_STATUS_OK) return match_rc;
        if (!matches) {
          return set_error(error, OCL_PINLIB_STATUS_ALREADY_EXISTS, "pin object already exists with different span material facts");
        }
        if (item_result) {
          item_result->byte_length = static_cast<std::uint64_t>(item.head_length) + material.payload_length;
          item_result->header_length = static_cast<std::uint64_t>(item.head_length);
          item_result->payload_length = material.payload_length;
          item_result->pin_value_length = static_cast<std::uint64_t>(material.pin_value.size());
          item_result->replaced_expired_lock = 0;
        }
        if (out) {
          ++out->existing_count;
          out->byte_length += static_cast<std::uint64_t>(item.head_length) + material.payload_length;
          out->header_length += static_cast<std::uint64_t>(item.head_length);
          out->payload_length += material.payload_length;
          out->pin_value_length += static_cast<std::uint64_t>(material.pin_value.size());
        }
        clear_error(error);
        continue;
      }
    }

    bool existing_lock_found = false;
    ocl_pinlib_lock_v1 existing_lock{};
    auto rc = read_lock_for_key(
      txn.txn,
      handle->locks,
      object_key,
      item.now_ms,
      &existing_lock_found,
      &existing_lock,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (existing_lock_found && !existing_lock.is_expired) {
      return set_error(error, OCL_PINLIB_STATUS_LOCKED, "active object lock already exists");
    }
    const bool replaced_expired_lock = existing_lock_found && existing_lock.is_expired;

    MDB_val source_pin_value{};
    MDB_val source_lookup = source_key;
    lmdb_rc = mdb_get(txn.txn, handle->pins, &source_lookup, &source_pin_value);
    if (lmdb_rc == MDB_NOTFOUND) {
      return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "span source pin is missing");
    }
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(source pin)", lmdb_rc);
    ocl_pinlib_pin_prefix_v1 source_prefix{};
    rc = ocl_pinlib_decode_pin_prefix_v1(
      static_cast<const std::uint8_t*>(source_pin_value.mv_data),
      source_pin_value.mv_size,
      &source_prefix,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (source_prefix.state != OCL_PINLIB_PIN_AVAILABLE) {
      return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "span source pin is not available");
    }
    if (item.now_ms != 0 && source_prefix.expires_at_ms != 0 && source_prefix.expires_at_ms <= item.now_ms) {
      return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "span source pin is expired");
    }
    if (!ocl_pinlib_pin_is_contiguous(&source_prefix) && !ocl_pinlib_pin_is_absent(&source_prefix)) {
      return set_error(error, OCL_PINLIB_STATUS_UNSUPPORTED, "span source material must be contiguous or absent");
    }
    if (item.source_offset > source_prefix.payload_length ||
        item.source_length > source_prefix.payload_length - item.source_offset) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "span is outside source payload");
    }

    if (overwrite) {
      rc = delete_existing_material_for_overwrite(
        txn.txn,
        handle,
        material.object_storage,
        object_key,
        item.now_ms,
        OCL_PINLIB_AGGREGATION_SPAN,
        material.payload_length,
        error
      );
      if (rc != OCL_PINLIB_STATUS_OK) return rc;
    }

    MDB_val lock_data = val_from_bytes(material.lock_value.data(), material.lock_value.size());
    lmdb_rc = mdb_put(txn.txn, handle->locks, &lock_key, &lock_data, 0);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins/lock)", lmdb_rc);

    MDB_val head_data = val_from_bytes(item.head, item.head_length);
    lmdb_rc = mdb_put(txn.txn, handle->head, &head_key, &head_data, 0);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(head)", lmdb_rc);

    rc = put_reverse_dependency(txn.txn, handle->rvrs, material.source_storage, material.object_storage, error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;

    MDB_val pin_data = val_from_bytes(material.pin_value.data(), material.pin_value.size());
    lmdb_rc = mdb_put(txn.txn, handle->pins, &object_key, &pin_data, MDB_NOOVERWRITE);
    if (lmdb_rc == MDB_KEYEXIST) {
      return set_error(error, OCL_PINLIB_STATUS_ALREADY_EXISTS, "pin object already exists during span publication");
    }
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins)", lmdb_rc);

    lmdb_rc = mdb_del(txn.txn, handle->locks, &lock_key, nullptr);
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_del(pins/lock)", lmdb_rc);

    if (item_result) {
      item_result->byte_length = static_cast<std::uint64_t>(item.head_length) + material.payload_length;
      item_result->header_length = static_cast<std::uint64_t>(item.head_length);
      item_result->payload_length = material.payload_length;
      item_result->pin_value_length = static_cast<std::uint64_t>(material.pin_value.size());
      item_result->replaced_expired_lock = replaced_expired_lock ? 1u : 0u;
    }
    if (out) {
      ++out->published_count;
      out->byte_length += static_cast<std::uint64_t>(item.head_length) + material.payload_length;
      out->header_length += static_cast<std::uint64_t>(item.head_length);
      out->payload_length += material.payload_length;
      out->pin_value_length += static_cast<std::uint64_t>(material.pin_value.size());
      if (replaced_expired_lock) ++out->replaced_expired_lock_count;
    }
  }

  const auto commit_rc = commit_txn(&txn, "mdb_txn_commit(batch-span-publish)", error);
  if (commit_rc != OCL_PINLIB_STATUS_OK) return commit_rc;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_publish_linked_material_v1(
  ocl_pinlib_env* env,
  const ocl_pinlib_linked_publish_options* options,
  ocl_pinlib_linked_publish_result_v1* out,
  ocl_pinlib_error* error
) {
  reset_linked_publish_result(out);
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }

  EnvHandle* handle = reinterpret_cast<EnvHandle*>(env);
  if (!handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  const auto options_rc = validate_linked_publish_options(options, error);
  if (options_rc != OCL_PINLIB_STATUS_OK) return options_rc;
  auto dbi_rc = require_cached_dbi(handle->pins_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->locks_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->head_available, kHeadDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(handle->rvrs_available, kRvrsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;

  const std::string object_storage =
    storage_key_from_canonical_bytes(options->object, options->object_length);
  const std::string source_object(
    reinterpret_cast<const char*>(options->source_object),
    options->source_object_length
  );
  const std::string source_storage = storage_key_from_canonical_string(source_object);
  if (object_storage == source_storage) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked material cannot source itself");
  }

  const MDB_val object_key = key_from_string(object_storage);
  const MDB_val source_key = key_from_string(source_storage);
  const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val lock_key = key_from_vector(lock_key_storage);
  const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val head_key = key_from_vector(head_key_storage);
  bool replaced_expired_lock = false;
  const bool overwrite = write_overwrite_requested(options->flags);

  std::vector<std::uint8_t> lock_value;
  auto rc = build_lock_value_from(
    options->lock_id,
    options->lock_id_length,
    options->now_ms,
    options->lock_expires_at_ms,
    &lock_value,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(handle->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(linked-publish)", lmdb_rc);

  bool existing_lock_found = false;
  ocl_pinlib_lock_v1 existing_lock{};
  rc = read_lock_for_key(
    txn.txn,
    handle->locks,
    object_key,
    options->now_ms,
    &existing_lock_found,
    &existing_lock,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (existing_lock_found && !existing_lock.is_expired) {
    return set_error(error, OCL_PINLIB_STATUS_LOCKED, "active object lock already exists");
  }
  replaced_expired_lock = existing_lock_found && existing_lock.is_expired;

  MDB_val source_pin_value{};
  MDB_val source_lookup = source_key;
  lmdb_rc = mdb_get(txn.txn, handle->pins, &source_lookup, &source_pin_value);
  if (lmdb_rc == MDB_NOTFOUND) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "linked source pin is missing");
  }
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(linked source pin)", lmdb_rc);
  ocl_pinlib_pin_prefix_v1 source_prefix{};
  rc = ocl_pinlib_decode_pin_prefix_v1(
    static_cast<const std::uint8_t*>(source_pin_value.mv_data),
    source_pin_value.mv_size,
    &source_prefix,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (source_prefix.state != OCL_PINLIB_PIN_AVAILABLE) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "linked source pin is not available");
  }
  if (options->now_ms != 0 && source_prefix.expires_at_ms != 0 && source_prefix.expires_at_ms <= options->now_ms) {
    return set_error(error, OCL_PINLIB_STATUS_NOT_FOUND, "linked source pin is expired");
  }
  if (ocl_pinlib_pin_is_linked(&source_prefix)) {
    return set_error(error, OCL_PINLIB_STATUS_UNSUPPORTED, "linked source material must not be linked");
  }
  if (ocl_pinlib_pin_is_span(&source_prefix)) {
    Aggregation source_aggregation{};
    rc = decode_pin_aggregation(source_prefix, source_pin_value, &source_aggregation, error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
    if (storage_key_from_canonical_string(source_aggregation.source_object) == object_storage) {
      return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "linked source span would create a dependency cycle");
    }
  }

  const auto pin_body = encode_linked_pin_body(source_object);
  std::vector<std::uint8_t> pin_value;
  rc = build_pin_value_from_facts(
    options->pin_created_at_ms,
    options->pin_updated_at_ms,
    options->pin_expires_at_ms,
    static_cast<std::uint64_t>(options->head_length),
    source_prefix.payload_length,
    0,
    OCL_PINLIB_AGGREGATION_LINKED,
    &pin_body,
    &pin_value,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  if (!overwrite) {
    rc = ensure_pin_absent(txn.txn, handle->pins, object_key, error);
    if (rc != OCL_PINLIB_STATUS_OK) {
      if (rc != OCL_PINLIB_STATUS_ALREADY_EXISTS) return rc;
      bool matches = false;
      const auto match_rc = existing_dependency_publish_matches(
        txn.txn,
        handle->pins,
        handle->head,
        handle->rvrs,
        object_key,
        object_storage,
        pin_value,
        options->head,
        options->head_length,
        source_storage,
        &matches,
        error
      );
      if (match_rc != OCL_PINLIB_STATUS_OK) return match_rc;
      if (!matches) {
        return set_error(error, OCL_PINLIB_STATUS_ALREADY_EXISTS, "pin object already exists with different linked material facts");
      }
      if (out) {
        out->byte_length = static_cast<std::uint64_t>(options->head_length) + source_prefix.payload_length;
        out->header_length = static_cast<std::uint64_t>(options->head_length);
        out->payload_length = source_prefix.payload_length;
        out->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
        out->replaced_expired_lock = 0;
      }
      clear_error(error);
      return OCL_PINLIB_STATUS_OK;
    }
  }

  if (overwrite) {
    rc = delete_existing_material_for_overwrite(
      txn.txn,
      handle,
      object_storage,
      object_key,
      options->now_ms,
      OCL_PINLIB_AGGREGATION_LINKED,
      source_prefix.payload_length,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
  }

  MDB_val lock_data = val_from_bytes(lock_value.data(), lock_value.size());
  lmdb_rc = mdb_put(txn.txn, handle->locks, &lock_key, &lock_data, 0);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins/lock)", lmdb_rc);

  MDB_val head_data = val_from_bytes(options->head, options->head_length);
  lmdb_rc = mdb_put(txn.txn, handle->head, &head_key, &head_data, 0);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(head)", lmdb_rc);

  rc = put_reverse_dependency(txn.txn, handle->rvrs, source_storage, object_storage, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  MDB_val pin_data = val_from_bytes(pin_value.data(), pin_value.size());
  lmdb_rc = mdb_put(txn.txn, handle->pins, const_cast<MDB_val*>(&object_key), &pin_data, MDB_NOOVERWRITE);
  if (lmdb_rc == MDB_KEYEXIST) {
    return set_error(error, OCL_PINLIB_STATUS_ALREADY_EXISTS, "pin object already exists during linked publication");
  }
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins)", lmdb_rc);

  lmdb_rc = mdb_del(txn.txn, handle->locks, &lock_key, nullptr);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_del(pins/lock)", lmdb_rc);

  rc = commit_txn(&txn, "mdb_txn_commit(linked-publish)", error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  if (out) {
    out->byte_length = static_cast<std::uint64_t>(options->head_length) + source_prefix.payload_length;
    out->header_length = static_cast<std::uint64_t>(options->head_length);
    out->payload_length = source_prefix.payload_length;
    out->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
    out->replaced_expired_lock = replaced_expired_lock ? 1u : 0u;
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_material_write_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_material_write_begin_options* options,
  ocl_pinlib_material_write** out,
  ocl_pinlib_material_write_begin_result_v1* result,
  ocl_pinlib_error* error
) {
  reset_material_write_begin_result(result);
  if (!out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "material write out handle is required");
  }
  *out = nullptr;
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }

  auto rc = validate_material_write_begin_options(options, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  EnvHandle* env_handle = reinterpret_cast<EnvHandle*>(env);
  if (!env_handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  auto dbi_rc = require_cached_dbi(env_handle->pins_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(env_handle->locks_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(env_handle->head_available, kHeadDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(env_handle->chnk_available, kChnkDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;

  std::vector<std::uint8_t> lock_value;
  rc = build_lock_value_from(
    options->lock_id,
    options->lock_id_length,
    options->now_ms,
    options->lock_expires_at_ms,
    &lock_value,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  std::unique_ptr<MaterialWrite> write(new (std::nothrow) MaterialWrite());
  if (!write) {
    return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "failed to allocate material write handle");
  }
  write->env = env_handle->env;
  write->pins = env_handle->pins;
  write->locks = env_handle->locks;
  write->head = env_handle->head;
  write->chnk = env_handle->chnk;
  write->object = storage_key_from_canonical_bytes(options->object, options->object_length);
  write->lock_id.assign(options->lock_id, options->lock_id + options->lock_id_length);
  write->head_length = static_cast<std::uint64_t>(options->head_length);
  write->planned_payload_length = material_write_planned_payload_length(options);
  write->pin_created_at_ms = options->pin_created_at_ms;
  write->pin_updated_at_ms = options->pin_updated_at_ms;
  write->pin_expires_at_ms = options->pin_expires_at_ms;
  write->overwrite = write_overwrite_requested(options->flags);

  const MDB_val object_key = key_from_string(write->object);
  const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val lock_key = key_from_vector(lock_key_storage);
  const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val head_key = key_from_vector(head_key_storage);
  bool replaced_expired_lock = false;

  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(env_handle->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(material-write-begin)", lmdb_rc);

  if (write->overwrite) {
    rc = delete_existing_material_for_overwrite(
      txn.txn,
      env_handle,
      write->object,
      object_key,
      options->now_ms,
      OCL_PINLIB_AGGREGATION_CONTIGUOUS,
      write->planned_payload_length,
      error
    );
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
  } else {
    rc = ensure_pin_absent(txn.txn, env_handle->pins, object_key, error);
    if (rc != OCL_PINLIB_STATUS_OK) return rc;
  }

  bool existing_lock_found = false;
  ocl_pinlib_lock_v1 existing_lock{};
  rc = read_lock_for_key(
    txn.txn,
    env_handle->locks,
    object_key,
    options->now_ms,
    &existing_lock_found,
    &existing_lock,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (existing_lock_found && !existing_lock.is_expired) {
    return set_error(error, OCL_PINLIB_STATUS_LOCKED, "active object lock already exists");
  }
  replaced_expired_lock = existing_lock_found && existing_lock.is_expired;

  MDB_val lock_data = val_from_bytes(lock_value.data(), lock_value.size());
  lmdb_rc = mdb_put(txn.txn, env_handle->locks, &lock_key, &lock_data, 0);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins/lock)", lmdb_rc);

  MDB_val head_data = val_from_bytes(options->head, options->head_length);
  lmdb_rc = mdb_put(txn.txn, env_handle->head, &head_key, &head_data, 0);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(head)", lmdb_rc);

  rc = commit_txn(&txn, "mdb_txn_commit(material-write-begin)", error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  if (result) {
    result->header_length = write->head_length;
    result->chunk_size = OCL_PINLIB_CHUNK_SIZE;
    result->replaced_expired_lock = replaced_expired_lock ? 1u : 0u;
  }
  *out = reinterpret_cast<ocl_pinlib_material_write*>(write.release());
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_material_write_bytes(
  ocl_pinlib_material_write* write_handle,
  const ocl_pinlib_material_write_bytes_options* options,
  ocl_pinlib_material_write_bytes_result_v1* result,
  ocl_pinlib_error* error
) {
  reset_material_write_bytes_result(result);
  MaterialWrite* write = reinterpret_cast<MaterialWrite*>(write_handle);
  auto rc = validate_material_write_bytes_options(write, options, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  rc = append_material_write_chunked_bytes(
    write,
    options->bytes,
    options->bytes_length,
    options->now_ms,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  if (result) {
    result->bytes_written = options->bytes_length;
    result->payload_length = write->payload_length;
    result->is_contiguous = write->chunked ? 1u : 0u;
    result->chunk_count = write->chunk_count;
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_material_write_finish(
  ocl_pinlib_material_write* write_handle,
  const ocl_pinlib_material_write_finish_options* options,
  ocl_pinlib_material_write_finish_result_v1* result,
  ocl_pinlib_error* error
) {
  reset_material_write_finish_result(result);
  MaterialWrite* write = reinterpret_cast<MaterialWrite*>(write_handle);
  auto rc = validate_material_write_finish_options(write, options, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  return finish_material_write_chunked(write, options, result, error);
}

ocl_pinlib_status_code ocl_pinlib_material_write_abort(
  ocl_pinlib_material_write* write_handle,
  const ocl_pinlib_material_write_abort_options* options,
  ocl_pinlib_material_write_abort_result_v1* result,
  ocl_pinlib_error* error
) {
  reset_material_write_abort_result(result);
  MaterialWrite* write = reinterpret_cast<MaterialWrite*>(write_handle);
  auto rc = validate_material_write_abort_options(write, options, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (write->closed || !write->env) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  const MDB_val object_key = key_from_string(write->object);
  const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val lock_key = key_from_vector(lock_key_storage);
  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(write->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(material-write-abort)", lmdb_rc);

  MDB_val lookup = lock_key;
  MDB_val value{};
  lmdb_rc = mdb_get(txn.txn, write->locks, &lookup, &value);
  if (lmdb_rc == MDB_SUCCESS) {
    ocl_pinlib_lock_v1 lock{};
    ocl_pinlib_error decode_error{};
    const auto decode_rc = ocl_pinlib_decode_lock_v1(
      static_cast<const std::uint8_t*>(value.mv_data),
      value.mv_size,
      options->now_ms,
      &lock,
      &decode_error
    );
    ocl_pinlib_error_clear(&decode_error);
    if (decode_rc == OCL_PINLIB_STATUS_OK &&
        lock_id_matches(lock, write->lock_id.data(), write->lock_id.size())) {
      lmdb_rc = mdb_del(txn.txn, write->locks, &lock_key, nullptr);
      if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_del(pins/lock)", lmdb_rc);
      if (result) result->deleted_lock = 1;
    }
  } else if (lmdb_rc != MDB_NOTFOUND) {
    return set_lmdb_error(error, "mdb_get(pins/lock)", lmdb_rc);
  }

  rc = commit_txn(&txn, "mdb_txn_commit(material-write-abort)", error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  write->closed = true;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

void ocl_pinlib_material_write_close(ocl_pinlib_material_write* write) {
  if (!write) return;
  delete reinterpret_cast<MaterialWrite*>(write);
}

ocl_pinlib_status_code ocl_pinlib_chunked_write_begin(
  ocl_pinlib_env* env,
  const ocl_pinlib_chunked_write_begin_options* options,
  ocl_pinlib_chunked_write** out,
  ocl_pinlib_chunked_write_begin_result_v1* result,
  ocl_pinlib_error* error
) {
  reset_chunked_write_begin_result(result);
  if (!out) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "chunked write out handle is required");
  }
  *out = nullptr;
  if (!env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is required");
  }

  std::uint32_t chunk_count = 0;
  auto rc = validate_chunked_write_begin_options(options, &chunk_count, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  EnvHandle* env_handle = reinterpret_cast<EnvHandle*>(env);
  if (!env_handle->env) {
    return set_error(error, OCL_PINLIB_STATUS_INVALID_ARGUMENT, "env is closed");
  }
  auto dbi_rc = require_cached_dbi(env_handle->pins_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(env_handle->locks_available, kPinsDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(env_handle->head_available, kHeadDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;
  dbi_rc = require_cached_dbi(env_handle->chnk_available, kChnkDbi, error);
  if (dbi_rc != OCL_PINLIB_STATUS_OK) return dbi_rc;

  std::vector<std::uint8_t> lock_value;
  rc = build_lock_value_from(
    options->lock_id,
    options->lock_id_length,
    options->now_ms,
    options->lock_expires_at_ms,
    &lock_value,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  std::unique_ptr<ChunkedWrite> write(new (std::nothrow) ChunkedWrite());
  if (!write) {
    return set_error(error, OCL_PINLIB_STATUS_INTERNAL_ERROR, "failed to allocate chunked write handle");
  }
  write->env = env_handle->env;
  write->pins = env_handle->pins;
  write->locks = env_handle->locks;
  write->head = env_handle->head;
  write->chnk = env_handle->chnk;
  write->object = storage_key_from_canonical_bytes(options->object, options->object_length);
  write->lock_id.assign(options->lock_id, options->lock_id + options->lock_id_length);
  write->head_length = static_cast<std::uint64_t>(options->head_length);
  write->payload_length = options->payload_length;
  write->pin_created_at_ms = options->pin_created_at_ms;
  write->pin_updated_at_ms = options->pin_updated_at_ms;
  write->pin_expires_at_ms = options->pin_expires_at_ms;
  write->chunk_count = chunk_count;

  const MDB_val object_key = key_from_string(write->object);
  const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val lock_key = key_from_vector(lock_key_storage);
  const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val head_key = key_from_vector(head_key_storage);
  bool replaced_expired_lock = false;

  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(env_handle->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(chunked-begin)", lmdb_rc);

  rc = ensure_pin_absent(txn.txn, env_handle->pins, object_key, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  bool existing_lock_found = false;
  ocl_pinlib_lock_v1 existing_lock{};
  rc = read_lock_for_key(
    txn.txn,
    env_handle->locks,
    object_key,
    options->now_ms,
    &existing_lock_found,
    &existing_lock,
    error
  );
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (existing_lock_found && !existing_lock.is_expired) {
    return set_error(error, OCL_PINLIB_STATUS_LOCKED, "active object lock already exists");
  }
  replaced_expired_lock = existing_lock_found && existing_lock.is_expired;

  MDB_val lock_data = val_from_bytes(lock_value.data(), lock_value.size());
  lmdb_rc = mdb_put(txn.txn, env_handle->locks, &lock_key, &lock_data, 0);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins/lock)", lmdb_rc);

  MDB_val head_data = val_from_bytes(options->head, options->head_length);
  lmdb_rc = mdb_put(txn.txn, env_handle->head, &head_key, &head_data, 0);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(head)", lmdb_rc);

  rc = commit_txn(&txn, "mdb_txn_commit(chunked-begin)", error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  if (result) {
    result->byte_length = write->head_length + write->payload_length;
    result->header_length = write->head_length;
    result->payload_length = write->payload_length;
    result->chunk_count = write->chunk_count;
    result->replaced_expired_lock = replaced_expired_lock ? 1u : 0u;
  }
  *out = reinterpret_cast<ocl_pinlib_chunked_write*>(write.release());
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_chunked_write_chunk(
  ocl_pinlib_chunked_write* write_handle,
  const ocl_pinlib_chunked_write_chunk_options* options,
  ocl_pinlib_chunked_write_chunk_result_v1* result,
  ocl_pinlib_error* error
) {
  reset_chunked_write_chunk_result(result);
  ChunkedWrite* write = reinterpret_cast<ChunkedWrite*>(write_handle);
  auto rc = validate_chunked_write_chunk_options(write, options, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  const MDB_val object_key = key_from_string(write->object);
  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(write->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(chunked-chunk)", lmdb_rc);

  rc = verify_owned_lock(txn.txn, write->locks, object_key, options->now_ms, write->lock_id, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  rc = ensure_pin_absent(txn.txn, write->pins, object_key, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  const std::string key_text = chunk_key(write->object, options->chunk_number);
  MDB_val chunk_key_value = key_from_string(key_text);
  MDB_val chunk_data = val_from_bytes(options->chunk, options->chunk_length);
  lmdb_rc = mdb_put(txn.txn, write->chnk, &chunk_key_value, &chunk_data, 0);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(chnk)", lmdb_rc);

  rc = commit_txn(&txn, "mdb_txn_commit(chunked-chunk)", error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  if (result) {
    result->chunk_number = options->chunk_number;
    result->chunk_length = static_cast<std::uint64_t>(options->chunk_length);
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_chunked_write_finish(
  ocl_pinlib_chunked_write* write_handle,
  const ocl_pinlib_chunked_write_finish_options* options,
  ocl_pinlib_chunked_write_finish_result_v1* result,
  ocl_pinlib_error* error
) {
  reset_chunked_write_finish_result(result);
  ChunkedWrite* write = reinterpret_cast<ChunkedWrite*>(write_handle);
  auto rc = validate_chunked_write_finish_options(write, options, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  std::vector<std::uint8_t> pin_value;
  rc = build_chunked_pin_value(*write, &pin_value, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  const MDB_val object_key = key_from_string(write->object);
  const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val lock_key = key_from_vector(lock_key_storage);
  const auto head_key_storage = head_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val head_key = key_from_vector(head_key_storage);
  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(write->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(chunked-finish)", lmdb_rc);

  rc = verify_owned_lock(txn.txn, write->locks, object_key, options->now_ms, write->lock_id, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  rc = ensure_pin_absent(txn.txn, write->pins, object_key, error);
  if (rc != OCL_PINLIB_STATUS_OK) {
    if (rc != OCL_PINLIB_STATUS_ALREADY_EXISTS) return rc;
    const int del_rc = mdb_del(txn.txn, write->locks, &lock_key, nullptr);
    if (del_rc != MDB_SUCCESS && del_rc != MDB_NOTFOUND) {
      return set_lmdb_error(error, "mdb_del(pins/lock)", del_rc);
    }
    const auto cleanup_rc = commit_txn(&txn, "mdb_txn_commit(chunked-finish-cleanup)", error);
    if (cleanup_rc != OCL_PINLIB_STATUS_OK) return cleanup_rc;
    write->closed = true;
    return set_error(error, OCL_PINLIB_STATUS_ALREADY_EXISTS, "pin object already exists");
  }

  MDB_val head_value{};
  lmdb_rc = mdb_get(txn.txn, write->head, &head_key, &head_value);
  if (lmdb_rc == MDB_NOTFOUND) {
    return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "chunked write head is missing");
  }
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(head)", lmdb_rc);
  if (static_cast<std::uint64_t>(head_value.mv_size) != write->head_length) {
    return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "chunked write head length does not match");
  }

  for (std::uint32_t index = 0; index < write->chunk_count; index += 1) {
    const std::string key_text = chunk_key(write->object, index);
    MDB_val chunk_key_value = key_from_string(key_text);
    MDB_val chunk_value{};
    lmdb_rc = mdb_get(txn.txn, write->chnk, &chunk_key_value, &chunk_value);
    if (lmdb_rc == MDB_NOTFOUND) {
      return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "chunked write chunk is missing");
    }
    if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_get(chnk)", lmdb_rc);
    const std::uint64_t expected_length =
      expected_chunk_length(write->payload_length, write->chunk_count, index);
    if (static_cast<std::uint64_t>(chunk_value.mv_size) != expected_length) {
      return set_error(error, OCL_PINLIB_STATUS_INCOMPLETE, "chunked write chunk length does not match");
    }
  }

  MDB_val pin_data = val_from_bytes(pin_value.data(), pin_value.size());
  lmdb_rc = mdb_put(txn.txn, write->pins, const_cast<MDB_val*>(&object_key), &pin_data, MDB_NOOVERWRITE);
  if (lmdb_rc == MDB_KEYEXIST) {
    return set_error(error, OCL_PINLIB_STATUS_ALREADY_EXISTS, "pin object already exists");
  }
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_put(pins)", lmdb_rc);

  lmdb_rc = mdb_del(txn.txn, write->locks, &lock_key, nullptr);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_del(pins/lock)", lmdb_rc);

  rc = commit_txn(&txn, "mdb_txn_commit(chunked-finish)", error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;

  write->closed = true;
  if (result) {
    result->byte_length = write->head_length + write->payload_length;
    result->header_length = write->head_length;
    result->payload_length = write->payload_length;
    result->chunk_count = write->chunk_count;
    result->pin_value_length = static_cast<std::uint64_t>(pin_value.size());
  }
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

ocl_pinlib_status_code ocl_pinlib_chunked_write_abort(
  ocl_pinlib_chunked_write* write_handle,
  const ocl_pinlib_chunked_write_abort_options* options,
  ocl_pinlib_chunked_write_abort_result_v1* result,
  ocl_pinlib_error* error
) {
  reset_chunked_write_abort_result(result);
  ChunkedWrite* write = reinterpret_cast<ChunkedWrite*>(write_handle);
  auto rc = validate_chunked_write_abort_options(write, options, error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  if (write->closed || !write->env) {
    clear_error(error);
    return OCL_PINLIB_STATUS_OK;
  }

  const MDB_val object_key = key_from_string(write->object);
  const auto lock_key_storage = lock_key_bytes(object_key.mv_data, object_key.mv_size);
  MDB_val lock_key = key_from_vector(lock_key_storage);
  TxnGuard txn;
  int lmdb_rc = mdb_txn_begin(write->env, nullptr, 0, &txn.txn);
  if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_txn_begin(chunked-abort)", lmdb_rc);

  MDB_val lookup = lock_key;
  MDB_val value{};
  lmdb_rc = mdb_get(txn.txn, write->locks, &lookup, &value);
  if (lmdb_rc == MDB_SUCCESS) {
    ocl_pinlib_lock_v1 lock{};
    ocl_pinlib_error decode_error{};
    const auto decode_rc = ocl_pinlib_decode_lock_v1(
      static_cast<const std::uint8_t*>(value.mv_data),
      value.mv_size,
      options->now_ms,
      &lock,
      &decode_error
    );
    ocl_pinlib_error_clear(&decode_error);
    if (decode_rc == OCL_PINLIB_STATUS_OK &&
        lock_id_matches(lock, write->lock_id.data(), write->lock_id.size())) {
      lmdb_rc = mdb_del(txn.txn, write->locks, &lock_key, nullptr);
      if (lmdb_rc != MDB_SUCCESS) return set_lmdb_error(error, "mdb_del(pins/lock)", lmdb_rc);
      if (result) result->deleted_lock = 1;
    }
  } else if (lmdb_rc != MDB_NOTFOUND) {
    return set_lmdb_error(error, "mdb_get(pins/lock)", lmdb_rc);
  }

  rc = commit_txn(&txn, "mdb_txn_commit(chunked-abort)", error);
  if (rc != OCL_PINLIB_STATUS_OK) return rc;
  write->closed = true;
  clear_error(error);
  return OCL_PINLIB_STATUS_OK;
}

void ocl_pinlib_chunked_write_close(ocl_pinlib_chunked_write* write) {
  if (!write) return;
  delete reinterpret_cast<ChunkedWrite*>(write);
}

} // extern "C"
