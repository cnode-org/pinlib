#include "ocl/pinlib/pinlib.h"

#include "sqlite3ext.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

SQLITE_EXTENSION_INIT1

namespace {

enum Column {
  ColumnObject = 0,
  ColumnScope,
  ColumnSubject,
  ColumnSubjectPrefix,
  ColumnPayload,
  ColumnTerms,
  ColumnKeyPart1,
  ColumnKeyPart2,
  ColumnKeyPart3,
  ColumnKeyPart4,
  ColumnKeyPart5,
  ColumnKeyPart6,
  ColumnPinHeaderVersion,
  ColumnPinState,
  ColumnPinStateName,
  ColumnPinFlags,
  ColumnPinFlagsHex,
  ColumnPinAggregation,
  ColumnPinAggregationName,
  ColumnIsContiguous,
  ColumnIsSpan,
  ColumnIsLinked,
  ColumnSourceObject,
  ColumnSourceOffset,
  ColumnSourceLength,
  ColumnIsAbsent,
  ColumnCreatedAtMs,
  ColumnUpdatedAtMs,
  ColumnExpiresAtMs,
  ColumnByteLength,
  ColumnHeaderLength,
  ColumnPayloadLength,
  ColumnChunkCount,
  ColumnPinBodyOffset,
  ColumnPinBodyLength,
  ColumnMaterialStatus,
  ColumnMaterialStatusName,
  ColumnMaterialReason,
  ColumnMaterialReasonName,
  ColumnIsExpired,
  ColumnHeadLength,
  ColumnPayloadBytesPresent,
  ColumnCheckedChunkCount,
  ColumnProblemChunkNumber,
  ColumnLmdbPath,
  ColumnNowMs,
  ColumnObjectPrefix
};

constexpr int kIdxPath = 1 << 0;
constexpr int kIdxNowMs = 1 << 1;
constexpr int kIdxObject = 1 << 2;
constexpr int kIdxObjectPrefix = 1 << 3;
constexpr int kIdxScope = 1 << 4;
constexpr int kIdxSubject = 1 << 5;
constexpr int kIdxSubjectPrefix = 1 << 6;
constexpr int kIdxPayload = 1 << 7;
constexpr int kIdxTerms = 1 << 8;

struct MaterialVtab : sqlite3_vtab {
  std::string default_path;
  std::string env_path;
  ocl_pinlib_env* env = nullptr;

