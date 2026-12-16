#include "ocl/pinlib/pinlib.h"

#include "sqlite3.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

extern "C" int sqlite3_oclpinlib_init(sqlite3*, char**, const sqlite3_api_routines*);

namespace {

void expect(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string error_message(ocl_pinlib_error& error) {
  return error.message ? std::string(error.message) : std::string();
}

std::filesystem::path temp_lmdb_path(const char* name) {
  const auto base = std::filesystem::temp_directory_path() / (
    std::string("ocl-pinlib-sqlite-") +
    name +
    "-" +
    std::to_string(static_cast<unsigned long long>(std::rand()))
  );
  std::filesystem::remove_all(base);
  return base;
}

ocl_pinlib_env* open_writable_env(const std::filesystem::path& path, ocl_pinlib_error* error) {
  const std::string path_text = path.string();
  ocl_pinlib_env_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(ocl_pinlib_env_options);
  options.path = path_text.c_str();

  ocl_pinlib_env* env = nullptr;
  expect(
    ocl_pinlib_env_open(&options, &env, error) == OCL_PINLIB_STATUS_OK,
    "Pinlib env should open writable"
  );
  expect(env != nullptr, "Pinlib writable env handle should be set");
  return env;
}

void commit_single_shot_material(
  ocl_pinlib_env* env,
  const std::string& object,
  std::uint8_t payload_byte,
  ocl_pinlib_error* error
) {
  const std::vector<std::uint8_t> head(64, 0x48);
  const std::vector<std::uint8_t> payload(33, payload_byte);
  const std::vector<std::uint8_t> lock_id(16, payload_byte);

  ocl_pinlib_blob_commit_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(ocl_pinlib_blob_commit_options);
  options.object = reinterpret_cast<const std::uint8_t*>(object.data());
  options.object_length = object.size();
  options.head = head.data();
  options.head_length = head.size();
  options.payload = payload.data();
  options.payload_length = payload.size();
  options.lock_id = lock_id.data();
  options.lock_id_length = lock_id.size();
  options.now_ms = 5000 + payload_byte;
  options.pin_created_at_ms = 5000 + payload_byte;
  options.pin_updated_at_ms = 5001 + payload_byte;
  options.lock_expires_at_ms = 9000 + payload_byte;

  ocl_pinlib_blob_commit_result_v1 result{};
  const auto rc = ocl_pinlib_commit_blob_material_v1(env, &options, &result, error);
  if (rc != OCL_PINLIB_STATUS_OK) {
    throw std::runtime_error(error_message(*error));
  }
}

void publish_span_material(
  ocl_pinlib_env* env,
  const std::string& object,
  const std::string& source_object,
  std::uint64_t source_offset,
  std::uint64_t source_length,
  std::uint8_t lock_byte,
  ocl_pinlib_error* error
) {
  const std::vector<std::uint8_t> head(64, 0x53);
  const std::vector<std::uint8_t> lock_id(16, lock_byte);

  ocl_pinlib_span_publish_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(ocl_pinlib_span_publish_options);
  options.object = reinterpret_cast<const std::uint8_t*>(object.data());
  options.object_length = object.size();
  options.head = head.data();
  options.head_length = head.size();
  options.source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
  options.source_object_length = source_object.size();
  options.source_offset = source_offset;
  options.source_length = source_length;
  options.lock_id = lock_id.data();
  options.lock_id_length = lock_id.size();
  options.now_ms = 6000 + lock_byte;
  options.pin_created_at_ms = 6000 + lock_byte;
  options.pin_updated_at_ms = 6001 + lock_byte;
  options.lock_expires_at_ms = 10000 + lock_byte;

  ocl_pinlib_span_publish_result_v1 result{};
  const auto rc = ocl_pinlib_publish_span_material_v1(env, &options, &result, error);
  if (rc != OCL_PINLIB_STATUS_OK) {
    throw std::runtime_error(error_message(*error));
  }
}

void publish_absent_material(
  ocl_pinlib_env* env,
  const std::string& object,
  std::uint8_t lock_byte,
  ocl_pinlib_error* error
) {
  const std::vector<std::uint8_t> head(64, 0x41);
  const std::vector<std::uint8_t> lock_id(16, lock_byte);

  ocl_pinlib_absent_material_publish_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(ocl_pinlib_absent_material_publish_options);
  options.object = reinterpret_cast<const std::uint8_t*>(object.data());
  options.object_length = object.size();
  options.head = head.data();
  options.head_length = head.size();
  options.payload_length = 19;
  options.lock_id = lock_id.data();
  options.lock_id_length = lock_id.size();
  options.now_ms = 7000 + lock_byte;
  options.pin_created_at_ms = 7000 + lock_byte;
  options.pin_updated_at_ms = 7001 + lock_byte;
  options.lock_expires_at_ms = 11000 + lock_byte;

  ocl_pinlib_absent_material_publish_result_v1 result{};
  const auto rc = ocl_pinlib_publish_absent_material_v1(env, &options, &result, error);
  if (rc != OCL_PINLIB_STATUS_OK) {
    throw std::runtime_error(error_message(*error));
  }
}

void require_sqlite(int rc, sqlite3* db, const char* operation) {
  if (rc != SQLITE_OK && rc != SQLITE_ROW && rc != SQLITE_DONE) {
    throw std::runtime_error(std::string(operation) + ": " + sqlite3_errmsg(db));
  }
}

std::string quote_sql(const std::string& value) {
  std::string out = "'";
  for (const char ch : value) {
    if (ch == '\'') out += "''";
    else out.push_back(ch);
  }
  out.push_back('\'');
  return out;
}

void exec_sql(sqlite3* db, const std::string& sql) {
  char* error = nullptr;
  const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error);
  if (rc != SQLITE_OK) {
    std::string message = error ? error : sqlite3_errmsg(db);
    sqlite3_free(error);
    throw std::runtime_error(message);
  }
}

void register_pinlib_module(sqlite3* db) {
  char* error = nullptr;
  const int rc = sqlite3_oclpinlib_init(db, &error, nullptr);
  if (rc != SQLITE_OK) {
    std::string message = error ? error : sqlite3_errmsg(db);
    sqlite3_free(error);
    throw std::runtime_error(message);
  }
}

std::vector<std::vector<std::string>> query_rows(sqlite3* db, const std::string& sql) {
  sqlite3_stmt* stmt = nullptr;
  require_sqlite(sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr), db, "sqlite3_prepare_v2");
  std::vector<std::vector<std::string>> rows;
  while (true) {
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) break;
    require_sqlite(rc, db, "sqlite3_step");
    std::vector<std::string> row;
    for (int column = 0; column < sqlite3_column_count(stmt); column += 1) {
      const unsigned char* text = sqlite3_column_text(stmt, column);
      row.emplace_back(text ? reinterpret_cast<const char*>(text) : "");
    }
    rows.push_back(row);
  }
  sqlite3_finalize(stmt);
  return rows;
}