  ~MaterialVtab() {
    if (env) ocl_pinlib_env_close(env);
  }
};

struct MaterialCursor : sqlite3_vtab_cursor {
  ocl_pinlib_material_scan* scan = nullptr;
  ocl_pinlib_material_inspect_v1 material{};
  std::string object;
  std::string lmdb_path;
  std::string object_prefix;
  std::string exact_object;
  std::string source_object;
  std::uint64_t now_ms = 0;
  sqlite3_int64 rowid = 0;
  bool eof = true;
};

std::string pinlib_error_message(ocl_pinlib_error& error) {
  return error.message ? std::string(error.message) : std::string("Pinlib error");
}

int set_vtab_error(sqlite3_vtab* vtab, const std::string& message) {
  if (vtab) {
    sqlite3_free(vtab->zErrMsg);
    vtab->zErrMsg = sqlite3_mprintf("%s", message.c_str());
  }
  return SQLITE_ERROR;
}

std::string sqlite_value_text(sqlite3_value* value) {
  if (!value || sqlite3_value_type(value) == SQLITE_NULL) return {};
  const unsigned char* text = sqlite3_value_text(value);
  if (!text) return {};
  return std::string(reinterpret_cast<const char*>(text));
}

std::string unquote_module_arg(const char* raw) {
  if (!raw) return {};
  std::string text(raw);
  if (text.size() < 2 || text.front() != '\'' || text.back() != '\'') return text;
  std::string out;
  for (std::size_t index = 1; index + 1 < text.size(); index += 1) {
    if (text[index] == '\'' && index + 2 < text.size() && text[index + 1] == '\'') {
      out.push_back('\'');
      index += 1;
    } else {
      out.push_back(text[index]);
    }
  }
  return out;
}

std::vector<std::string> split_object_key(const std::string& object) {
  std::vector<std::string> parts;
  std::size_t start = 0;
  while (start <= object.size()) {
    const std::size_t next = object.find(':', start);
    if (next == std::string::npos) {
      parts.push_back(object.substr(start));
      break;
    }
    parts.push_back(object.substr(start, next - start));
    start = next + 1;
  }
  return parts;
}

std::string join_terms(const std::vector<std::string>& parts) {
  if (parts.size() <= 3) return {};
  std::string out = parts[3];
  for (std::size_t index = 4; index < parts.size(); index += 1) {
    out.push_back(':');
    out += parts[index];
  }
  return out;
}

std::string subject_prefix(const std::vector<std::string>& parts) {
  if (parts.size() <= 1) return {};
  const std::string& subject = parts[1];
  const std::size_t dash = subject.find('-');
  if (dash == std::string::npos || dash == 0) return {};
  return subject.substr(0, dash);
}

const char* pin_state_name(std::uint32_t state) {
  switch (state) {
    case OCL_PINLIB_PIN_AVAILABLE: return "available";
    case OCL_PINLIB_PIN_EVICTING: return "evicting";
    case OCL_PINLIB_PIN_RELEASED: return "released";
    case OCL_PINLIB_PIN_CORRUPT: return "corrupt";
    default: return "unknown";
  }
}

const char* material_status_name(std::uint32_t status) {
  switch (status) {
    case OCL_PINLIB_MATERIAL_MISSING: return "missing";
    case OCL_PINLIB_MATERIAL_COMPLETE: return "complete";
    case OCL_PINLIB_MATERIAL_INCOMPLETE: return "incomplete";
    case OCL_PINLIB_MATERIAL_CORRUPT: return "corrupt";
    case OCL_PINLIB_MATERIAL_UNVALIDATED: return "unvalidated";
    default: return "unknown";
  }
}

const char* material_reason_name(std::uint32_t reason) {
  switch (reason) {
    case OCL_PINLIB_MATERIAL_REASON_NONE: return "none";
    case OCL_PINLIB_MATERIAL_REASON_MISSING_PIN: return "missing_pin";
    case OCL_PINLIB_MATERIAL_REASON_INVALID_PIN: return "invalid_pin";
    case OCL_PINLIB_MATERIAL_REASON_PIN_STATE_CORRUPT: return "pin_state_corrupt";
    case OCL_PINLIB_MATERIAL_REASON_MISSING_HEAD: return "missing_head";
    case OCL_PINLIB_MATERIAL_REASON_HEAD_LENGTH_MISMATCH: return "head_length_mismatch";
    case OCL_PINLIB_MATERIAL_REASON_MISSING_PAYLOAD: return "missing_payload";
    case OCL_PINLIB_MATERIAL_REASON_PAYLOAD_LENGTH_MISMATCH: return "payload_length_mismatch";
    case OCL_PINLIB_MATERIAL_REASON_MISSING_CHUNK: return "missing_chunk";
    case OCL_PINLIB_MATERIAL_REASON_CHUNK_LENGTH_MISMATCH: return "chunk_length_mismatch";
    case OCL_PINLIB_MATERIAL_REASON_MISSING_SOURCE: return "missing_source";
    case OCL_PINLIB_MATERIAL_REASON_INVALID_SOURCE: return "invalid_source";
    case OCL_PINLIB_MATERIAL_REASON_SPAN_OUT_OF_BOUNDS: return "span_out_of_bounds";
    case OCL_PINLIB_MATERIAL_REASON_SOURCE_ABSENT: return "source_absent";
    default: return "unknown";
  }
}

const char* aggregation_name(std::uint32_t aggregation) {
  switch (aggregation) {
    case OCL_PINLIB_AGGREGATION_ABSENT: return "absent";
    case OCL_PINLIB_AGGREGATION_CONTIGUOUS: return "contiguous";
    case OCL_PINLIB_AGGREGATION_SPAN: return "span";
    case OCL_PINLIB_AGGREGATION_LINKED: return "linked";
    default: return "unknown";
  }
}

std::string flags_hex(std::uint16_t flags) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(4);
  for (int shift = 12; shift >= 0; shift -= 4) {
    out.push_back(kHex[(flags >> shift) & 0x0f]);
  }
  return out;
}

void close_cursor_resources(MaterialCursor* cursor) {
  if (!cursor) return;
  if (cursor->scan) ocl_pinlib_material_scan_close(cursor->scan);
  cursor->scan = nullptr;
  cursor->object.clear();
  cursor->object_prefix.clear();
  cursor->exact_object.clear();
  cursor->source_object.clear();
  cursor->eof = true;
}

int fetch_next_scan_row(MaterialCursor* cursor, sqlite3_vtab* vtab) {
  while (true) {
    ocl_pinlib_error error{};
    ocl_pinlib_material_scan_item_v1 item{};
    const auto rc = ocl_pinlib_material_scan_next(cursor->scan, &item, &error);
    if (rc == OCL_PINLIB_STATUS_DONE) {
      ocl_pinlib_error_clear(&error);
      cursor->eof = true;
      return SQLITE_OK;
    }
    if (rc != OCL_PINLIB_STATUS_OK) {
      const std::string message = pinlib_error_message(error);
      ocl_pinlib_error_clear(&error);
      return set_vtab_error(vtab, message);
    }
    cursor->object.assign(reinterpret_cast<const char*>(item.object), item.object_length);
    if (!cursor->exact_object.empty() && cursor->object != cursor->exact_object) continue;
    if (item.source_object_length == 0) {
      cursor->source_object.clear();
    } else {
      cursor->source_object.assign(
        reinterpret_cast<const char*>(item.source_object),
        item.source_object_length
      );
    }
    cursor->material = item.material;
    cursor->eof = false;
    return SQLITE_OK;
  }
}

int ensure_pinlib_env(MaterialVtab* table, sqlite3_vtab* vtab, const std::string& path) {
  if (path.empty()) {
    return set_vtab_error(vtab, "ocl_pinlib_material requires lmdb_path");
  }
  if (table->env) {
    if (table->env_path != path) {
      return set_vtab_error(vtab, "ocl_pinlib_material lmdb_path cannot change after Pinlib env is open");
    }
    return SQLITE_OK;
  }

  ocl_pinlib_env_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(ocl_pinlib_env_options);
  options.path = path.c_str();
  options.flags = OCL_PINLIB_ENV_READONLY;

  ocl_pinlib_env* env = nullptr;
  ocl_pinlib_error error{};
  const auto rc = ocl_pinlib_env_open(&options, &env, &error);
  if (rc != OCL_PINLIB_STATUS_OK) {
    const std::string message = pinlib_error_message(error);
    ocl_pinlib_error_clear(&error);
    return set_vtab_error(vtab, message);
  }
  table->env = env;
  table->env_path = path;
  return SQLITE_OK;
}

int material_connect(
  sqlite3* db,
  void*,
  int argc,
  const char* const* argv,
  sqlite3_vtab** out,
  char** error
) {
  static constexpr const char* kSchema =
    "CREATE TABLE x("
    "object TEXT,"
    "scope TEXT,"
    "subject TEXT,"
    "subject_prefix TEXT,"
    "payload TEXT,"
    "terms TEXT,"
    "key_part_1 TEXT,"
    "key_part_2 TEXT,"
    "key_part_3 TEXT,"
    "key_part_4 TEXT,"
    "key_part_5 TEXT,"
    "key_part_6 TEXT,"
    "pin_header_version INTEGER,"
    "pin_state INTEGER,"
    "pin_state_name TEXT,"
    "pin_flags BLOB,"
    "pin_flags_hex TEXT,"
    "pin_aggregation INTEGER,"
    "pin_aggregation_name TEXT,"
    "is_contiguous INTEGER,"
    "is_span INTEGER,"
    "is_linked INTEGER,"
    "source_object TEXT,"
    "source_offset INTEGER,"
    "source_length INTEGER,"
    "is_absent INTEGER,"
    "created_at_ms INTEGER,"
    "updated_at_ms INTEGER,"
    "expires_at_ms INTEGER,"
    "byte_length INTEGER,"
    "header_length INTEGER,"
    "payload_length INTEGER,"
    "chunk_count INTEGER,"
    "pin_body_offset INTEGER,"
    "pin_body_length INTEGER,"
    "material_status INTEGER,"
    "material_status_name TEXT,"
    "material_reason INTEGER,"
    "material_reason_name TEXT,"
    "is_expired INTEGER,"
    "head_length INTEGER,"
    "payload_bytes_present INTEGER,"
    "checked_chunk_count INTEGER,"
    "problem_chunk_number INTEGER,"
    "lmdb_path TEXT HIDDEN,"
    "now_ms INTEGER HIDDEN,"
    "object_prefix TEXT HIDDEN"
    ")";

  const int rc = sqlite3_declare_vtab(db, kSchema);
  if (rc != SQLITE_OK) return rc;
  std::unique_ptr<MaterialVtab> vtab(new MaterialVtab());
  if (argc > 3) {
    vtab->default_path = unquote_module_arg(argv[3]);
  }
  if (!vtab->default_path.empty()) {
    const int open_rc = ensure_pinlib_env(vtab.get(), reinterpret_cast<sqlite3_vtab*>(vtab.get()), vtab->default_path);
    if (open_rc != SQLITE_OK) {
      if (error) {
        *error = sqlite3_mprintf("%s", vtab->zErrMsg ? vtab->zErrMsg : "failed to open Pinlib env");
      }
      sqlite3_free(vtab->zErrMsg);
      vtab->zErrMsg = nullptr;
      return open_rc;
    }
  }
  *out = reinterpret_cast<sqlite3_vtab*>(vtab.release());
  if (error) *error = nullptr;
  return SQLITE_OK;
}