std::string query_error(sqlite3* db, const std::string& sql) {
  sqlite3_stmt* stmt = nullptr;
  int rc = sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr);
  if (rc != SQLITE_OK) {
    if (stmt) sqlite3_finalize(stmt);
    return sqlite3_errmsg(db);
  }

  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {}
  std::string message;
  if (rc != SQLITE_DONE) message = sqlite3_errmsg(db);
  const int finalize_rc = sqlite3_finalize(stmt);
  if (message.empty() && finalize_rc != SQLITE_OK) message = sqlite3_errmsg(db);
  return message;
}

void queriesMaterialVirtualTable() {
  const auto path = temp_lmdb_path("material");
  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);
    commit_single_shot_material(env, "univ:img-alpha:native", 0x62, &error);
    commit_single_shot_material(env, "univ:img-alpha:sq512:srgb", 0x63, &error);
    commit_single_shot_material(env, "univ:byt-beta:source@v1:original", 0x64, &error);
    commit_single_shot_material(env, "univ:byt-span-source:source@v1:original", 0x65, &error);
    publish_span_material(
      env,
      "univ:img-span:sq512:srgb",
      "univ:byt-span-source:source@v1:original",
      5,
      11,
      0x66,
      &error
    );
    publish_absent_material(env, "univ:img-absent:sq512:srgb", 0x67, &error);
    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);

    sqlite3* db = nullptr;
    require_sqlite(sqlite3_open(":memory:", &db), db, "sqlite3_open");
    register_pinlib_module(db);

    exec_sql(
      db,
      "CREATE VIRTUAL TABLE material USING ocl_pinlib_material(" + quote_sql(path.string()) + ")"
    );

    auto rows = query_rows(
      db,
      "SELECT object, scope, subject, subject_prefix, payload, terms, material_status_name, "
      "pin_state_name, byte_length "
      "FROM material WHERE scope = 'univ' AND subject = 'img-alpha' ORDER BY object"
    );
    expect(rows.size() == 2, "subject query should return two img-alpha rows");
    expect(rows[0][1] == "univ", "scope should project from key part 1");
    expect(rows[0][2] == "img-alpha", "subject should project from key part 2");
    expect(rows[0][3] == "img", "subject_prefix should project before dash");
    expect(rows[0][4] == "native", "native payload should project from key part 3");
    expect(rows[0][5].empty(), "native terms should be empty");
    expect(rows[0][6] == "complete", "material status should be complete");
    expect(rows[0][7] == "available", "pin state should be available");
    expect(rows[0][8] == "97", "byte_length should come from pin header");
    expect(rows[1][4] == "sq512", "proxy payload should project from key part 3");
    expect(rows[1][5] == "srgb", "proxy terms should project from key parts after payload");

    rows = query_rows(
      db,
      "SELECT DISTINCT object_prefix FROM material "
      "WHERE scope = 'univ' AND subject = 'img-alpha'"
    );
    expect(rows.size() == 1 && rows[0][0] == "univ:img-alpha:", "subject query should push prefix");

    rows = query_rows(
      db,
      "SELECT count(*), min(object_prefix) FROM material "
      "WHERE scope = 'univ' AND subject_prefix = 'img'"
    );
    expect(rows.size() == 1 && rows[0][0] == "4", "subject_prefix query should return img rows");
    expect(rows[0][1] == "univ:img-", "subject_prefix query should push prefix");

    rows = query_rows(
      db,
      "SELECT subject, payload, terms FROM material "
      "WHERE object = 'univ:byt-beta:source@v1:original'"
    );
    expect(rows.size() == 1, "object query should inspect exact object");
    expect(rows[0][0] == "byt-beta", "object query should project subject");
    expect(rows[0][1] == "source@v1", "object query should project payload");
    expect(rows[0][2] == "original", "object query should project terms");

    rows = query_rows(
      db,
      "SELECT source_object, source_offset, source_length, is_span, is_absent "
      "FROM material WHERE object = 'univ:img-span:sq512:srgb'"
    );
    expect(rows.size() == 1, "span object query should return one row");
    expect(
      rows[0][0] == "univ:byt-span-source:source@v1:original",
      "span source_object should project from pin aggregation"
    );
    expect(rows[0][1] == "5", "span source_offset should project from pin aggregation");
    expect(rows[0][2] == "11", "span source_length should project from pin aggregation");
    expect(rows[0][3] == "1", "span row should report is_span");
    expect(rows[0][4] == "0", "span row should not report is_absent");

    rows = query_rows(
      db,
      "SELECT source_object, source_offset, source_length, is_absent, material_reason_name "
      "FROM material WHERE object = 'univ:img-absent:sq512:srgb'"
    );
    expect(rows.size() == 1, "absent object query should return one row");
    expect(rows[0][0].empty(), "absent row should not project a source_object");
    expect(rows[0][1] == "0", "absent source_offset should be zero");
    expect(rows[0][2] == "0", "absent source_length should be zero");
    expect(rows[0][3] == "1", "absent row should report is_absent");
    expect(rows[0][4] == "source_absent", "absent row should project source_absent reason");

    sqlite3_close(db);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void virtualTableHoldsPinlibEnvForOnePath() {
  const auto path_a = temp_lmdb_path("material-path-a");
  const auto path_b = temp_lmdb_path("material-path-b");
  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path_a, &error);
    commit_single_shot_material(env, "univ:img-held-a:sq512:srgb", 0x70, &error);
    ocl_pinlib_env_close(env);
    env = open_writable_env(path_b, &error);
    commit_single_shot_material(env, "univ:img-held-b:sq512:srgb", 0x71, &error);
    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);

    sqlite3* db = nullptr;
    require_sqlite(sqlite3_open(":memory:", &db), db, "sqlite3_open");
    register_pinlib_module(db);

    exec_sql(db, "CREATE VIRTUAL TABLE material USING ocl_pinlib_material");
    auto rows = query_rows(
      db,
      "SELECT object, lmdb_path FROM material "
      "WHERE lmdb_path = " + quote_sql(path_a.string()) + " "
      "AND object = 'univ:img-held-a:sq512:srgb'"
    );
    expect(rows.size() == 1, "hidden lmdb_path query should bind the virtual table env");
    expect(rows[0][1] == path_a.string(), "hidden lmdb_path result should echo the bound env path");

    rows = query_rows(db, "SELECT count(*) FROM material WHERE scope = 'univ'");
    expect(rows.size() == 1 && rows[0][0] == "1", "later query should reuse the bound Pinlib env");

    const auto message = query_error(
      db,
      "SELECT count(*) FROM material WHERE lmdb_path = " + quote_sql(path_b.string())
    );
    expect(
      message.find("lmdb_path cannot change") != std::string::npos,
      "virtual table should reject changing Pinlib env path after open"
    );

    sqlite3_close(db);
  } catch (...) {
    std::filesystem::remove_all(path_a);
    std::filesystem::remove_all(path_b);
    throw;
  }
  std::filesystem::remove_all(path_a);
  std::filesystem::remove_all(path_b);
}

} // namespace

int main() {
  try {
    queriesMaterialVirtualTable();
    virtualTableHoldsPinlibEnvForOnePath();
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
  return 0;
}