int material_disconnect(sqlite3_vtab* vtab) {
  delete reinterpret_cast<MaterialVtab*>(vtab);
  return SQLITE_OK;
}

bool usable_eq_constraint(
  const sqlite3_index_info::sqlite3_index_constraint& constraint,
  int column
) {
  return constraint.usable &&
    constraint.iColumn == column &&
    constraint.op == SQLITE_INDEX_CONSTRAINT_EQ;
}

int material_best_index(sqlite3_vtab* raw_vtab, sqlite3_index_info* info) {
  const auto* vtab = reinterpret_cast<const MaterialVtab*>(raw_vtab);
  int path = -1;
  int now_ms = -1;
  int object = -1;
  int object_prefix = -1;
  int scope = -1;
  int subject = -1;
  int subject_prefix = -1;
  int payload = -1;
  int terms = -1;

  for (int index = 0; index < info->nConstraint; index += 1) {
    const auto& constraint = info->aConstraint[index];
    if (usable_eq_constraint(constraint, ColumnLmdbPath)) path = index;
    if (usable_eq_constraint(constraint, ColumnNowMs)) now_ms = index;
    if (usable_eq_constraint(constraint, ColumnObject)) object = index;
    if (usable_eq_constraint(constraint, ColumnObjectPrefix)) object_prefix = index;
    if (usable_eq_constraint(constraint, ColumnScope)) scope = index;
    if (usable_eq_constraint(constraint, ColumnSubject)) subject = index;
    if (usable_eq_constraint(constraint, ColumnSubjectPrefix)) subject_prefix = index;
    if (usable_eq_constraint(constraint, ColumnPayload)) payload = index;
    if (usable_eq_constraint(constraint, ColumnTerms)) terms = index;
  }

  int argv_index = 1;
  int idx_num = 0;
  if (path >= 0) {
    info->aConstraintUsage[path].argvIndex = argv_index++;
    info->aConstraintUsage[path].omit = 1;
    idx_num |= kIdxPath;
  }
  if (now_ms >= 0) {
    info->aConstraintUsage[now_ms].argvIndex = argv_index++;
    info->aConstraintUsage[now_ms].omit = 1;
    idx_num |= kIdxNowMs;
  }

  if (object >= 0) {
    info->aConstraintUsage[object].argvIndex = argv_index++;
    info->aConstraintUsage[object].omit = 1;
    idx_num |= kIdxObject;
    info->idxFlags = SQLITE_INDEX_SCAN_UNIQUE;
    info->estimatedCost = 1.0;
    info->estimatedRows = 1;
  } else if (object_prefix >= 0) {
    info->aConstraintUsage[object_prefix].argvIndex = argv_index++;
    info->aConstraintUsage[object_prefix].omit = 1;
    idx_num |= kIdxObjectPrefix;
    info->estimatedCost = 100.0;
    info->estimatedRows = 100;
  } else if (scope >= 0) {
    info->aConstraintUsage[scope].argvIndex = argv_index++;
    info->aConstraintUsage[scope].omit = 1;
    idx_num |= kIdxScope;
    if (subject >= 0) {
      info->aConstraintUsage[subject].argvIndex = argv_index++;
      info->aConstraintUsage[subject].omit = 1;
      idx_num |= kIdxSubject;
      if (payload >= 0) {
        info->aConstraintUsage[payload].argvIndex = argv_index++;
        info->aConstraintUsage[payload].omit = 1;
        idx_num |= kIdxPayload;
        if (terms >= 0) {
          info->aConstraintUsage[terms].argvIndex = argv_index++;
          idx_num |= kIdxTerms;
        }
      }
      info->estimatedCost = 10.0;
      info->estimatedRows = 10;
    } else if (subject_prefix >= 0) {
      info->aConstraintUsage[subject_prefix].argvIndex = argv_index++;
      info->aConstraintUsage[subject_prefix].omit = 1;
      idx_num |= kIdxSubjectPrefix;
      info->estimatedCost = 100.0;
      info->estimatedRows = 100;
    } else {
      info->estimatedCost = 1000.0;
      info->estimatedRows = 1000;
    }
  } else {
    info->estimatedCost = vtab->default_path.empty() && path < 0 ? 1000000000.0 : 100000.0;
    info->estimatedRows = 100000;
  }

  info->idxNum = idx_num;
  return SQLITE_OK;
}

int material_open(sqlite3_vtab* vtab, sqlite3_vtab_cursor** out) {
  std::unique_ptr<MaterialCursor> cursor(new MaterialCursor());
  cursor->pVtab = vtab;
  *out = reinterpret_cast<sqlite3_vtab_cursor*>(cursor.release());
  return SQLITE_OK;
}

int material_close(sqlite3_vtab_cursor* raw_cursor) {
  MaterialCursor* cursor = reinterpret_cast<MaterialCursor*>(raw_cursor);
  close_cursor_resources(cursor);
  delete cursor;
  return SQLITE_OK;
}

int material_filter(
  sqlite3_vtab_cursor* raw_cursor,
  int idx_num,
  const char*,
  int argc,
  sqlite3_value** argv
) {
  MaterialCursor* cursor = reinterpret_cast<MaterialCursor*>(raw_cursor);
  auto* vtab = reinterpret_cast<MaterialVtab*>(cursor->pVtab);
  close_cursor_resources(cursor);
  cursor->lmdb_path = vtab->default_path.empty() ? vtab->env_path : vtab->default_path;
  cursor->now_ms = 0;
  cursor->rowid = 1;

  int arg = 0;
  if ((idx_num & kIdxPath) != 0 && arg < argc) {
    cursor->lmdb_path = sqlite_value_text(argv[arg++]);
  }
  if ((idx_num & kIdxNowMs) != 0 && arg < argc) {
    cursor->now_ms = static_cast<std::uint64_t>(sqlite3_value_int64(argv[arg++]));
  }

  std::string object;
  std::string scope;
  std::string subject;
  std::string payload;
  std::string terms;
  if ((idx_num & kIdxObject) != 0 && arg < argc) {
    object = sqlite_value_text(argv[arg++]);
  } else if ((idx_num & kIdxObjectPrefix) != 0 && arg < argc) {
    cursor->object_prefix = sqlite_value_text(argv[arg++]);
  } else if ((idx_num & kIdxScope) != 0 && arg < argc) {
    scope = sqlite_value_text(argv[arg++]);
    cursor->object_prefix = scope + ":";
    if ((idx_num & kIdxSubject) != 0 && arg < argc) {
      subject = sqlite_value_text(argv[arg++]);
      cursor->object_prefix += subject + ":";
      if ((idx_num & kIdxPayload) != 0 && arg < argc) {
        payload = sqlite_value_text(argv[arg++]);
        cursor->object_prefix += payload + ":";
        if ((idx_num & kIdxTerms) != 0 && arg < argc) {
          terms = sqlite_value_text(argv[arg++]);
          cursor->object_prefix += terms;
        }
      }
    } else if ((idx_num & kIdxSubjectPrefix) != 0 && arg < argc) {
      subject = sqlite_value_text(argv[arg++]);
      cursor->object_prefix += subject + "-";
    }
  }

  int rc = ensure_pinlib_env(vtab, cursor->pVtab, cursor->lmdb_path);
  if (rc != SQLITE_OK) return rc;

  if (!object.empty()) {
    cursor->exact_object = object;
    cursor->object_prefix = object;
  }

  ocl_pinlib_material_scan_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(ocl_pinlib_material_scan_options);
  options.now_ms = cursor->now_ms;
  options.flags = OCL_PINLIB_SCAN_VALIDATE_MATERIAL;
  if (!cursor->object_prefix.empty()) {
    options.prefix = reinterpret_cast<const std::uint8_t*>(cursor->object_prefix.data());
    options.prefix_length = cursor->object_prefix.size();
  }

  ocl_pinlib_error error{};
  const auto scan_rc = ocl_pinlib_material_scan_begin(vtab->env, &options, &cursor->scan, &error);
  if (scan_rc != OCL_PINLIB_STATUS_OK) {
    const std::string message = pinlib_error_message(error);
    ocl_pinlib_error_clear(&error);
    return set_vtab_error(cursor->pVtab, message);
  }
  ocl_pinlib_error_clear(&error);
  return fetch_next_scan_row(cursor, cursor->pVtab);
}

int material_next(sqlite3_vtab_cursor* raw_cursor) {
  MaterialCursor* cursor = reinterpret_cast<MaterialCursor*>(raw_cursor);
  cursor->rowid += 1;
  if (!cursor->scan) {
    cursor->eof = true;
    return SQLITE_OK;
  }
  return fetch_next_scan_row(cursor, cursor->pVtab);
}

int material_eof(sqlite3_vtab_cursor* raw_cursor) {
  return reinterpret_cast<MaterialCursor*>(raw_cursor)->eof ? 1 : 0;
}

void result_text(sqlite3_context* context, const std::string& value) {
  sqlite3_result_text(context, value.c_str(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
}

void result_optional_text(sqlite3_context* context, const std::string& value) {
  if (value.empty()) {
    sqlite3_result_null(context);
    return;
  }
  result_text(context, value);
}

void result_part(sqlite3_context* context, const std::vector<std::string>& parts, std::size_t index) {
  if (index >= parts.size()) {
    sqlite3_result_null(context);
    return;
  }
  result_text(context, parts[index]);
}

void result_u64(sqlite3_context* context, std::uint64_t value) {
  sqlite3_result_int64(context, static_cast<sqlite3_int64>(value));
}

int material_column(sqlite3_vtab_cursor* raw_cursor, sqlite3_context* context, int column) {
  MaterialCursor* cursor = reinterpret_cast<MaterialCursor*>(raw_cursor);
  const auto& material = cursor->material;
  const auto parts = split_object_key(cursor->object);

  switch (column) {
    case ColumnObject: result_text(context, cursor->object); break;
    case ColumnScope: result_part(context, parts, 0); break;
    case ColumnSubject: result_part(context, parts, 1); break;
    case ColumnSubjectPrefix: result_optional_text(context, subject_prefix(parts)); break;
    case ColumnPayload: result_part(context, parts, 2); break;
    case ColumnTerms: result_optional_text(context, join_terms(parts)); break;
    case ColumnKeyPart1: result_part(context, parts, 0); break;
    case ColumnKeyPart2: result_part(context, parts, 1); break;
    case ColumnKeyPart3: result_part(context, parts, 2); break;
    case ColumnKeyPart4: result_part(context, parts, 3); break;
    case ColumnKeyPart5: result_part(context, parts, 4); break;
    case ColumnKeyPart6: result_part(context, parts, 5); break;
    case ColumnPinHeaderVersion: sqlite3_result_int(context, static_cast<int>(material.pin.version)); break;
    case ColumnPinState: sqlite3_result_int(context, static_cast<int>(material.pin.state)); break;
    case ColumnPinStateName: result_text(context, pin_state_name(material.pin.state)); break;
    case ColumnPinFlags: {
      const std::uint8_t flags[2] = {
        static_cast<std::uint8_t>((material.pin.flags >> 8) & 0xffu),
        static_cast<std::uint8_t>(material.pin.flags & 0xffu)
      };
      sqlite3_result_blob(context, flags, sizeof(flags), SQLITE_TRANSIENT);
      break;
    }
    case ColumnPinFlagsHex: result_text(context, flags_hex(material.pin.flags)); break;
    case ColumnPinAggregation: sqlite3_result_int(context, static_cast<int>(material.aggregation)); break;
    case ColumnPinAggregationName: result_text(context, aggregation_name(material.aggregation)); break;
    case ColumnIsContiguous: sqlite3_result_int(context, static_cast<int>(material.is_contiguous)); break;
    case ColumnIsSpan: sqlite3_result_int(context, static_cast<int>(material.is_span)); break;
    case ColumnIsLinked: sqlite3_result_int(context, static_cast<int>(material.is_linked)); break;
    case ColumnSourceObject: result_optional_text(context, cursor->source_object); break;
    case ColumnSourceOffset: result_u64(context, material.source_offset); break;
    case ColumnSourceLength: result_u64(context, material.source_length); break;
    case ColumnIsAbsent:
      sqlite3_result_int(context, material.aggregation == OCL_PINLIB_AGGREGATION_ABSENT ? 1 : 0);
      break;
    case ColumnCreatedAtMs: result_u64(context, material.pin.created_at_ms); break;
    case ColumnUpdatedAtMs: result_u64(context, material.pin.updated_at_ms); break;
    case ColumnExpiresAtMs: result_u64(context, material.pin.expires_at_ms); break;
    case ColumnByteLength: result_u64(context, material.pin.byte_length); break;
    case ColumnHeaderLength: sqlite3_result_int64(context, material.pin.header_length); break;
    case ColumnPayloadLength: result_u64(context, material.pin.payload_length); break;
    case ColumnChunkCount: sqlite3_result_int(context, static_cast<int>(material.pin.chunk_count)); break;
    case ColumnPinBodyOffset: sqlite3_result_int64(context, static_cast<sqlite3_int64>(material.pin.body_offset)); break;
    case ColumnPinBodyLength: sqlite3_result_int64(context, static_cast<sqlite3_int64>(material.pin.body_length)); break;
    case ColumnMaterialStatus: sqlite3_result_int(context, static_cast<int>(material.status)); break;
    case ColumnMaterialStatusName: result_text(context, material_status_name(material.status)); break;
    case ColumnMaterialReason: sqlite3_result_int(context, static_cast<int>(material.reason)); break;
    case ColumnMaterialReasonName: result_text(context, material_reason_name(material.reason)); break;
    case ColumnIsExpired: sqlite3_result_int(context, static_cast<int>(material.is_expired)); break;
    case ColumnHeadLength: result_u64(context, material.head_length); break;
    case ColumnPayloadBytesPresent: result_u64(context, material.payload_bytes_present); break;
    case ColumnCheckedChunkCount: sqlite3_result_int(context, static_cast<int>(material.checked_chunk_count)); break;
    case ColumnProblemChunkNumber:
      if (material.problem_chunk_number == OCL_PINLIB_NO_CHUNK) sqlite3_result_null(context);
      else sqlite3_result_int(context, static_cast<int>(material.problem_chunk_number));
      break;
    case ColumnLmdbPath: result_text(context, cursor->lmdb_path); break;
    case ColumnNowMs: result_u64(context, cursor->now_ms); break;
    case ColumnObjectPrefix: result_text(context, cursor->object_prefix); break;
    default: sqlite3_result_null(context); break;
  }
  return SQLITE_OK;
}

int material_rowid(sqlite3_vtab_cursor* raw_cursor, sqlite3_int64* out) {
  *out = reinterpret_cast<MaterialCursor*>(raw_cursor)->rowid;
  return SQLITE_OK;
}

int material_readonly_update(sqlite3_vtab*, int, sqlite3_value**, sqlite3_int64*) {
  return SQLITE_READONLY;
}

sqlite3_module material_module() {
  sqlite3_module module{};
  module.iVersion = 3;
  module.xCreate = material_connect;
  module.xConnect = material_connect;
  module.xBestIndex = material_best_index;
  module.xDisconnect = material_disconnect;
  module.xDestroy = material_disconnect;
  module.xOpen = material_open;
  module.xClose = material_close;
  module.xFilter = material_filter;
  module.xNext = material_next;
  module.xEof = material_eof;
  module.xColumn = material_column;
  module.xRowid = material_rowid;
  module.xUpdate = material_readonly_update;
  return module;
}

int register_pinlib_sqlite(sqlite3* db) {
  static sqlite3_module module = material_module();
  return sqlite3_create_module(db, "ocl_pinlib_material", &module, nullptr);
}

} // namespace

extern "C" int sqlite3_oclpinlib_init(
  sqlite3* db,
  char** error,
  const sqlite3_api_routines* api
) {
  SQLITE_EXTENSION_INIT2(api)
  const int rc = register_pinlib_sqlite(db);
  if (rc != SQLITE_OK && error) {
    *error = sqlite3_mprintf("failed to register ocl_pinlib_material");
  }
  return rc;
}

extern "C" int sqlite3_oclpinlibsqlite_init(
  sqlite3* db,
  char** error,
  const sqlite3_api_routines* api
) {
  return sqlite3_oclpinlib_init(db, error, api);
}
