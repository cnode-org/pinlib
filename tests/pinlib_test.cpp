#include "ocl/pinlib/pinlib.h"

#include "lmdb.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void expect(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void require_lmdb(int rc, const char* operation) {
  if (rc != MDB_SUCCESS) {
    throw std::runtime_error(std::string(operation) + ": " + mdb_strerror(rc));
  }
}

std::string error_message(ocl_pinlib_error& error) {
  return error.message ? std::string(error.message) : std::string();
}

std::vector<std::uint8_t> read_material_head(
  ocl_pinlib_env* env,
  const std::string& object,
  ocl_pinlib_error* error
) {
  ocl_pinlib_value_read_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(ocl_pinlib_value_read_options);
  options.key = reinterpret_cast<const std::uint8_t*>(object.data());
  options.key_length = object.size();

  ocl_pinlib_value_read_result_v1 result{};
  expect(
    ocl_pinlib_read_material_head_v1(env, &options, &result, error) == OCL_PINLIB_STATUS_OK,
    "material head read should report value length"
  );
  std::vector<std::uint8_t> bytes(result.byte_length);
  options.out = bytes.data();
  options.out_length = bytes.size();
  expect(
    ocl_pinlib_read_material_head_v1(env, &options, &result, error) == OCL_PINLIB_STATUS_OK,
    "material head read should copy value bytes"
  );
  expect(result.done == 1, "material head read should be complete");
  return bytes;
}

std::filesystem::path temp_lmdb_path(const char* name) {
  const auto base = std::filesystem::temp_directory_path() / (
    std::string("ocl-pinlib-cpp-") +
    name +
    "-" +
    std::to_string(static_cast<unsigned long long>(std::rand()))
  );
  std::filesystem::remove_all(base);
  return base;
}

ocl_pinlib_pin_prefix_v1 base_prefix() {
  ocl_pinlib_pin_prefix_v1 prefix{};
  prefix.version = OCL_PINLIB_NATIVE_PIN_HEADER_VERSION;
  prefix.size = sizeof(ocl_pinlib_pin_prefix_v1);
  prefix.state = OCL_PINLIB_PIN_AVAILABLE;
  prefix.created_at_ms = 1000;
  prefix.updated_at_ms = 2000;
  prefix.expires_at_ms = 0;
  prefix.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
  prefix.byte_length = 8192;
  prefix.header_length = 96;
  prefix.chunk_count = 1;
  return prefix;
}

std::vector<std::uint8_t> encode_value(ocl_pinlib_pin_prefix_v1 prefix) {
  std::array<std::uint8_t, OCL_PINLIB_NATIVE_PIN_PREFIX_V1_SIZE> prefix_bytes{};
  ocl_pinlib_error error{};
  const auto rc = ocl_pinlib_encode_pin_prefix_v1(
    &prefix,
    prefix_bytes.data(),
    prefix_bytes.size(),
    &error
  );
  if (rc != OCL_PINLIB_STATUS_OK) {
    const std::string message = error_message(error);
    ocl_pinlib_error_clear(&error);
    throw std::runtime_error(message);
  }
  std::vector<std::uint8_t> value(prefix_bytes.begin(), prefix_bytes.end());
  value.push_back(0x80); // empty MessagePack map pin body
  return value;
}

void append_msgpack_string(std::vector<std::uint8_t>* out, const std::string& value) {
  if (value.size() <= 31) {
    out->push_back(static_cast<std::uint8_t>(0xa0u | value.size()));
  } else {
    expect(value.size() <= 255, "fixture MessagePack string should fit str8");
    out->push_back(0xd9);
    out->push_back(static_cast<std::uint8_t>(value.size()));
  }
  out->insert(out->end(), value.begin(), value.end());
}

std::vector<std::uint8_t> encode_linked_value(
  std::uint32_t head_length,
  std::uint64_t payload_length,
  const std::string& source_object
) {
  std::vector<std::uint8_t> body;
  body.push_back(0x82);
  append_msgpack_string(&body, "aggregation");
  append_msgpack_string(&body, "linked");
  append_msgpack_string(&body, "linked");
  body.push_back(0x81);
  append_msgpack_string(&body, "source_object");
  append_msgpack_string(&body, source_object);

  ocl_pinlib_pin_prefix_v1 prefix = base_prefix();
  prefix.aggregation = OCL_PINLIB_AGGREGATION_LINKED;
  prefix.header_length = head_length;
  prefix.byte_length = head_length + payload_length;
  prefix.chunk_count = 0;

  std::array<std::uint8_t, OCL_PINLIB_NATIVE_PIN_PREFIX_V1_SIZE> prefix_bytes{};
  ocl_pinlib_error error{};
  const auto rc = ocl_pinlib_encode_pin_prefix_v1(
    &prefix,
    prefix_bytes.data(),
    prefix_bytes.size(),
    &error
  );
  if (rc != OCL_PINLIB_STATUS_OK) {
    const std::string message = error_message(error);
    ocl_pinlib_error_clear(&error);
    throw std::runtime_error(message);
  }
  std::vector<std::uint8_t> value(prefix_bytes.begin(), prefix_bytes.end());
  value.insert(value.end(), body.begin(), body.end());
  return value;
}

std::vector<std::uint8_t> encode_lock_value(
  std::uint64_t created_at_ms,
  std::uint64_t expires_at_ms,
  const std::vector<std::uint8_t>& lock_id,
  std::uint32_t flags = 0
) {
  ocl_pinlib_lock_v1 lock{};
  lock.version = OCL_PINLIB_NATIVE_LOCK_HEADER_VERSION;
  lock.size = sizeof(ocl_pinlib_lock_v1);
  lock.flags = flags;
  lock.created_at_ms = created_at_ms;
  lock.expires_at_ms = expires_at_ms;
  lock.lock_id = lock_id.data();
  lock.lock_id_length = lock_id.size();

  std::vector<std::uint8_t> value(OCL_PINLIB_NATIVE_LOCK_PREFIX_V1_SIZE + lock_id.size());
  ocl_pinlib_error error{};
  const auto rc = ocl_pinlib_encode_lock_v1(
    &lock,
    value.data(),
    value.size(),
    &error
  );
  if (rc != OCL_PINLIB_STATUS_OK) {
    const std::string message = error_message(error);
    ocl_pinlib_error_clear(&error);
    throw std::runtime_error(message);
  }
  return value;
}

std::string fixture_storage_key(const std::string& object) {
  std::string key = object;
  std::replace(key.begin(), key.end(), ':', '\0');
  return key;
}

void seed_pin_fixture(
  const std::filesystem::path& path,
  const std::string& object,
  const std::vector<std::uint8_t>& value
) {
  std::filesystem::create_directories(path);
  MDB_env* env = nullptr;
  require_lmdb(mdb_env_create(&env), "mdb_env_create");
  try {
    require_lmdb(mdb_env_set_mapsize(env, 16ull * 1024ull * 1024ull), "mdb_env_set_mapsize");
    require_lmdb(mdb_env_set_maxdbs(env, 8), "mdb_env_set_maxdbs");
    require_lmdb(mdb_env_open(env, path.string().c_str(), MDB_NOTLS, 0664), "mdb_env_open");

    MDB_txn* txn = nullptr;
    require_lmdb(mdb_txn_begin(env, nullptr, 0, &txn), "mdb_txn_begin");
    MDB_dbi pins = 0;
    int rc = mdb_dbi_open(txn, "pins", MDB_CREATE, &pins);
    if (rc != MDB_SUCCESS) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_dbi_open(pins)");
    }
    MDB_dbi rvrs = 0;
    rc = mdb_dbi_open(txn, "rvrs", MDB_CREATE | MDB_DUPSORT, &rvrs);
    if (rc != MDB_SUCCESS) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_dbi_open(rvrs)");
    }

    MDB_val key{};
    const std::string storage_key = fixture_storage_key(object);
    key.mv_size = storage_key.size();
    key.mv_data = const_cast<char*>(storage_key.data());
    MDB_val data{};
    data.mv_size = value.size();
    data.mv_data = const_cast<std::uint8_t*>(value.data());
    rc = mdb_put(txn, pins, &key, &data, 0);
    if (rc != MDB_SUCCESS) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_put(pin)");
    }
    require_lmdb(mdb_txn_commit(txn), "mdb_txn_commit");
  } catch (...) {
    mdb_env_close(env);
    throw;
  }
  mdb_env_close(env);
}

void seed_legacy_pin_fixture_without_rvrs(
  const std::filesystem::path& path,
  const std::string& object,
  const std::vector<std::uint8_t>& value
) {
  std::filesystem::create_directories(path);
  MDB_env* env = nullptr;
  require_lmdb(mdb_env_create(&env), "mdb_env_create");
  try {
    require_lmdb(mdb_env_set_mapsize(env, 16ull * 1024ull * 1024ull), "mdb_env_set_mapsize");
    require_lmdb(mdb_env_set_maxdbs(env, 8), "mdb_env_set_maxdbs");
    require_lmdb(mdb_env_open(env, path.string().c_str(), MDB_NOTLS, 0664), "mdb_env_open");

    MDB_txn* txn = nullptr;
    require_lmdb(mdb_txn_begin(env, nullptr, 0, &txn), "mdb_txn_begin");
    MDB_dbi pins = 0;
    int rc = mdb_dbi_open(txn, "pins", MDB_CREATE, &pins);
    if (rc != MDB_SUCCESS) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_dbi_open(pins)");
    }
    MDB_val key{};
    const std::string storage_key = fixture_storage_key(object);
    key.mv_size = storage_key.size();
    key.mv_data = const_cast<char*>(storage_key.data());
    MDB_val data{};
    data.mv_size = value.size();
    data.mv_data = const_cast<std::uint8_t*>(value.data());
    rc = mdb_put(txn, pins, &key, &data, 0);
    if (rc != MDB_SUCCESS) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_put(pin)");
    }
    require_lmdb(mdb_txn_commit(txn), "mdb_txn_commit");
  } catch (...) {
    mdb_env_close(env);
    throw;
  }
  mdb_env_close(env);
}

void put_value(
  MDB_txn* txn,
  MDB_dbi dbi,
  const std::string& key_text,
  const std::vector<std::uint8_t>& value,
  const char* operation
) {
  MDB_val key{};
  key.mv_size = key_text.size();
  key.mv_data = const_cast<char*>(key_text.data());
  MDB_val data{};
  data.mv_size = value.size();
  data.mv_data = const_cast<std::uint8_t*>(value.data());
  const int rc = mdb_put(txn, dbi, &key, &data, 0);
  if (rc != MDB_SUCCESS) {
    mdb_txn_abort(txn);
    require_lmdb(rc, operation);
  }
}

std::string fixture_chunk_key(const std::string& object, std::uint32_t chunk_number) {
  std::string number = std::to_string(chunk_number);
  if (number.size() < 6) number.insert(0, 6 - number.size(), '0');
  std::string key = fixture_storage_key(object);
  key.push_back('\0');
  key.append(number);
  return key;
}

std::string fixture_prefixed_key(const char* prefix, std::size_t prefix_length, const std::string& object) {
  std::string key(prefix, prefix_length);
  key.append(fixture_storage_key(object));
  return key;
}

std::string fixture_head_key(const std::string& object) {
  return fixture_storage_key(object);
}

std::string fixture_lock_key(const std::string& object) {
  static constexpr char prefix[] = { 'l', 'o', 'c', 'k', '\0' };
  return fixture_prefixed_key(prefix, sizeof(prefix), object);
}

void seed_material_fixture(
  const std::filesystem::path& path,
  const std::string& object,
  const std::vector<std::uint8_t>& pin,
  const std::vector<std::uint8_t>* head,
  const std::vector<std::vector<std::uint8_t>>& chunks
) {
  std::filesystem::create_directories(path);
  MDB_env* env = nullptr;
  require_lmdb(mdb_env_create(&env), "mdb_env_create");
  try {
    require_lmdb(mdb_env_set_mapsize(env, 64ull * 1024ull * 1024ull), "mdb_env_set_mapsize");
    require_lmdb(mdb_env_set_maxdbs(env, 8), "mdb_env_set_maxdbs");
    require_lmdb(mdb_env_open(env, path.string().c_str(), MDB_NOTLS, 0664), "mdb_env_open");

    MDB_txn* txn = nullptr;
    require_lmdb(mdb_txn_begin(env, nullptr, 0, &txn), "mdb_txn_begin");
    MDB_dbi pins = 0;
    int rc = mdb_dbi_open(txn, "pins", MDB_CREATE, &pins);
    if (rc != MDB_SUCCESS) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_dbi_open(pins)");
    }
    MDB_dbi rvrs = 0;
    rc = mdb_dbi_open(txn, "rvrs", MDB_CREATE | MDB_DUPSORT, &rvrs);
    if (rc != MDB_SUCCESS) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_dbi_open(rvrs)");
    }
    put_value(txn, pins, fixture_storage_key(object), pin, "mdb_put(pin)");

    if (head) {
      MDB_dbi head_dbi = 0;
      rc = mdb_dbi_open(txn, "head", MDB_CREATE, &head_dbi);
      if (rc != MDB_SUCCESS) {
        mdb_txn_abort(txn);
        require_lmdb(rc, "mdb_dbi_open(head)");
      }
      put_value(txn, head_dbi, fixture_head_key(object), *head, "mdb_put(head)");
    }

    if (!chunks.empty()) {
      MDB_dbi chnk_dbi = 0;
      rc = mdb_dbi_open(txn, "chnk", MDB_CREATE, &chnk_dbi);
      if (rc != MDB_SUCCESS) {
        mdb_txn_abort(txn);
        require_lmdb(rc, "mdb_dbi_open(chnk)");
      }
      for (std::size_t index = 0; index < chunks.size(); index += 1) {
        put_value(
          txn,
          chnk_dbi,
          fixture_chunk_key(object, static_cast<std::uint32_t>(index)),
          chunks[index],
          "mdb_put(chnk)"
        );
      }
    }

    require_lmdb(mdb_txn_commit(txn), "mdb_txn_commit");
  } catch (...) {
    mdb_env_close(env);
    throw;
  }
  mdb_env_close(env);
}

void seed_sidecar_fixture(
  const std::filesystem::path& path,
  const char* logical_name,
  const std::string& key_text,
  const std::vector<std::uint8_t>& value
) {
  std::filesystem::create_directories(path);
  MDB_env* env = nullptr;
  require_lmdb(mdb_env_create(&env), "mdb_env_create");
  try {
    require_lmdb(mdb_env_set_mapsize(env, 64ull * 1024ull * 1024ull), "mdb_env_set_mapsize");
    require_lmdb(mdb_env_set_maxdbs(env, 8), "mdb_env_set_maxdbs");
    require_lmdb(mdb_env_open(env, path.string().c_str(), MDB_NOTLS, 0664), "mdb_env_open");

    MDB_txn* txn = nullptr;
    require_lmdb(mdb_txn_begin(env, nullptr, 0, &txn), "mdb_txn_begin");
    MDB_dbi dbi = 0;
    std::string dbi_name = logical_name;
    std::string storage_key = key_text;
    if (dbi_name == "head") {
      dbi_name = "head";
      storage_key = fixture_head_key(key_text);
    } else if (dbi_name == "pins:lock") {
      dbi_name = "pins";
      storage_key = fixture_lock_key(key_text);
    }
    int rc = mdb_dbi_open(txn, dbi_name.c_str(), MDB_CREATE, &dbi);
    if (rc != MDB_SUCCESS) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_dbi_open(sidecar)");
    }
    MDB_dbi rvrs = 0;
    rc = mdb_dbi_open(txn, "rvrs", MDB_CREATE | MDB_DUPSORT, &rvrs);
    if (rc != MDB_SUCCESS) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_dbi_open(rvrs)");
    }
    put_value(txn, dbi, storage_key, value, "mdb_put(sidecar)");
    require_lmdb(mdb_txn_commit(txn), "mdb_txn_commit");
  } catch (...) {
    mdb_env_close(env);
    throw;
  }
  mdb_env_close(env);
}

void seed_reverse_fixture(
  const std::filesystem::path& path,
  const std::string& source_object,
  const std::string& target_object
) {
  std::filesystem::create_directories(path);
  MDB_env* env = nullptr;
  require_lmdb(mdb_env_create(&env), "mdb_env_create");
  try {
    require_lmdb(mdb_env_set_mapsize(env, 64ull * 1024ull * 1024ull), "mdb_env_set_mapsize");
    require_lmdb(mdb_env_set_maxdbs(env, 8), "mdb_env_set_maxdbs");
    require_lmdb(mdb_env_open(env, path.string().c_str(), MDB_NOTLS, 0664), "mdb_env_open");

    MDB_txn* txn = nullptr;
    require_lmdb(mdb_txn_begin(env, nullptr, 0, &txn), "mdb_txn_begin");
    MDB_dbi rvrs = 0;
    int rc = mdb_dbi_open(txn, "rvrs", MDB_CREATE | MDB_DUPSORT, &rvrs);
    if (rc != MDB_SUCCESS) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_dbi_open(rvrs)");
    }
    const std::string source_key = fixture_storage_key(source_object);
    const std::string target_key = fixture_storage_key(target_object);
    MDB_val key{};
    key.mv_size = source_key.size();
    key.mv_data = const_cast<char*>(source_key.data());
    MDB_val data{};
    data.mv_size = target_key.size();
    data.mv_data = const_cast<char*>(target_key.data());
    rc = mdb_put(txn, rvrs, &key, &data, MDB_NODUPDATA);
    if (rc != MDB_SUCCESS && rc != MDB_KEYEXIST) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_put(rvrs)");
    }
    require_lmdb(mdb_txn_commit(txn), "mdb_txn_commit");
  } catch (...) {
    mdb_env_close(env);
    throw;
  }
  mdb_env_close(env);
}

void delete_reverse_fixture(
  const std::filesystem::path& path,
  const std::string& source_object,
  const std::string& target_object
) {
  MDB_env* env = nullptr;
  require_lmdb(mdb_env_create(&env), "mdb_env_create");
  try {
    require_lmdb(mdb_env_set_mapsize(env, 64ull * 1024ull * 1024ull), "mdb_env_set_mapsize");
    require_lmdb(mdb_env_set_maxdbs(env, 8), "mdb_env_set_maxdbs");
    require_lmdb(mdb_env_open(env, path.string().c_str(), MDB_NOTLS, 0664), "mdb_env_open");

    MDB_txn* txn = nullptr;
    require_lmdb(mdb_txn_begin(env, nullptr, 0, &txn), "mdb_txn_begin");
    MDB_dbi rvrs = 0;
    int rc = mdb_dbi_open(txn, "rvrs", MDB_DUPSORT, &rvrs);
    if (rc != MDB_SUCCESS) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_dbi_open(rvrs)");
    }
    const std::string source_key = fixture_storage_key(source_object);
    const std::string target_key = fixture_storage_key(target_object);
    MDB_val key{};
    key.mv_size = source_key.size();
    key.mv_data = const_cast<char*>(source_key.data());
    MDB_val data{};
    data.mv_size = target_key.size();
    data.mv_data = const_cast<char*>(target_key.data());
    rc = mdb_del(txn, rvrs, &key, &data);
    if (rc != MDB_SUCCESS && rc != MDB_NOTFOUND) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_del(rvrs)");
    }
    require_lmdb(mdb_txn_commit(txn), "mdb_txn_commit");
  } catch (...) {
    mdb_env_close(env);
    throw;
  }
  mdb_env_close(env);
}

void delete_pin_fixture(const std::filesystem::path& path, const std::string& object) {
  MDB_env* env = nullptr;
  require_lmdb(mdb_env_create(&env), "mdb_env_create");
  try {
    require_lmdb(mdb_env_set_mapsize(env, 64ull * 1024ull * 1024ull), "mdb_env_set_mapsize");
    require_lmdb(mdb_env_set_maxdbs(env, 8), "mdb_env_set_maxdbs");
    require_lmdb(mdb_env_open(env, path.string().c_str(), MDB_NOTLS, 0664), "mdb_env_open");

    MDB_txn* txn = nullptr;
    require_lmdb(mdb_txn_begin(env, nullptr, 0, &txn), "mdb_txn_begin");
    MDB_dbi pins = 0;
    int rc = mdb_dbi_open(txn, "pins", 0, &pins);
    if (rc != MDB_SUCCESS) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_dbi_open(pins)");
    }
    const std::string storage_key = fixture_storage_key(object);
    MDB_val key{};
    key.mv_size = storage_key.size();
    key.mv_data = const_cast<char*>(storage_key.data());
    rc = mdb_del(txn, pins, &key, nullptr);
    if (rc != MDB_SUCCESS && rc != MDB_NOTFOUND) {
      mdb_txn_abort(txn);
      require_lmdb(rc, "mdb_del(pin)");
    }
    require_lmdb(mdb_txn_commit(txn), "mdb_txn_commit");
  } catch (...) {
    mdb_env_close(env);
    throw;
  }
  mdb_env_close(env);
}

ocl_pinlib_env* open_readonly_env(const std::filesystem::path& path, ocl_pinlib_error* error) {
  const std::string path_text = path.string();
  ocl_pinlib_env_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(ocl_pinlib_env_options);
  options.path = path_text.c_str();
  options.flags = OCL_PINLIB_ENV_READONLY;

  ocl_pinlib_env* env = nullptr;
  expect(
    ocl_pinlib_env_open(&options, &env, error) == OCL_PINLIB_STATUS_OK,
    "Pinlib env should open read-only"
  );
  expect(env != nullptr, "Pinlib env handle should be set");
  return env;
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

std::string scan_object(ocl_pinlib_material_scan_item_v1& item) {
  return std::string(reinterpret_cast<const char*>(item.object), item.object_length);
}

std::string gc_object(ocl_pinlib_gc_plan_item_v1& item) {
  return std::string(reinterpret_cast<const char*>(item.object), item.object_length);
}

std::string gc_target_key(ocl_pinlib_gc_plan_item_v1& item) {
  return std::string(reinterpret_cast<const char*>(item.target_key), item.target_key_length);
}

std::string audit_source(ocl_pinlib_reverse_audit_item_v1& item) {
  return std::string(reinterpret_cast<const char*>(item.source_object), item.source_object_length);
}

std::string audit_target(ocl_pinlib_reverse_audit_item_v1& item) {
  return std::string(reinterpret_cast<const char*>(item.target_object), item.target_object_length);
}

std::string audit_indexed_source(ocl_pinlib_reverse_audit_item_v1& item) {
  return std::string(
    reinterpret_cast<const char*>(item.indexed_source_object),
    item.indexed_source_object_length
  );
}

std::string audit_indexed_target(ocl_pinlib_reverse_audit_item_v1& item) {
  return std::string(
    reinterpret_cast<const char*>(item.indexed_target_object),
    item.indexed_target_object_length
  );
}

std::string lock_object(ocl_pinlib_lock_plan_item_v1& item) {
  return std::string(reinterpret_cast<const char*>(item.object), item.object_length);
}

struct CopiedGcItem {
  std::string object;
  std::string target_key;
  std::uint32_t reason = OCL_PINLIB_GC_REASON_NONE;
  std::uint32_t target = OCL_PINLIB_GC_TARGET_NONE;
};

struct CopiedAuditItem {
  std::string source;
  std::string target;
  std::string indexed_source;
  std::string indexed_target;
  std::uint32_t reason = OCL_PINLIB_REVERSE_AUDIT_REASON_NONE;
  std::uint32_t aggregation = OCL_PINLIB_AGGREGATION_NONE;
  std::uint32_t target_material_reason = OCL_PINLIB_MATERIAL_REASON_NONE;
};

std::uint32_t cleanup_locks_until_done(
  ocl_pinlib_env* env,
  const std::string& prefix,
  std::uint64_t now_ms,
  ocl_pinlib_error* error
) {
  std::uint32_t deleted_count = 0;
  for (std::uint32_t iteration = 0; iteration < 100; iteration += 1) {
    ocl_pinlib_lock_plan_options plan_options{};
    plan_options.version = OCL_PINLIB_ABI_VERSION;
    plan_options.size = sizeof(ocl_pinlib_lock_plan_options);
    plan_options.prefix = reinterpret_cast<const std::uint8_t*>(prefix.data());
    plan_options.prefix_length = prefix.size();
    plan_options.now_ms = now_ms;

    ocl_pinlib_lock_plan* plan = nullptr;
    expect(
      ocl_pinlib_lock_plan_begin(env, &plan_options, &plan, error) == OCL_PINLIB_STATUS_OK,
      "recovery lock plan should begin"
    );
    ocl_pinlib_lock_plan_item_v1 item{};
    const auto next_rc = ocl_pinlib_lock_plan_next(plan, &item, error);
    if (next_rc == OCL_PINLIB_STATUS_DONE) {
      ocl_pinlib_lock_plan_close(plan);
      return deleted_count;
    }
    expect(next_rc == OCL_PINLIB_STATUS_OK, "recovery lock plan should return an item");
    const std::string object = lock_object(item);
    ocl_pinlib_lock_plan_close(plan);

    ocl_pinlib_lock_cleanup_options cleanup_options{};
    cleanup_options.version = OCL_PINLIB_ABI_VERSION;
    cleanup_options.size = sizeof(ocl_pinlib_lock_cleanup_options);
    cleanup_options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    cleanup_options.object_length = object.size();
    cleanup_options.now_ms = now_ms;
    ocl_pinlib_lock_cleanup_result_v1 result{};
    expect(
      ocl_pinlib_cleanup_lock_v1(env, &cleanup_options, &result, error) == OCL_PINLIB_STATUS_OK,
      "recovery lock cleanup should run"
    );
    if (result.deleted_lock) deleted_count += 1;
  }
  throw std::runtime_error("recovery lock cleanup did not converge");
}

std::vector<CopiedAuditItem> collect_reverse_audit(
  ocl_pinlib_env* env,
  const std::string& source_prefix,
  ocl_pinlib_error* error
) {
  ocl_pinlib_reverse_audit_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(ocl_pinlib_reverse_audit_options);
  options.prefix = reinterpret_cast<const std::uint8_t*>(source_prefix.data());
  options.prefix_length = source_prefix.size();

  ocl_pinlib_reverse_audit* audit = nullptr;
  expect(
    ocl_pinlib_reverse_audit_begin(env, &options, &audit, error) == OCL_PINLIB_STATUS_OK,
    "reverse audit should begin"
  );
  std::vector<CopiedAuditItem> items;
  while (true) {
    ocl_pinlib_reverse_audit_item_v1 item{};
    const auto rc = ocl_pinlib_reverse_audit_next(audit, &item, error);
    if (rc == OCL_PINLIB_STATUS_DONE) break;
    expect(rc == OCL_PINLIB_STATUS_OK, "reverse audit should return an item");
    CopiedAuditItem copy{};
    copy.source = audit_source(item);
    copy.target = audit_target(item);
    copy.indexed_source = audit_indexed_source(item);
    copy.indexed_target = audit_indexed_target(item);
    copy.reason = item.reason;
    copy.aggregation = item.aggregation;
    copy.target_material_reason = item.target_material.reason;
    items.push_back(std::move(copy));
  }
  ocl_pinlib_reverse_audit_close(audit);
  return items;
}

std::uint32_t execute_gc_until_done(
  ocl_pinlib_env* env,
  const std::string& prefix,
  std::uint64_t now_ms,
  ocl_pinlib_error* error
) {
  std::uint32_t applied_count = 0;
  for (std::uint32_t iteration = 0; iteration < 100; iteration += 1) {
    ocl_pinlib_gc_plan_options plan_options{};
    plan_options.version = OCL_PINLIB_ABI_VERSION;
    plan_options.size = sizeof(ocl_pinlib_gc_plan_options);
    plan_options.prefix = reinterpret_cast<const std::uint8_t*>(prefix.data());
    plan_options.prefix_length = prefix.size();
    plan_options.now_ms = now_ms;

    ocl_pinlib_gc_plan* plan = nullptr;
    expect(
      ocl_pinlib_gc_plan_begin(env, &plan_options, &plan, error) == OCL_PINLIB_STATUS_OK,
      "recovery GC plan should begin"
    );
    ocl_pinlib_gc_plan_item_v1 item{};
    const auto next_rc = ocl_pinlib_gc_plan_next(plan, &item, error);
    if (next_rc == OCL_PINLIB_STATUS_DONE) {
      ocl_pinlib_gc_plan_close(plan);
      return applied_count;
    }
    expect(next_rc == OCL_PINLIB_STATUS_OK, "recovery GC plan should return an item");
    CopiedGcItem copied{};
    copied.object = gc_object(item);
    copied.target_key = gc_target_key(item);
    copied.reason = item.reason;
    copied.target = item.target;
    ocl_pinlib_gc_plan_close(plan);

    ocl_pinlib_gc_execute_options execute_options{};
    execute_options.version = OCL_PINLIB_ABI_VERSION;
    execute_options.size = sizeof(ocl_pinlib_gc_execute_options);
    execute_options.object = reinterpret_cast<const std::uint8_t*>(copied.object.data());
    execute_options.object_length = copied.object.size();
    execute_options.target_key = reinterpret_cast<const std::uint8_t*>(copied.target_key.data());
    execute_options.target_key_length = copied.target_key.size();
    execute_options.reason = copied.reason;
    execute_options.target = copied.target;
    execute_options.now_ms = now_ms;

    ocl_pinlib_gc_execute_result_v1 result{};
    expect(
      ocl_pinlib_gc_execute_v1(env, &execute_options, &result, error) == OCL_PINLIB_STATUS_OK,
      "recovery GC execute should run"
    );
    if (result.applied) applied_count += 1;
  }
  throw std::runtime_error("recovery GC execution did not converge");
}

void recover_native_store(
  ocl_pinlib_env* env,
  const std::string& prefix,
  std::uint64_t now_ms,
  ocl_pinlib_error* error
) {
  for (std::uint32_t pass = 0; pass < 10; pass += 1) {
    const std::uint32_t locks = cleanup_locks_until_done(env, prefix, now_ms, error);
    const std::uint32_t gc = execute_gc_until_done(env, prefix, now_ms, error);
    if (locks == 0 && gc == 0) return;
  }
  throw std::runtime_error("native store recovery did not converge");
}

void constantsMatchSpec() {
  expect(ocl_pinlib_abi_version() == OCL_PINLIB_ABI_VERSION, "ABI version should match header");
  expect(ocl_pinlib_chunk_size() == (8ull * 1024ull * 1024ull) - 16ull, "chunk size should be 8 MiB minus LMDB overflow header");
  expect(OCL_PINLIB_NATIVE_PIN_PREFIX_V1_SIZE == 48, "native pin prefix should be 48 bytes");
  expect(OCL_PINLIB_NATIVE_LOCK_PREFIX_V1_SIZE == 28, "native lock prefix should be 28 bytes");
  expect(OCL_PINLIB_MIN_LOCK_ID_SIZE == 16, "native lock id minimum should be 128 bits");
  expect(OCL_PINLIB_PIN_STATE_COUNT == 4, "pin state count should match v1 enum");
  expect(OCL_PINLIB_MATERIAL_STATUS_COUNT == 5, "material status count should match v1 enum");
  expect(OCL_PINLIB_MATERIAL_REASON_COUNT == 14, "material reason count should match v1 enum");
  expect(OCL_PINLIB_GC_REASON_COUNT == 9, "GC reason count should match v1 enum");
  expect(OCL_PINLIB_REVERSE_AUDIT_REASON_COUNT == 9, "reverse audit reason count should match v1 enum");
}

void roundTripsChunkedPrefix() {
  ocl_pinlib_pin_prefix_v1 prefix = base_prefix();
  prefix.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
  prefix.header_length = 128;
  prefix.byte_length = 128 + (2 * OCL_PINLIB_CHUNK_SIZE) + 7;
  expect(
    ocl_pinlib_required_chunk_count(prefix.byte_length - prefix.header_length, &prefix.chunk_count, nullptr) ==
      OCL_PINLIB_STATUS_OK,
    "required chunk count should compute"
  );

  const auto value = encode_value(prefix);
  ocl_pinlib_pin_prefix_v1 decoded{};
  ocl_pinlib_error error{};
  expect(
    ocl_pinlib_decode_pin_prefix_v1(value.data(), value.size(), &decoded, &error) == OCL_PINLIB_STATUS_OK,
    "chunked prefix should decode"
  );
  expect(ocl_pinlib_pin_is_contiguous(&decoded) == 1, "chunked flag should round trip");
  expect(decoded.payload_length == (2 * OCL_PINLIB_CHUNK_SIZE) + 7, "chunked payload should be derived");
  expect(decoded.chunk_count == 3, "chunk count should round trip");
  ocl_pinlib_error_clear(&error);
}

void rejectsAsciiVersionShorthand() {
  auto value = encode_value(base_prefix());
  value[3] = static_cast<std::uint8_t>('1');
  ocl_pinlib_pin_prefix_v1 decoded{};
  ocl_pinlib_error error{};
  expect(
    ocl_pinlib_decode_pin_prefix_v1(value.data(), value.size(), &decoded, &error) ==
      OCL_PINLIB_STATUS_UNSUPPORTED,
    "ASCII PIN1 shorthand must not decode as version byte 1"
  );
  expect(error_message(error).find("version") != std::string::npos, "error should mention version");
  ocl_pinlib_error_clear(&error);
}

void rejectsInvalidChunkFacts() {
  ocl_pinlib_pin_prefix_v1 prefix = base_prefix();
  prefix.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
  prefix.chunk_count = 0;
  prefix.byte_length = prefix.header_length;

  std::array<std::uint8_t, OCL_PINLIB_NATIVE_PIN_PREFIX_V1_SIZE> out{};
  ocl_pinlib_error error{};
  expect(
    ocl_pinlib_encode_pin_prefix_v1(&prefix, out.data(), out.size(), &error) ==
      OCL_PINLIB_STATUS_OK,
    "zero-length chunked payload should use zero chunks"
  );
  ocl_pinlib_error_clear(&error);

  prefix.byte_length = prefix.header_length + OCL_PINLIB_CHUNK_SIZE + 1;
  prefix.chunk_count = 1;
  expect(
    ocl_pinlib_encode_pin_prefix_v1(&prefix, out.data(), out.size(), &error) ==
      OCL_PINLIB_STATUS_INVALID_PIN,
    "chunk count must match payload length"
  );
  ocl_pinlib_error_clear(&error);
}

void rejectsNonChunkedPinPrefix() {
  auto value = encode_value(base_prefix());
  value[5] = 9;

  ocl_pinlib_pin_prefix_v1 decoded{};
  ocl_pinlib_error error{};
  expect(
    ocl_pinlib_decode_pin_prefix_v1(value.data(), value.size(), &decoded, &error) ==
      OCL_PINLIB_STATUS_INVALID_PIN,
    "non-chunked native pin should reject"
  );
  expect(error_message(error).find("aggregation") != std::string::npos, "non-aggregation pin error should mention aggregation");
  ocl_pinlib_error_clear(&error);
}

void rejectsUnknownFlagBits() {
  ocl_pinlib_pin_prefix_v1 prefix = base_prefix();
  prefix.flags = 1;
  std::array<std::uint8_t, OCL_PINLIB_NATIVE_PIN_PREFIX_V1_SIZE> out{};
  ocl_pinlib_error error{};
  expect(
    ocl_pinlib_encode_pin_prefix_v1(&prefix, out.data(), out.size(), &error) ==
      OCL_PINLIB_STATUS_INVALID_PIN,
    "unknown flag bits should be rejected"
  );
  ocl_pinlib_error_clear(&error);
}

void roundTripsNativeLock() {
  const std::vector<std::uint8_t> lock_id(16, 0xab);
  const auto value = encode_lock_value(1000, 2000, lock_id);
  expect(value[0] == 'L' && value[1] == 'C' && value[2] == 'K', "native lock magic should be LCK");
  expect(value[3] == 1, "native lock version should be byte 1");

  ocl_pinlib_lock_v1 decoded{};
  ocl_pinlib_error error{};
  expect(
    ocl_pinlib_decode_lock_v1(value.data(), value.size(), 1999, &decoded, &error) ==
      OCL_PINLIB_STATUS_OK,
    "native lock should decode before expiry"
  );
  expect(decoded.created_at_ms == 1000, "lock created timestamp should round trip");
  expect(decoded.expires_at_ms == 2000, "lock expiry timestamp should round trip");
  expect(decoded.lock_id_length == lock_id.size(), "lock id length should round trip");
  expect(std::memcmp(decoded.lock_id, lock_id.data(), lock_id.size()) == 0, "lock id bytes should round trip");
  expect(decoded.body_offset == OCL_PINLIB_NATIVE_LOCK_PREFIX_V1_SIZE + lock_id.size(), "lock body offset should follow lock id");
  expect(decoded.body_length == 0, "lock body should be empty in fixture");
  expect(decoded.is_expired == 0, "lock should not be expired before now reaches expires_at_ms");

  expect(
    ocl_pinlib_decode_lock_v1(value.data(), value.size(), 2000, &decoded, &error) ==
      OCL_PINLIB_STATUS_OK,
    "native lock should decode at expiry"
  );
  expect(decoded.is_expired == 1, "lock should be expired when now reaches expires_at_ms");
  ocl_pinlib_error_clear(&error);
}

void rejectsInvalidLockFacts() {
  const std::vector<std::uint8_t> lock_id(16, 0xab);
  ocl_pinlib_lock_v1 lock{};
  lock.version = OCL_PINLIB_NATIVE_LOCK_HEADER_VERSION;
  lock.size = sizeof(ocl_pinlib_lock_v1);
  lock.created_at_ms = 1000;
  lock.expires_at_ms = 2000;
  lock.lock_id = lock_id.data();
  lock.lock_id_length = lock_id.size();

  std::array<std::uint8_t, OCL_PINLIB_NATIVE_LOCK_PREFIX_V1_SIZE + 16> out{};
  ocl_pinlib_error error{};
  lock.flags = 1;
  expect(
    ocl_pinlib_encode_lock_v1(&lock, out.data(), out.size(), &error) ==
      OCL_PINLIB_STATUS_INVALID_LOCK,
    "unknown native lock flags should reject"
  );
  ocl_pinlib_error_clear(&error);

  lock.flags = 0;
  lock.expires_at_ms = lock.created_at_ms;
  expect(
    ocl_pinlib_encode_lock_v1(&lock, out.data(), out.size(), &error) ==
      OCL_PINLIB_STATUS_INVALID_LOCK,
    "lock expiry must be after creation"
  );
  ocl_pinlib_error_clear(&error);

  const std::vector<std::uint8_t> short_lock_id(15, 0xcd);
  lock.expires_at_ms = 2000;
  lock.lock_id = short_lock_id.data();
  lock.lock_id_length = short_lock_id.size();
  expect(
    ocl_pinlib_encode_lock_v1(&lock, out.data(), out.size(), &error) ==
      OCL_PINLIB_STATUS_INVALID_LOCK,
    "lock id should require at least 128 bits"
  );
  ocl_pinlib_error_clear(&error);
}

void readsNativePinFromLmdbPinsDbi() {
  const auto path = temp_lmdb_path("read-pin");
  const std::string object = "univ:img-2tgyHNggkQqHVmnEG:sq512:srgb";
  ocl_pinlib_pin_prefix_v1 prefix = base_prefix();
  prefix.expires_at_ms = 123456789;
  const auto value = encode_value(prefix);

  try {
    seed_pin_fixture(path, object, value);
    const std::string path_text = path.string();

    ocl_pinlib_env_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_env_options);
    options.path = path_text.c_str();
    options.flags = OCL_PINLIB_ENV_READONLY;

    ocl_pinlib_env* env = nullptr;
    ocl_pinlib_error error{};
    expect(
      ocl_pinlib_env_open(&options, &env, &error) == OCL_PINLIB_STATUS_OK,
      "Pinlib env should open read-only"
    );
    expect(env != nullptr, "Pinlib env handle should be set");

    ocl_pinlib_pin_prefix_v1 decoded{};
    expect(
      ocl_pinlib_read_pin_prefix_v1(env, object.c_str(), &decoded, &error) == OCL_PINLIB_STATUS_OK,
      "Pinlib env should read native pin prefix"
    );
    expect(decoded.byte_length == prefix.byte_length, "LMDB-read byte_length should match");
    expect(decoded.header_length == prefix.header_length, "LMDB-read header_length should match");
    expect(decoded.payload_length == prefix.byte_length - prefix.header_length, "LMDB-read payload length should be derived");
    expect(decoded.expires_at_ms == prefix.expires_at_ms, "LMDB-read expires_at_ms should match");

    expect(
      ocl_pinlib_read_pin_prefix_v1(env, "univ:missing:sq512:srgb", &decoded, &error) ==
        OCL_PINLIB_STATUS_NOT_FOUND,
      "missing pin should return NOT_FOUND"
    );
    expect(error_message(error).find("missing") != std::string::npos, "missing pin error should be descriptive");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void rejectsPopulatedLegacyStoreWithoutRvrs() {
  const auto path = temp_lmdb_path("legacy-no-rvrs");
  const std::string object = "univ:legacy-no-rvrs";
  const auto value = encode_value(base_prefix());

  try {
    seed_legacy_pin_fixture_without_rvrs(path, object, value);
    const std::string path_text = path.string();

    ocl_pinlib_env_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_env_options);
    options.path = path_text.c_str();

    ocl_pinlib_env* env = nullptr;
    ocl_pinlib_error error{};
    expect(
      ocl_pinlib_env_open(&options, &env, &error) == OCL_PINLIB_STATUS_INCOMPLETE,
      "populated legacy store without rvrs should be rejected"
    );
    expect(env == nullptr, "failed legacy open should not return env handle");
    ocl_pinlib_error_clear(&error);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void rejectsLegacyStoreWithOnlyPinsSidecarWithoutRvrs() {
  const auto path = temp_lmdb_path("legacy-sidecar-no-rvrs");
  const std::string lock_object("lock\0legacy-sidecar", 19);
  const std::vector<std::uint8_t> value = { 'l', 'o', 'c', 'k' };

  try {
    seed_legacy_pin_fixture_without_rvrs(path, lock_object, value);
    const std::string path_text = path.string();

    ocl_pinlib_env_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_env_options);
    options.path = path_text.c_str();

    ocl_pinlib_env* env = nullptr;
    ocl_pinlib_error error{};
    expect(
      ocl_pinlib_env_open(&options, &env, &error) == OCL_PINLIB_STATUS_INCOMPLETE,
      "legacy store with only pins sidecars but no rvrs should be rejected"
    );
    expect(env == nullptr, "failed legacy sidecar open should not return env handle");
    ocl_pinlib_error_clear(&error);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void inspectsCompleteChunkedMaterial() {
  const auto path = temp_lmdb_path("inspect-chunked");
  const std::string object = "univ:img-complete-chunked:sq2048:srgb";
  const std::vector<std::uint8_t> head(128, 0x48);
  std::vector<std::vector<std::uint8_t>> chunks;
  chunks.emplace_back(static_cast<std::size_t>(OCL_PINLIB_CHUNK_SIZE), 0x31);
  chunks.emplace_back(7, 0x32);

  ocl_pinlib_pin_prefix_v1 prefix = base_prefix();
  prefix.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
  prefix.header_length = static_cast<std::uint32_t>(head.size());
  prefix.byte_length = head.size() + OCL_PINLIB_CHUNK_SIZE + chunks[1].size();
  expect(
    ocl_pinlib_required_chunk_count(prefix.byte_length - prefix.header_length, &prefix.chunk_count, nullptr) ==
      OCL_PINLIB_STATUS_OK,
    "chunked fixture chunk count should compute"
  );
  const auto pin = encode_value(prefix);

  try {
    seed_material_fixture(path, object, pin, &head, chunks);
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_readonly_env(path, &error);

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "complete chunked material should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_COMPLETE, "chunked material should be complete");
    expect(inspected.reason == OCL_PINLIB_MATERIAL_REASON_NONE, "complete chunked material should have no reason");
    expect(inspected.is_contiguous == 1, "chunked inspect should report chunked");
    expect(inspected.checked_chunk_count == 2, "chunked inspect should check both chunks");
    expect(inspected.payload_bytes_present == OCL_PINLIB_CHUNK_SIZE + 7, "chunked bytes present should match");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void reportsMissingHeadAndChunkAsIncomplete() {
  const auto path = temp_lmdb_path("inspect-incomplete-chunked");
  const std::string missing_head = "univ:inspect-incomplete-a:sq2048:srgb";
  const std::string missing_chunk = "univ:inspect-incomplete-b:sq2048:srgb";
  const std::vector<std::uint8_t> head(29, 0x48);
  std::vector<std::vector<std::uint8_t>> chunks;
  chunks.emplace_back(static_cast<std::size_t>(OCL_PINLIB_CHUNK_SIZE), 0x31);

  ocl_pinlib_pin_prefix_v1 missing_head_prefix = base_prefix();
  missing_head_prefix.header_length = static_cast<std::uint32_t>(head.size());
  missing_head_prefix.byte_length = head.size() + chunks[0].size();
  expect(
    ocl_pinlib_required_chunk_count(
      missing_head_prefix.byte_length - missing_head_prefix.header_length,
      &missing_head_prefix.chunk_count,
      nullptr
    ) == OCL_PINLIB_STATUS_OK,
    "missing-head chunk count should compute"
  );

  ocl_pinlib_pin_prefix_v1 missing_chunk_prefix = base_prefix();
  missing_chunk_prefix.header_length = static_cast<std::uint32_t>(head.size());
  missing_chunk_prefix.byte_length = head.size() + OCL_PINLIB_CHUNK_SIZE + 7;
  expect(
    ocl_pinlib_required_chunk_count(
      missing_chunk_prefix.byte_length - missing_chunk_prefix.header_length,
      &missing_chunk_prefix.chunk_count,
      nullptr
    ) == OCL_PINLIB_STATUS_OK,
    "missing-chunk chunk count should compute"
  );

  try {
    seed_material_fixture(path, missing_head, encode_value(missing_head_prefix), nullptr, chunks);
    seed_material_fixture(path, missing_chunk, encode_value(missing_chunk_prefix), &head, chunks);

    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_readonly_env(path, &error);

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, missing_head.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "missing-head material should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_INCOMPLETE, "missing-head material should be incomplete");
    expect(inspected.reason == OCL_PINLIB_MATERIAL_REASON_MISSING_HEAD, "missing-head reason should be set");
    expect(inspected.checked_chunk_count == 0, "missing-head inspect should not scan chunks");

    expect(
      ocl_pinlib_inspect_material_v1(env, missing_chunk.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "missing-chunk material should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_INCOMPLETE, "missing-chunk material should be incomplete");
    expect(inspected.reason == OCL_PINLIB_MATERIAL_REASON_MISSING_CHUNK, "missing-chunk reason should be set");
    expect(inspected.checked_chunk_count == 1, "missing-chunk inspect should check existing chunks first");
    expect(inspected.problem_chunk_number == 1, "missing-chunk inspect should identify the absent chunk");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void readsChunkedMaterialAcrossChunkBoundary() {
  const auto path = temp_lmdb_path("read-chunk-boundary");
  const std::string object = "univ:img-read-chunked:sq2048:srgb";
  const std::vector<std::uint8_t> head(17, 0x48);
  std::vector<std::vector<std::uint8_t>> chunks;
  chunks.emplace_back(static_cast<std::size_t>(OCL_PINLIB_CHUNK_SIZE), 0x31);
  chunks.emplace_back(19, 0x32);

  ocl_pinlib_pin_prefix_v1 prefix = base_prefix();
  prefix.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
  prefix.header_length = static_cast<std::uint32_t>(head.size());
  prefix.byte_length = head.size() + OCL_PINLIB_CHUNK_SIZE + chunks[1].size();
  expect(
    ocl_pinlib_required_chunk_count(prefix.byte_length - prefix.header_length, &prefix.chunk_count, nullptr) ==
      OCL_PINLIB_STATUS_OK,
    "chunked read fixture chunk count should compute"
  );
  const auto pin = encode_value(prefix);

  try {
    seed_material_fixture(path, object, pin, &head, chunks);
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_readonly_env(path, &error);

    std::array<std::uint8_t, 16> buffer{};
    ocl_pinlib_material_read_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_material_read_options);
    options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    options.object_length = object.size();
    options.offset = head.size() + OCL_PINLIB_CHUNK_SIZE - 5;
    options.out = buffer.data();
    options.out_length = buffer.size();

    ocl_pinlib_material_read_result_v1 result{};
    expect(
      ocl_pinlib_read_material_range_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "chunked material range read should succeed across chunk boundary"
    );
    expect(result.bytes_read == buffer.size(), "chunked boundary read should fill caller buffer");
    expect(result.is_contiguous == 1, "chunked boundary read should report contiguous aggregation");
    expect(result.done == 0, "chunked boundary read should not finish while bytes remain");
    for (std::size_t index = 0; index < 5; index += 1) {
      expect(buffer[index] == 0x31, "chunked boundary read should copy tail of first chunk");
    }
    for (std::size_t index = 5; index < buffer.size(); index += 1) {
      expect(buffer[index] == 0x32, "chunked boundary read should copy head of second chunk");
    }

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void publishesAndReadsSpanMaterial() {
  const auto path = temp_lmdb_path("span");
  const std::string source_object = "univ:byt-span";
  const std::string image_object = "glob:img-span:rev-pinlib-span:native";
  const std::vector<std::uint8_t> source_head = { 's', 'r', 'c', '-' };
  const std::vector<std::uint8_t> source_payload = {
    'a', 'l', 'p', 'h', 'a',
    'I', 'M', 'A', 'G', 'E', '_', 'B', 'Y', 'T', 'E', 'S',
    'o', 'm', 'e', 'g', 'a'
  };
  const std::vector<std::uint8_t> image_head = { 'i', 'm', 'g', '-' };
  const std::uint64_t source_offset = 5;
  const std::uint64_t source_length = 16;
  const std::uint64_t payload_length = 11;
  const std::vector<std::uint8_t> lock_id(16, 0xcd);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options source_options{};
    source_options.version = OCL_PINLIB_ABI_VERSION;
    source_options.size = sizeof(ocl_pinlib_blob_commit_options);
    source_options.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    source_options.object_length = source_object.size();
    source_options.head = source_head.data();
    source_options.head_length = source_head.size();
    source_options.payload = source_payload.data();
    source_options.payload_length = source_payload.size();
    source_options.lock_id = lock_id.data();
    source_options.lock_id_length = lock_id.size();
    source_options.now_ms = 1000;
    source_options.pin_created_at_ms = 1000;
    source_options.pin_updated_at_ms = 1001;
    source_options.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 source_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &source_options, &source_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "source bytenode commit should succeed"
    );

    ocl_pinlib_span_publish_options publish_options{};
    publish_options.version = OCL_PINLIB_ABI_VERSION;
    publish_options.size = sizeof(ocl_pinlib_span_publish_options);
    publish_options.object = reinterpret_cast<const std::uint8_t*>(image_object.data());
    publish_options.object_length = image_object.size();
    publish_options.head = image_head.data();
    publish_options.head_length = image_head.size();
    publish_options.source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    publish_options.source_object_length = source_object.size();
    publish_options.source_offset = source_offset;
    publish_options.source_length = source_length;
    publish_options.payload_length = payload_length;
    publish_options.lock_id = lock_id.data();
    publish_options.lock_id_length = lock_id.size();
    publish_options.now_ms = 3000;
    publish_options.pin_created_at_ms = 3000;
    publish_options.pin_updated_at_ms = 3001;
    publish_options.lock_expires_at_ms = 4000;
    ocl_pinlib_span_publish_result_v1 publish_result{};
    expect(
      ocl_pinlib_publish_span_material_v1(env, &publish_options, &publish_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "span material publish should succeed"
    );
    expect(publish_result.payload_length == payload_length, "span publish should report logical payload length");
    expect(publish_result.pin_value_length > OCL_PINLIB_NATIVE_PIN_PREFIX_V1_SIZE + 1, "span pin should have aggregation body");

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, image_object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "span material should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_COMPLETE, "span material should be complete");
    expect(inspected.is_contiguous == 0, "span material should not report contiguous aggregation");
    expect(inspected.is_span == 1, "span material should report span aggregation");
    expect(inspected.aggregation == OCL_PINLIB_AGGREGATION_SPAN, "span aggregation value should round trip");
    expect(inspected.payload_length == payload_length, "span inspect should report logical payload length");
    expect(inspected.payload_bytes_present == payload_length, "span inspect should report logical payload bytes");
    expect(inspected.source_offset == source_offset, "span inspect should report source offset");
    expect(inspected.source_length == source_length, "span inspect should report source envelope length");

    std::vector<std::uint8_t> read(image_head.size() + payload_length);
    ocl_pinlib_material_read_options read_options{};
    read_options.version = OCL_PINLIB_ABI_VERSION;
    read_options.size = sizeof(ocl_pinlib_material_read_options);
    read_options.object = reinterpret_cast<const std::uint8_t*>(image_object.data());
    read_options.object_length = image_object.size();
    read_options.out = read.data();
    read_options.out_length = read.size();
    ocl_pinlib_material_read_result_v1 read_result{};
    expect(
      ocl_pinlib_read_material_range_v1(env, &read_options, &read_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "span material read should succeed"
    );
    std::vector<std::uint8_t> expected = image_head;
    expected.insert(
      expected.end(),
      source_payload.begin() + static_cast<std::ptrdiff_t>(source_offset),
      source_payload.begin() + static_cast<std::ptrdiff_t>(source_offset + payload_length)
    );
    expect(read == expected, "span material read should return target head plus logical source payload slice");
    expect(read_result.is_span == 1, "span read should report aggregation");

    expect(
      ocl_pinlib_publish_span_material_v1(env, &publish_options, &publish_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "identical duplicate span publish should be a successful no-op"
    );
    expect(publish_result.payload_length == payload_length, "identical duplicate span publish should report existing payload length");

    publish_options.source_offset = 0;
    publish_options.source_length = 5;
    publish_options.payload_length = 5;
    expect(
      ocl_pinlib_publish_span_material_v1(env, &publish_options, &publish_result, &error) ==
        OCL_PINLIB_STATUS_ALREADY_EXISTS,
      "conflicting duplicate span publish should be rejected"
    );
    ocl_pinlib_error_clear(&error);
    std::fill(read.begin(), read.end(), 0);
    expect(
      ocl_pinlib_read_material_range_v1(env, &read_options, &read_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "span material should still read after conflicting duplicate"
    );
    expect(read == expected, "conflicting duplicate span should not replace existing material bytes");

    ocl_pinlib_material_delete_options delete_source{};
    delete_source.version = OCL_PINLIB_ABI_VERSION;
    delete_source.size = sizeof(ocl_pinlib_material_delete_options);
    delete_source.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    delete_source.object_length = source_object.size();
    delete_source.is_contiguous = 1;
    delete_source.chunk_count = 1;
    delete_source.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
    ocl_pinlib_material_delete_result_v1 delete_result{};
    expect(
      ocl_pinlib_delete_material_v1(env, &delete_source, &delete_result, &error) ==
        OCL_PINLIB_STATUS_REFERENCED,
      "source delete should be blocked while span material references it"
    );
    ocl_pinlib_error_clear(&error);

    ocl_pinlib_material_delete_options delete_image{};
    delete_image.version = OCL_PINLIB_ABI_VERSION;
    delete_image.size = sizeof(ocl_pinlib_material_delete_options);
    delete_image.object = reinterpret_cast<const std::uint8_t*>(image_object.data());
    delete_image.object_length = image_object.size();
    delete_image.aggregation = OCL_PINLIB_AGGREGATION_SPAN;
    expect(
      ocl_pinlib_delete_material_v1(env, &delete_image, &delete_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "span target delete should succeed"
    );
    expect(delete_result.deleted_pin == 1, "span target delete should remove pin");
    expect(delete_result.deleted_head == 1, "span target delete should remove head");
    expect(delete_result.deleted_chunk_count == 0, "span target delete should not remove source chunks");

    expect(
      ocl_pinlib_delete_material_v1(env, &delete_source, &delete_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "source delete should succeed after span target is gone"
    );
    expect(delete_result.deleted_chunk_count == 1, "source delete should remove source chunk after target delete");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void publishesSpanMaterialBatch() {
  const auto path = temp_lmdb_path("span-batch");
  const std::string source_object = "univ:byt-span-batch";
  const std::string image_a = "glob:img-span-batch-a:rev-pinlib-span:native";
  const std::string image_b = "glob:img-span-batch-b:rev-pinlib-span:native";
  const std::string image_missing = "glob:img-span-batch-missing:rev-pinlib-span:native";
  const std::string image_locked = "glob:img-span-batch-locked:rev-pinlib-span:native";
  const std::string missing_source = "univ:byt-span-batch-missing";
  const std::vector<std::uint8_t> source_head = { 's', 'r', 'c', '-' };
  const std::vector<std::uint8_t> source_payload = {
    '0', '1', '2', '3', '4', '5', '6', '7',
    '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'
  };
  const std::vector<std::uint8_t> head_a = { 'i', 'm', 'a' };
  const std::vector<std::uint8_t> head_b = { 'i', 'm', 'b' };
  const std::vector<std::uint8_t> lock_id(16, 0x5a);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options source_options{};
    source_options.version = OCL_PINLIB_ABI_VERSION;
    source_options.size = sizeof(ocl_pinlib_blob_commit_options);
    source_options.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    source_options.object_length = source_object.size();
    source_options.head = source_head.data();
    source_options.head_length = source_head.size();
    source_options.payload = source_payload.data();
    source_options.payload_length = source_payload.size();
    source_options.lock_id = lock_id.data();
    source_options.lock_id_length = lock_id.size();
    source_options.now_ms = 1000;
    source_options.pin_created_at_ms = 1000;
    source_options.pin_updated_at_ms = 1001;
    source_options.lock_expires_at_ms = 3000;
    ocl_pinlib_blob_commit_result_v1 source_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &source_options, &source_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "span batch source commit should succeed"
    );

    ocl_pinlib_span_publish_options items[2]{};
    items[0].version = OCL_PINLIB_ABI_VERSION;
    items[0].size = sizeof(ocl_pinlib_span_publish_options);
    items[0].object = reinterpret_cast<const std::uint8_t*>(image_a.data());
    items[0].object_length = image_a.size();
    items[0].head = head_a.data();
    items[0].head_length = head_a.size();
    items[0].source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    items[0].source_object_length = source_object.size();
    items[0].source_offset = 2;
    items[0].source_length = 7;
    items[0].payload_length = 5;
    items[0].lock_id = lock_id.data();
    items[0].lock_id_length = lock_id.size();
    items[0].now_ms = 4000;
    items[0].pin_created_at_ms = 4000;
    items[0].pin_updated_at_ms = 4001;
    items[0].lock_expires_at_ms = 5000;
    items[1] = items[0];
    items[1].object = reinterpret_cast<const std::uint8_t*>(image_b.data());
    items[1].object_length = image_b.size();
    items[1].head = head_b.data();
    items[1].head_length = head_b.size();
    items[1].source_offset = 9;
    items[1].source_length = 4;
    items[1].payload_length = 4;

    ocl_pinlib_span_publish_result_v1 results[2]{};
    ocl_pinlib_span_publish_batch_options batch{};
    batch.version = OCL_PINLIB_ABI_VERSION;
    batch.size = sizeof(ocl_pinlib_span_publish_batch_options);
    batch.items = items;
    batch.item_count = 2;
    batch.results = results;
    batch.results_count = 2;
    ocl_pinlib_span_publish_batch_result_v1 batch_result{};
    expect(
      ocl_pinlib_publish_span_material_batch_v1(env, &batch, &batch_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "span batch publish should succeed"
    );
    expect(batch_result.item_count == 2, "span batch should report item count");
    expect(batch_result.published_count == 2, "span batch should publish fresh items");
    expect(batch_result.existing_count == 0, "fresh span batch should not report existing items");
    expect(results[0].payload_length == 5, "first span batch result should report payload length");
    expect(results[1].payload_length == 4, "second span batch result should report payload length");

    for (const auto& object : { image_a, image_b }) {
      ocl_pinlib_material_inspect_v1 inspected{};
      expect(
        ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
          OCL_PINLIB_STATUS_OK,
        "span batch material should inspect"
      );
      expect(inspected.status == OCL_PINLIB_MATERIAL_COMPLETE, "span batch material should be complete");
      expect(inspected.is_span == 1, "span batch material should inspect as span");
    }
    expect(collect_reverse_audit(env, "", &error).empty(), "span batch reverse index should audit cleanly");

    expect(
      ocl_pinlib_publish_span_material_batch_v1(env, &batch, &batch_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "duplicate span batch should be a successful no-op"
    );
    expect(batch_result.published_count == 0, "duplicate span batch should not publish fresh items");
    expect(batch_result.existing_count == 2, "duplicate span batch should report existing items");

    ocl_pinlib_span_publish_options missing_item = items[0];
    missing_item.object = reinterpret_cast<const std::uint8_t*>(image_missing.data());
    missing_item.object_length = image_missing.size();
    missing_item.source_object = reinterpret_cast<const std::uint8_t*>(missing_source.data());
    missing_item.source_object_length = missing_source.size();
    batch.items = &missing_item;
    batch.item_count = 1;
    batch.results = results;
    batch.results_count = 1;
    expect(
      ocl_pinlib_publish_span_material_batch_v1(env, &batch, &batch_result, &error) ==
        OCL_PINLIB_STATUS_NOT_FOUND,
      "span batch should reject missing source"
    );
    ocl_pinlib_error_clear(&error);

    ocl_pinlib_material_write_begin_options begin_options{};
    begin_options.version = OCL_PINLIB_ABI_VERSION;
    begin_options.size = sizeof(ocl_pinlib_material_write_begin_options);
    begin_options.object = reinterpret_cast<const std::uint8_t*>(image_locked.data());
    begin_options.object_length = image_locked.size();
    begin_options.head = head_a.data();
    begin_options.head_length = head_a.size();
    begin_options.lock_id = lock_id.data();
    begin_options.lock_id_length = lock_id.size();
    begin_options.now_ms = 6000;
    begin_options.pin_created_at_ms = 6000;
    begin_options.pin_updated_at_ms = 6001;
    begin_options.lock_expires_at_ms = 9000;
    ocl_pinlib_material_write* write = nullptr;
    ocl_pinlib_material_write_begin_result_v1 begin_result{};
    expect(
      ocl_pinlib_material_write_begin(env, &begin_options, &write, &begin_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "span batch lock fixture should begin"
    );
    ocl_pinlib_span_publish_options locked_item = items[0];
    locked_item.object = reinterpret_cast<const std::uint8_t*>(image_locked.data());
    locked_item.object_length = image_locked.size();
    locked_item.now_ms = 7000;
    locked_item.pin_created_at_ms = 7000;
    locked_item.pin_updated_at_ms = 7001;
    locked_item.lock_expires_at_ms = 9000;
    batch.items = &locked_item;
    expect(
      ocl_pinlib_publish_span_material_batch_v1(env, &batch, &batch_result, &error) ==
        OCL_PINLIB_STATUS_LOCKED,
      "span batch should reject an active object lock"
    );
    ocl_pinlib_error_clear(&error);
    ocl_pinlib_material_write_abort_options abort_options{};
    abort_options.version = OCL_PINLIB_ABI_VERSION;
    abort_options.size = sizeof(ocl_pinlib_material_write_abort_options);
    abort_options.now_ms = 7001;
    ocl_pinlib_material_write_abort_result_v1 abort_result{};
    expect(
      ocl_pinlib_material_write_abort(write, &abort_options, &abort_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "span batch lock fixture should abort"
    );

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_material_write_close(write);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void publishesAndReadsLinkedMaterial() {
  const auto path = temp_lmdb_path("linked");
  const std::string source_object = "univ:byt-linked";
  const std::string image_object = "glob:img-linked:rev-pinlib-linked:native";
  const std::vector<std::uint8_t> source_head = { 's', 'r', 'c', '-' };
  const std::vector<std::uint8_t> source_payload = { 'l', 'i', 'n', 'k', 'e', 'd', '-', 'b', 'y', 't', 'e', 's' };
  const std::vector<std::uint8_t> image_head = { 'i', 'm', 'g', '-' };
  const std::vector<std::uint8_t> lock_id(16, 0xce);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options source_options{};
    source_options.version = OCL_PINLIB_ABI_VERSION;
    source_options.size = sizeof(ocl_pinlib_blob_commit_options);
    source_options.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    source_options.object_length = source_object.size();
    source_options.head = source_head.data();
    source_options.head_length = source_head.size();
    source_options.payload = source_payload.data();
    source_options.payload_length = source_payload.size();
    source_options.lock_id = lock_id.data();
    source_options.lock_id_length = lock_id.size();
    source_options.now_ms = 1000;
    source_options.pin_created_at_ms = 1000;
    source_options.pin_updated_at_ms = 1001;
    source_options.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 source_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &source_options, &source_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "linked source bytenode commit should succeed"
    );

    ocl_pinlib_linked_publish_options publish_options{};
    publish_options.version = OCL_PINLIB_ABI_VERSION;
    publish_options.size = sizeof(ocl_pinlib_linked_publish_options);
    publish_options.object = reinterpret_cast<const std::uint8_t*>(image_object.data());
    publish_options.object_length = image_object.size();
    publish_options.head = image_head.data();
    publish_options.head_length = image_head.size();
    publish_options.source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    publish_options.source_object_length = source_object.size();
    publish_options.lock_id = lock_id.data();
    publish_options.lock_id_length = lock_id.size();
    publish_options.now_ms = 3000;
    publish_options.pin_created_at_ms = 3000;
    publish_options.pin_updated_at_ms = 3001;
    publish_options.lock_expires_at_ms = 4000;
    ocl_pinlib_linked_publish_result_v1 publish_result{};
    expect(
      ocl_pinlib_publish_linked_material_v1(env, &publish_options, &publish_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "linked material publish should succeed"
    );
    expect(publish_result.payload_length == source_payload.size(), "linked publish should report source payload length");
    expect(publish_result.pin_value_length > OCL_PINLIB_NATIVE_PIN_PREFIX_V1_SIZE + 1, "linked pin should have aggregation body");

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, image_object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "linked material should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_COMPLETE, "linked material should be complete");
    expect(inspected.is_contiguous == 0, "linked material should not report contiguous aggregation");
    expect(inspected.is_span == 0, "linked material should not report span aggregation");
    expect(inspected.is_linked == 1, "linked material should report linked aggregation");
    expect(inspected.aggregation == OCL_PINLIB_AGGREGATION_LINKED, "linked aggregation value should round trip");
    expect(inspected.payload_bytes_present == source_payload.size(), "linked inspect should report payload bytes");
    expect(inspected.source_offset == 0, "linked inspect should report zero source offset");
    expect(inspected.source_length == source_payload.size(), "linked inspect should report source payload length");

    std::vector<std::uint8_t> read(image_head.size() + source_payload.size());
    ocl_pinlib_material_read_options read_options{};
    read_options.version = OCL_PINLIB_ABI_VERSION;
    read_options.size = sizeof(ocl_pinlib_material_read_options);
    read_options.object = reinterpret_cast<const std::uint8_t*>(image_object.data());
    read_options.object_length = image_object.size();
    read_options.out = read.data();
    read_options.out_length = read.size();
    ocl_pinlib_material_read_result_v1 read_result{};
    expect(
      ocl_pinlib_read_material_range_v1(env, &read_options, &read_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "linked material read should succeed"
    );
    std::vector<std::uint8_t> expected = image_head;
    expected.insert(expected.end(), source_payload.begin(), source_payload.end());
    expect(read == expected, "linked material read should return target head plus whole source payload");
    expect(read_result.is_linked == 1, "linked read should report aggregation");

    ocl_pinlib_material_delete_options delete_source{};
    delete_source.version = OCL_PINLIB_ABI_VERSION;
    delete_source.size = sizeof(ocl_pinlib_material_delete_options);
    delete_source.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    delete_source.object_length = source_object.size();
    delete_source.is_contiguous = 1;
    delete_source.chunk_count = 1;
    delete_source.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
    ocl_pinlib_material_delete_result_v1 delete_result{};
    expect(
      ocl_pinlib_delete_material_v1(env, &delete_source, &delete_result, &error) ==
        OCL_PINLIB_STATUS_REFERENCED,
      "source delete should be blocked while linked material references it"
    );
    ocl_pinlib_error_clear(&error);

    ocl_pinlib_material_delete_options delete_image{};
    delete_image.version = OCL_PINLIB_ABI_VERSION;
    delete_image.size = sizeof(ocl_pinlib_material_delete_options);
    delete_image.object = reinterpret_cast<const std::uint8_t*>(image_object.data());
    delete_image.object_length = image_object.size();
    delete_image.aggregation = OCL_PINLIB_AGGREGATION_LINKED;
    expect(
      ocl_pinlib_delete_material_v1(env, &delete_image, &delete_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "linked target delete should succeed"
    );
    expect(delete_result.deleted_pin == 1, "linked target delete should remove pin");
    expect(delete_result.deleted_head == 1, "linked target delete should remove head");
    expect(delete_result.deleted_chunk_count == 0, "linked target delete should not remove source chunks");

    expect(
      ocl_pinlib_delete_material_v1(env, &delete_source, &delete_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "source delete should succeed after linked target is gone"
    );
    expect(delete_result.deleted_chunk_count == 1, "source delete should remove source chunk after target delete");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void prunesStaleReverseEntriesDuringSourceDelete() {
  const auto path = temp_lmdb_path("rvrs-stale-delete");
  const std::string source_object = "univ:byt-rvrs-stale";
  const std::string missing_target = "glob:img-rvrs-stale:rev-missing:native";
  const std::vector<std::uint8_t> head = { 's', 'r', 'c' };
  const std::vector<std::uint8_t> payload = { 'p', 'a', 'y', 'l', 'o', 'a', 'd' };
  const std::vector<std::uint8_t> lock_id(16, 0xd1);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);
    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    commit.object_length = source_object.size();
    commit.head = head.data();
    commit.head_length = head.size();
    commit.payload = payload.data();
    commit.payload_length = payload.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "stale rvrs source commit should succeed"
    );
    ocl_pinlib_env_close(env);

    seed_reverse_fixture(path, source_object, missing_target);
    env = open_writable_env(path, &error);

    ocl_pinlib_material_delete_options del{};
    del.version = OCL_PINLIB_ABI_VERSION;
    del.size = sizeof(ocl_pinlib_material_delete_options);
    del.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    del.object_length = source_object.size();
    del.is_contiguous = 1;
    del.chunk_count = 1;
    del.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
    ocl_pinlib_material_delete_result_v1 delete_result{};
    expect(
      ocl_pinlib_delete_material_v1(env, &del, &delete_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "source delete should prune stale rvrs entry"
    );
    expect(delete_result.deleted_pin == 1, "stale rvrs source delete should remove pin");
    expect(delete_result.deleted_chunk_count == 1, "stale rvrs source delete should remove chunk");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void staleReverseEntriesDoNotHideLiveDependants() {
  const auto path = temp_lmdb_path("rvrs-stale-live");
  const std::string source_object = "univ:byt-rvrs-stale-live";
  const std::string stale_target_a = "glob:img-rvrs-stale-live:a-missing:native";
  const std::string stale_target_b = "glob:img-rvrs-stale-live:b-missing:native";
  const std::string live_target = "glob:img-rvrs-stale-live:z-live:native";
  const std::vector<std::uint8_t> head = { 's', 'r', 'c' };
  const std::vector<std::uint8_t> payload = { 'p', 'a', 'y', 'l', 'o', 'a', 'd' };
  const std::vector<std::uint8_t> live_head = { 'l', 'i', 'v', 'e' };
  const std::vector<std::uint8_t> lock_id(16, 0xd4);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);
    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    commit.object_length = source_object.size();
    commit.head = head.data();
    commit.head_length = head.size();
    commit.payload = payload.data();
    commit.payload_length = payload.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "stale/live source commit should succeed"
    );

    ocl_pinlib_span_publish_options span{};
    span.version = OCL_PINLIB_ABI_VERSION;
    span.size = sizeof(ocl_pinlib_span_publish_options);
    span.object = reinterpret_cast<const std::uint8_t*>(live_target.data());
    span.object_length = live_target.size();
    span.head = live_head.data();
    span.head_length = live_head.size();
    span.source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    span.source_object_length = source_object.size();
    span.source_offset = 0;
    span.source_length = payload.size();
    span.lock_id = lock_id.data();
    span.lock_id_length = lock_id.size();
    span.now_ms = 2000;
    span.pin_created_at_ms = 2000;
    span.pin_updated_at_ms = 2001;
    span.lock_expires_at_ms = 3000;
    ocl_pinlib_span_publish_result_v1 span_result{};
    expect(
      ocl_pinlib_publish_span_material_v1(env, &span, &span_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "live dependent span publish should succeed"
    );
    ocl_pinlib_env_close(env);

    seed_reverse_fixture(path, source_object, stale_target_a);
    seed_reverse_fixture(path, source_object, stale_target_b);
    env = open_writable_env(path, &error);

    ocl_pinlib_material_delete_options del{};
    del.version = OCL_PINLIB_ABI_VERSION;
    del.size = sizeof(ocl_pinlib_material_delete_options);
    del.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    del.object_length = source_object.size();
    del.is_contiguous = 1;
    del.chunk_count = 1;
    del.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
    ocl_pinlib_material_delete_result_v1 delete_result{};
    expect(
      ocl_pinlib_delete_material_v1(env, &del, &delete_result, &error) ==
        OCL_PINLIB_STATUS_REFERENCED,
      "source delete should still see live dependant after pruning stale rvrs duplicates"
    );
    ocl_pinlib_error_clear(&error);

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, source_object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "stale/live source inspect should succeed"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_COMPLETE, "live dependant should keep source material present");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void reverseAuditReportsNoRowsForHealthyIndex() {
  const auto path = temp_lmdb_path("rvrs-audit-clean");
  const std::string source_object = "univ:byt-audit-clean";
  const std::string target_object = "glob:img-audit-clean:rev-span:native";
  const std::vector<std::uint8_t> source_head = { 's' };
  const std::vector<std::uint8_t> source_payload = { '0', '1', '2', '3' };
  const std::vector<std::uint8_t> target_head = { 't' };
  const std::vector<std::uint8_t> lock_id(16, 0xa1);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    commit.object_length = source_object.size();
    commit.head = source_head.data();
    commit.head_length = source_head.size();
    commit.payload = source_payload.data();
    commit.payload_length = source_payload.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "audit clean source commit should succeed"
    );

    ocl_pinlib_span_publish_options span{};
    span.version = OCL_PINLIB_ABI_VERSION;
    span.size = sizeof(ocl_pinlib_span_publish_options);
    span.object = reinterpret_cast<const std::uint8_t*>(target_object.data());
    span.object_length = target_object.size();
    span.head = target_head.data();
    span.head_length = target_head.size();
    span.source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    span.source_object_length = source_object.size();
    span.source_offset = 1;
    span.source_length = 2;
    span.lock_id = lock_id.data();
    span.lock_id_length = lock_id.size();
    span.now_ms = 2000;
    span.pin_created_at_ms = 2000;
    span.pin_updated_at_ms = 2001;
    span.lock_expires_at_ms = 3000;
    ocl_pinlib_span_publish_result_v1 span_result{};
    expect(
      ocl_pinlib_publish_span_material_v1(env, &span, &span_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "audit clean span publish should succeed"
    );

    const auto items = collect_reverse_audit(env, "", &error);
    expect(items.empty(), "healthy reverse index should audit cleanly");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void reverseAuditReportsMissingStaleAndWrongSourceRefs() {
  const auto path = temp_lmdb_path("rvrs-audit-index");
  const std::string source_object = "univ:byt-audit-index";
  const std::string other_source = "univ:byt-audit-other";
  const std::string missing_edge_target = "glob:img-audit-index:missing:native";
  const std::string wrong_source_target = "glob:img-audit-index:wrong:native";
  const std::string stale_target = "glob:img-audit-index:stale:native";
  const std::string malformed_target = "glob:img-audit-index:malformed:native";
  const std::vector<std::uint8_t> source_head = { 's' };
  const std::vector<std::uint8_t> source_payload = { '0', '1', '2', '3' };
  const std::vector<std::uint8_t> target_head = { 't' };
  const std::vector<std::uint8_t> lock_id(16, 0xa2);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    commit.object_length = source_object.size();
    commit.head = source_head.data();
    commit.head_length = source_head.size();
    commit.payload = source_payload.data();
    commit.payload_length = source_payload.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "audit index source commit should succeed"
    );
    commit.object = reinterpret_cast<const std::uint8_t*>(other_source.data());
    commit.object_length = other_source.size();
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "audit index other source commit should succeed"
    );

    ocl_pinlib_span_publish_options span{};
    span.version = OCL_PINLIB_ABI_VERSION;
    span.size = sizeof(ocl_pinlib_span_publish_options);
    span.head = target_head.data();
    span.head_length = target_head.size();
    span.source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    span.source_object_length = source_object.size();
    span.source_offset = 0;
    span.source_length = source_payload.size();
    span.lock_id = lock_id.data();
    span.lock_id_length = lock_id.size();
    span.now_ms = 2000;
    span.pin_created_at_ms = 2000;
    span.pin_updated_at_ms = 2001;
    span.lock_expires_at_ms = 3000;
    ocl_pinlib_span_publish_result_v1 span_result{};
    span.object = reinterpret_cast<const std::uint8_t*>(missing_edge_target.data());
    span.object_length = missing_edge_target.size();
    expect(
      ocl_pinlib_publish_span_material_v1(env, &span, &span_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "audit missing-edge target publish should succeed"
    );
    span.object = reinterpret_cast<const std::uint8_t*>(wrong_source_target.data());
    span.object_length = wrong_source_target.size();
    expect(
      ocl_pinlib_publish_span_material_v1(env, &span, &span_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "audit wrong-source target publish should succeed"
    );
    ocl_pinlib_env_close(env);

    delete_reverse_fixture(path, source_object, missing_edge_target);
    seed_reverse_fixture(path, other_source, wrong_source_target);
    seed_reverse_fixture(path, source_object, stale_target);
    ocl_pinlib_pin_prefix_v1 malformed_prefix = base_prefix();
    malformed_prefix.aggregation = OCL_PINLIB_AGGREGATION_LINKED;
    malformed_prefix.header_length = static_cast<std::uint32_t>(target_head.size());
    malformed_prefix.byte_length = target_head.size() + source_payload.size();
    malformed_prefix.chunk_count = 0;
    seed_material_fixture(path, malformed_target, encode_value(malformed_prefix), &target_head, {});
    env = open_writable_env(path, &error);

    const auto items = collect_reverse_audit(env, "", &error);
    bool saw_missing = false;
    bool saw_stale = false;
    bool saw_wrong = false;
    bool saw_malformed = false;
    for (const auto& item : items) {
      if (item.reason == OCL_PINLIB_REVERSE_AUDIT_REASON_MISSING_REF &&
          item.source == source_object &&
          item.target == missing_edge_target) {
        saw_missing = true;
      }
      if (item.reason == OCL_PINLIB_REVERSE_AUDIT_REASON_STALE_REF &&
          item.indexed_source == source_object &&
          item.indexed_target == stale_target) {
        saw_stale = true;
      }
      if (item.reason == OCL_PINLIB_REVERSE_AUDIT_REASON_WRONG_SOURCE &&
          item.source == source_object &&
          item.indexed_source == other_source &&
          item.target == wrong_source_target) {
        saw_wrong = true;
      }
      if (item.reason == OCL_PINLIB_REVERSE_AUDIT_REASON_MALFORMED_REF &&
          item.target == malformed_target) {
        saw_malformed = true;
      }
    }
    expect(saw_missing, "reverse audit should report missing pin-derived edge");
    expect(saw_stale, "reverse audit should report stale reverse edge");
    expect(saw_wrong, "reverse audit should report wrong-source reverse edge");
    expect(saw_malformed, "reverse audit should report malformed dependent pin body");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void reverseAuditReportsDependencyShapeFaults() {
  const auto path = temp_lmdb_path("rvrs-audit-shape");
  const std::string dangling_source = "univ:byt-audit-dangling";
  const std::string dangling_target = "glob:img-audit-shape:dangling:native";
  const std::string span_source = "univ:byt-audit-shortened";
  const std::string span_target = "glob:img-audit-shape:span:native";
  const std::string root_source = "univ:byt-audit-root";
  const std::string linked_a = "glob:img-audit-shape:linked-a:native";
  const std::string linked_b = "glob:img-audit-shape:linked-b:native";
  const std::vector<std::uint8_t> head = { 'h' };
  const std::vector<std::uint8_t> payload = { '0', '1', '2', '3', '4', '5' };
  const std::vector<std::uint8_t> lock_id(16, 0xa3);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.head = head.data();
    commit.head_length = head.size();
    commit.payload = payload.data();
    commit.payload_length = payload.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    for (const auto& object : { dangling_source, span_source, root_source }) {
      commit.object = reinterpret_cast<const std::uint8_t*>(object.data());
      commit.object_length = object.size();
      expect(
        ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
          OCL_PINLIB_STATUS_OK,
        "audit shape source commit should succeed"
      );
    }

    ocl_pinlib_span_publish_options span{};
    span.version = OCL_PINLIB_ABI_VERSION;
    span.size = sizeof(ocl_pinlib_span_publish_options);
    span.head = head.data();
    span.head_length = head.size();
    span.source_offset = 1;
    span.source_length = 4;
    span.lock_id = lock_id.data();
    span.lock_id_length = lock_id.size();
    span.now_ms = 2000;
    span.pin_created_at_ms = 2000;
    span.pin_updated_at_ms = 2001;
    span.lock_expires_at_ms = 3000;
    ocl_pinlib_span_publish_result_v1 span_result{};
    span.object = reinterpret_cast<const std::uint8_t*>(dangling_target.data());
    span.object_length = dangling_target.size();
    span.source_object = reinterpret_cast<const std::uint8_t*>(dangling_source.data());
    span.source_object_length = dangling_source.size();
    expect(
      ocl_pinlib_publish_span_material_v1(env, &span, &span_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "audit dangling target publish should succeed"
    );
    span.object = reinterpret_cast<const std::uint8_t*>(span_target.data());
    span.object_length = span_target.size();
    span.source_object = reinterpret_cast<const std::uint8_t*>(span_source.data());
    span.source_object_length = span_source.size();
    expect(
      ocl_pinlib_publish_span_material_v1(env, &span, &span_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "audit invalid-span target publish should succeed"
    );

    ocl_pinlib_linked_publish_options linked{};
    linked.version = OCL_PINLIB_ABI_VERSION;
    linked.size = sizeof(ocl_pinlib_linked_publish_options);
    linked.object = reinterpret_cast<const std::uint8_t*>(linked_a.data());
    linked.object_length = linked_a.size();
    linked.head = head.data();
    linked.head_length = head.size();
    linked.source_object = reinterpret_cast<const std::uint8_t*>(root_source.data());
    linked.source_object_length = root_source.size();
    linked.lock_id = lock_id.data();
    linked.lock_id_length = lock_id.size();
    linked.now_ms = 2100;
    linked.pin_created_at_ms = 2100;
    linked.pin_updated_at_ms = 2101;
    linked.lock_expires_at_ms = 3100;
    ocl_pinlib_linked_publish_result_v1 linked_result{};
    expect(
      ocl_pinlib_publish_linked_material_v1(env, &linked, &linked_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "audit linked source publish should succeed"
    );
    ocl_pinlib_env_close(env);

    delete_pin_fixture(path, dangling_source);
    ocl_pinlib_pin_prefix_v1 shortened = base_prefix();
    shortened.header_length = static_cast<std::uint32_t>(head.size());
    shortened.byte_length = head.size() + 3;
    shortened.chunk_count = 1;
    seed_material_fixture(path, span_source, encode_value(shortened), &head, { payload });
    seed_material_fixture(
      path,
      linked_b,
      encode_linked_value(static_cast<std::uint32_t>(head.size()), payload.size(), linked_a),
      &head,
      {}
    );
    seed_reverse_fixture(path, linked_a, linked_b);

    env = open_writable_env(path, &error);
    const auto items = collect_reverse_audit(env, "", &error);
    bool saw_dangling = false;
    bool saw_invalid_span = false;
    bool saw_depth = false;
    for (const auto& item : items) {
      if (item.reason == OCL_PINLIB_REVERSE_AUDIT_REASON_DANGLING_SOURCE &&
          item.target == dangling_target) {
        saw_dangling = true;
      }
      if (item.reason == OCL_PINLIB_REVERSE_AUDIT_REASON_INVALID_SPAN &&
          item.target == span_target) {
        saw_invalid_span = true;
      }
      if (item.reason == OCL_PINLIB_REVERSE_AUDIT_REASON_DEPTH_VIOLATION &&
          item.target == linked_b) {
        saw_depth = true;
      }
    }
    expect(saw_dangling, "reverse audit should report dangling source");
    expect(saw_invalid_span, "reverse audit should report invalid span");
    expect(saw_depth, "reverse audit should report linked depth violation");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void reverseRebuildRepairsDerivedIndexInOneCall() {
  const auto path = temp_lmdb_path("rvrs-rebuild-repair");
  const std::string source_object = "univ:byt-rebuild";
  const std::string other_source = "univ:byt-rebuild-other";
  const std::string missing_edge_target = "glob:img-rebuild:missing:native";
  const std::string wrong_source_target = "glob:img-rebuild:wrong:native";
  const std::string stale_target = "glob:img-rebuild:stale:native";
  const std::vector<std::uint8_t> source_head = { 's' };
  const std::vector<std::uint8_t> source_payload = { '0', '1', '2', '3' };
  const std::vector<std::uint8_t> target_head = { 't' };
  const std::vector<std::uint8_t> lock_id(16, 0xb1);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.head = source_head.data();
    commit.head_length = source_head.size();
    commit.payload = source_payload.data();
    commit.payload_length = source_payload.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    for (const auto& object : { source_object, other_source }) {
      commit.object = reinterpret_cast<const std::uint8_t*>(object.data());
      commit.object_length = object.size();
      expect(
        ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
          OCL_PINLIB_STATUS_OK,
        "rebuild source commit should succeed"
      );
    }

    ocl_pinlib_span_publish_options span{};
    span.version = OCL_PINLIB_ABI_VERSION;
    span.size = sizeof(ocl_pinlib_span_publish_options);
    span.head = target_head.data();
    span.head_length = target_head.size();
    span.source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    span.source_object_length = source_object.size();
    span.source_offset = 0;
    span.source_length = source_payload.size();
    span.lock_id = lock_id.data();
    span.lock_id_length = lock_id.size();
    span.now_ms = 2000;
    span.pin_created_at_ms = 2000;
    span.pin_updated_at_ms = 2001;
    span.lock_expires_at_ms = 3000;
    ocl_pinlib_span_publish_result_v1 span_result{};
    for (const auto& object : { missing_edge_target, wrong_source_target }) {
      span.object = reinterpret_cast<const std::uint8_t*>(object.data());
      span.object_length = object.size();
      expect(
        ocl_pinlib_publish_span_material_v1(env, &span, &span_result, &error) ==
          OCL_PINLIB_STATUS_OK,
        "rebuild target publish should succeed"
      );
    }
    ocl_pinlib_env_close(env);

    delete_reverse_fixture(path, source_object, missing_edge_target);
    seed_reverse_fixture(path, other_source, wrong_source_target);
    seed_reverse_fixture(path, source_object, stale_target);
    env = open_writable_env(path, &error);

    expect(!collect_reverse_audit(env, "", &error).empty(), "damaged reverse index should audit dirty");
    ocl_pinlib_reverse_rebuild_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_reverse_rebuild_options);
    ocl_pinlib_reverse_rebuild_result_v1 result{};
    expect(
      ocl_pinlib_rebuild_reverse_index_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "reverse rebuild should repair derived index"
    );
    expect(result.scanned_pin_count == 4, "rebuild should scan material pins");
    expect(result.skipped_pin_count == 2, "rebuild should skip contiguous source pins");
    expect(result.dependency_pin_count == 2, "rebuild should count dependent pins");
    expect(result.inserted_ref_count == 2, "rebuild should insert derived reverse refs");
    expect(result.deleted_ref_count == 3, "rebuild should clear stale old reverse refs");
    expect(result.malformed_pin_count == 0, "rebuild should not see malformed pins in repair fixture");
    expect(collect_reverse_audit(env, "", &error).empty(), "rebuilt reverse index should audit cleanly");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void reverseRebuildAbortsOnMalformedDependencyAndPreservesIndex() {
  const auto path = temp_lmdb_path("rvrs-rebuild-malformed");
  const std::string source_object = "univ:byt-rebuild-malformed";
  const std::string good_target = "glob:img-rebuild-malformed:good:native";
  const std::string stale_target = "glob:img-rebuild-malformed:stale:native";
  const std::string malformed_target = "glob:img-rebuild-malformed:bad:native";
  const std::vector<std::uint8_t> source_head = { 's' };
  const std::vector<std::uint8_t> source_payload = { '0', '1', '2', '3' };
  const std::vector<std::uint8_t> target_head = { 't' };
  const std::vector<std::uint8_t> lock_id(16, 0xb2);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    commit.object_length = source_object.size();
    commit.head = source_head.data();
    commit.head_length = source_head.size();
    commit.payload = source_payload.data();
    commit.payload_length = source_payload.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "malformed rebuild source commit should succeed"
    );

    ocl_pinlib_span_publish_options span{};
    span.version = OCL_PINLIB_ABI_VERSION;
    span.size = sizeof(ocl_pinlib_span_publish_options);
    span.object = reinterpret_cast<const std::uint8_t*>(good_target.data());
    span.object_length = good_target.size();
    span.head = target_head.data();
    span.head_length = target_head.size();
    span.source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    span.source_object_length = source_object.size();
    span.source_offset = 0;
    span.source_length = source_payload.size();
    span.lock_id = lock_id.data();
    span.lock_id_length = lock_id.size();
    span.now_ms = 2000;
    span.pin_created_at_ms = 2000;
    span.pin_updated_at_ms = 2001;
    span.lock_expires_at_ms = 3000;
    ocl_pinlib_span_publish_result_v1 span_result{};
    expect(
      ocl_pinlib_publish_span_material_v1(env, &span, &span_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "malformed rebuild good target publish should succeed"
    );
    ocl_pinlib_env_close(env);

    seed_reverse_fixture(path, source_object, stale_target);
    ocl_pinlib_pin_prefix_v1 malformed_prefix = base_prefix();
    malformed_prefix.aggregation = OCL_PINLIB_AGGREGATION_LINKED;
    malformed_prefix.header_length = static_cast<std::uint32_t>(target_head.size());
    malformed_prefix.byte_length = target_head.size() + source_payload.size();
    malformed_prefix.chunk_count = 0;
    seed_material_fixture(path, malformed_target, encode_value(malformed_prefix), &target_head, {});

    env = open_writable_env(path, &error);
    ocl_pinlib_reverse_rebuild_result_v1 result{};
    expect(
      ocl_pinlib_rebuild_reverse_index_v1(env, nullptr, &result, &error) ==
        OCL_PINLIB_STATUS_INVALID_PIN,
      "reverse rebuild should reject malformed dependency pin"
    );
    expect(result.malformed_pin_count == 1, "failed rebuild should report malformed pin");

    const auto items = collect_reverse_audit(env, "", &error);
    bool saw_stale = false;
    bool saw_malformed = false;
    for (const auto& item : items) {
      if (item.reason == OCL_PINLIB_REVERSE_AUDIT_REASON_STALE_REF &&
          item.indexed_target == stale_target) {
        saw_stale = true;
      }
      if (item.reason == OCL_PINLIB_REVERSE_AUDIT_REASON_MALFORMED_REF &&
          item.target == malformed_target) {
        saw_malformed = true;
      }
    }
    expect(saw_stale, "failed rebuild should leave pre-existing stale rvrs entry intact");
    expect(saw_malformed, "failed rebuild should leave malformed dependency visible to audit");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void reverseRebuildOnEmptyStoreIsHarmless() {
  const auto path = temp_lmdb_path("rvrs-rebuild-empty");

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);
    ocl_pinlib_reverse_rebuild_result_v1 result{};
    expect(
      ocl_pinlib_rebuild_reverse_index_v1(env, nullptr, &result, &error) == OCL_PINLIB_STATUS_OK,
      "empty reverse rebuild should succeed"
    );
    expect(result.scanned_pin_count == 0, "empty rebuild should scan no pins");
    expect(result.skipped_pin_count == 0, "empty rebuild should skip no pins");
    expect(result.dependency_pin_count == 0, "empty rebuild should find no dependencies");
    expect(result.inserted_ref_count == 0, "empty rebuild should insert no refs");
    expect(result.deleted_ref_count == 0, "empty rebuild should delete no refs");
    expect(result.malformed_pin_count == 0, "empty rebuild should find no malformed pins");
    expect(collect_reverse_audit(env, "", &error).empty(), "empty rebuilt index should audit cleanly");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void forceDeletesMaterialDependencyClosureAtomically() {
  const auto path = temp_lmdb_path("closure-delete");
  const std::string source_object = "univ:byt-closure";
  const std::string span_object = "glob:img-closure:rev-span:native";
  const std::string linked_object = "glob:img-closure:rev-linked:native";
  const std::vector<std::uint8_t> source_head = { 's' };
  const std::vector<std::uint8_t> source_payload = { '0', '1', '2', '3' };
  const std::vector<std::uint8_t> target_head = { 't' };
  const std::vector<std::uint8_t> linked_head = { 'l' };
  const std::vector<std::uint8_t> lock_id(16, 0xc1);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    commit.object_length = source_object.size();
    commit.head = source_head.data();
    commit.head_length = source_head.size();
    commit.payload = source_payload.data();
    commit.payload_length = source_payload.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "closure source commit should succeed"
    );

    ocl_pinlib_span_publish_options span{};
    span.version = OCL_PINLIB_ABI_VERSION;
    span.size = sizeof(ocl_pinlib_span_publish_options);
    span.object = reinterpret_cast<const std::uint8_t*>(span_object.data());
    span.object_length = span_object.size();
    span.head = target_head.data();
    span.head_length = target_head.size();
    span.source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    span.source_object_length = source_object.size();
    span.source_offset = 0;
    span.source_length = source_payload.size();
    span.lock_id = lock_id.data();
    span.lock_id_length = lock_id.size();
    span.now_ms = 2000;
    span.pin_created_at_ms = 2000;
    span.pin_updated_at_ms = 2001;
    span.lock_expires_at_ms = 3000;
    ocl_pinlib_span_publish_result_v1 span_result{};
    expect(
      ocl_pinlib_publish_span_material_v1(env, &span, &span_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "closure span publish should succeed"
    );

    ocl_pinlib_linked_publish_options linked{};
    linked.version = OCL_PINLIB_ABI_VERSION;
    linked.size = sizeof(ocl_pinlib_linked_publish_options);
    linked.object = reinterpret_cast<const std::uint8_t*>(linked_object.data());
    linked.object_length = linked_object.size();
    linked.head = linked_head.data();
    linked.head_length = linked_head.size();
    linked.source_object = reinterpret_cast<const std::uint8_t*>(span_object.data());
    linked.source_object_length = span_object.size();
    linked.lock_id = lock_id.data();
    linked.lock_id_length = lock_id.size();
    linked.now_ms = 3000;
    linked.pin_created_at_ms = 3000;
    linked.pin_updated_at_ms = 3001;
    linked.lock_expires_at_ms = 4000;
    ocl_pinlib_linked_publish_result_v1 linked_result{};
    expect(
      ocl_pinlib_publish_linked_material_v1(env, &linked, &linked_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "closure linked publish should succeed"
    );

    ocl_pinlib_material_delete_options soft_delete{};
    soft_delete.version = OCL_PINLIB_ABI_VERSION;
    soft_delete.size = sizeof(ocl_pinlib_material_delete_options);
    soft_delete.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    soft_delete.object_length = source_object.size();
    soft_delete.is_contiguous = 1;
    soft_delete.chunk_count = 1;
    soft_delete.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
    ocl_pinlib_material_delete_result_v1 soft_result{};
    expect(
      ocl_pinlib_delete_material_v1(env, &soft_delete, &soft_result, &error) ==
        OCL_PINLIB_STATUS_REFERENCED,
      "ordinary source delete should remain blocked by dependants"
    );
    ocl_pinlib_error_clear(&error);

    ocl_pinlib_material_closure_delete_options closure{};
    closure.version = OCL_PINLIB_ABI_VERSION;
    closure.size = sizeof(ocl_pinlib_material_closure_delete_options);
    closure.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    closure.object_length = source_object.size();
    closure.max_object_count = 4;
    ocl_pinlib_material_closure_delete_result_v1 closure_result{};
    expect(
      ocl_pinlib_delete_material_closure_v1(env, &closure, &closure_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "closure delete should succeed"
    );
    expect(closure_result.visited_object_count == 3, "closure delete should visit source and two dependants");
    expect(closure_result.deleted_object_count == 3, "closure delete should delete source and dependants");
    expect(closure_result.deleted_pin == 3, "closure delete should delete three pins");
    expect(closure_result.deleted_head == 3, "closure delete should delete three heads");
    expect(closure_result.deleted_chunk_count == 1, "closure delete should delete only source chunks");

    for (const auto& object : { source_object, span_object, linked_object }) {
      ocl_pinlib_material_inspect_v1 inspected{};
      expect(
        ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
          OCL_PINLIB_STATUS_OK,
        "closure-deleted object should inspect"
      );
      expect(inspected.status == OCL_PINLIB_MATERIAL_MISSING, "closure-deleted object should be missing");
    }
    expect(collect_reverse_audit(env, "", &error).empty(), "closure delete should leave reverse index clean");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void closureDeleteBoundFailurePreservesMaterial() {
  const auto path = temp_lmdb_path("closure-delete-bound");
  const std::string source_object = "univ:byt-closure-bound";
  const std::string span_object = "glob:img-closure-bound:rev-span:native";
  const std::vector<std::uint8_t> source_head = { 's' };
  const std::vector<std::uint8_t> source_payload = { '0', '1', '2', '3' };
  const std::vector<std::uint8_t> target_head = { 't' };
  const std::vector<std::uint8_t> lock_id(16, 0xc2);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    commit.object_length = source_object.size();
    commit.head = source_head.data();
    commit.head_length = source_head.size();
    commit.payload = source_payload.data();
    commit.payload_length = source_payload.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "closure bound source commit should succeed"
    );

    ocl_pinlib_span_publish_options span{};
    span.version = OCL_PINLIB_ABI_VERSION;
    span.size = sizeof(ocl_pinlib_span_publish_options);
    span.object = reinterpret_cast<const std::uint8_t*>(span_object.data());
    span.object_length = span_object.size();
    span.head = target_head.data();
    span.head_length = target_head.size();
    span.source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    span.source_object_length = source_object.size();
    span.source_offset = 0;
    span.source_length = source_payload.size();
    span.lock_id = lock_id.data();
    span.lock_id_length = lock_id.size();
    span.now_ms = 2000;
    span.pin_created_at_ms = 2000;
    span.pin_updated_at_ms = 2001;
    span.lock_expires_at_ms = 3000;
    ocl_pinlib_span_publish_result_v1 span_result{};
    expect(
      ocl_pinlib_publish_span_material_v1(env, &span, &span_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "closure bound span publish should succeed"
    );

    ocl_pinlib_material_closure_delete_options closure{};
    closure.version = OCL_PINLIB_ABI_VERSION;
    closure.size = sizeof(ocl_pinlib_material_closure_delete_options);
    closure.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    closure.object_length = source_object.size();
    closure.max_object_count = 1;
    ocl_pinlib_material_closure_delete_result_v1 result{};
    expect(
      ocl_pinlib_delete_material_closure_v1(env, &closure, &result, &error) ==
        OCL_PINLIB_STATUS_INVALID_ARGUMENT,
      "closure delete should reject a closure over its bound"
    );
    ocl_pinlib_error_clear(&error);

    for (const auto& object : { source_object, span_object }) {
      ocl_pinlib_material_inspect_v1 inspected{};
      expect(
        ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
          OCL_PINLIB_STATUS_OK,
        "bound failure material should inspect"
      );
      expect(inspected.status == OCL_PINLIB_MATERIAL_COMPLETE, "bound failure should preserve material");
    }

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void closureDeleteMalformedIndexedTargetFailsClosed() {
  const auto path = temp_lmdb_path("closure-delete-malformed-target");
  const std::string source_object = "univ:byt-closure-malformed";
  const std::string malformed_target = "glob:img-closure-malformed:rev-bad:native";
  const std::vector<std::uint8_t> source_head = { 's' };
  const std::vector<std::uint8_t> source_payload = { '0', '1', '2', '3' };
  const std::vector<std::uint8_t> bad_pin = { 'n', 'o', 't', '-', 'p', 'i', 'n' };
  const std::vector<std::uint8_t> lock_id(16, 0xc3);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    commit.object_length = source_object.size();
    commit.head = source_head.data();
    commit.head_length = source_head.size();
    commit.payload = source_payload.data();
    commit.payload_length = source_payload.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "closure malformed source commit should succeed"
    );
    ocl_pinlib_env_close(env);

    seed_pin_fixture(path, malformed_target, bad_pin);
    seed_reverse_fixture(path, source_object, malformed_target);
    env = open_writable_env(path, &error);

    ocl_pinlib_material_closure_delete_options closure{};
    closure.version = OCL_PINLIB_ABI_VERSION;
    closure.size = sizeof(ocl_pinlib_material_closure_delete_options);
    closure.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    closure.object_length = source_object.size();
    closure.max_object_count = 4;
    ocl_pinlib_material_closure_delete_result_v1 result{};
    expect(
      ocl_pinlib_delete_material_closure_v1(env, &closure, &result, &error) ==
        OCL_PINLIB_STATUS_INVALID_PIN,
      "closure delete should fail closed on malformed indexed target"
    );
    ocl_pinlib_error_clear(&error);

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, source_object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "malformed target failure source should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_COMPLETE, "malformed target failure should preserve source");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void relinksLinkedDependantsAtomically() {
  const auto path = temp_lmdb_path("linked-relink");
  const std::string old_source = "univ:byt-relink-old";
  const std::string new_source = "univ:byt-relink-new";
  const std::string target = "glob:img-relink:rev-one:native";
  const std::string target_prefix = "glob:img-relink:";
  const std::vector<std::uint8_t> source_head = { 's' };
  const std::vector<std::uint8_t> old_payload = { 'o', 'l', 'd', '!' };
  const std::vector<std::uint8_t> new_payload = { 'n', 'e', 'w', '!' };
  const std::vector<std::uint8_t> target_head = { 't' };
  const std::vector<std::uint8_t> lock_id(16, 0xd4);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.head = source_head.data();
    commit.head_length = source_head.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    commit.object = reinterpret_cast<const std::uint8_t*>(old_source.data());
    commit.object_length = old_source.size();
    commit.payload = old_payload.data();
    commit.payload_length = old_payload.size();
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "relink old source commit should succeed"
    );
    commit.object = reinterpret_cast<const std::uint8_t*>(new_source.data());
    commit.object_length = new_source.size();
    commit.payload = new_payload.data();
    commit.payload_length = new_payload.size();
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "relink new source commit should succeed"
    );

    ocl_pinlib_linked_publish_options linked{};
    linked.version = OCL_PINLIB_ABI_VERSION;
    linked.size = sizeof(ocl_pinlib_linked_publish_options);
    linked.object = reinterpret_cast<const std::uint8_t*>(target.data());
    linked.object_length = target.size();
    linked.head = target_head.data();
    linked.head_length = target_head.size();
    linked.source_object = reinterpret_cast<const std::uint8_t*>(old_source.data());
    linked.source_object_length = old_source.size();
    linked.lock_id = lock_id.data();
    linked.lock_id_length = lock_id.size();
    linked.now_ms = 3000;
    linked.pin_created_at_ms = 3000;
    linked.pin_updated_at_ms = 3001;
    linked.lock_expires_at_ms = 4000;
    ocl_pinlib_linked_publish_result_v1 linked_result{};
    expect(
      ocl_pinlib_publish_linked_material_v1(env, &linked, &linked_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "relink target publish should succeed"
    );

    ocl_pinlib_linked_dependants_relink_options relink{};
    relink.version = OCL_PINLIB_ABI_VERSION;
    relink.size = sizeof(ocl_pinlib_linked_dependants_relink_options);
    relink.source_object = reinterpret_cast<const std::uint8_t*>(old_source.data());
    relink.source_object_length = old_source.size();
    relink.replacement_source_object = reinterpret_cast<const std::uint8_t*>(new_source.data());
    relink.replacement_source_object_length = new_source.size();
    relink.target_prefix = reinterpret_cast<const std::uint8_t*>(target_prefix.data());
    relink.target_prefix_length = target_prefix.size();
    relink.now_ms = 4000;
    relink.pin_updated_at_ms = 4001;
    relink.max_target_count = 8;
    ocl_pinlib_linked_dependants_relink_result_v1 relink_result{};
    expect(
      ocl_pinlib_relink_linked_dependants_v1(env, &relink, &relink_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "linked dependant relink should succeed"
    );
    expect(relink_result.visited_ref_count == 1, "relink should visit one reverse ref");
    expect(relink_result.relinked_target_count == 1, "relink should update one linked target");

    std::vector<std::uint8_t> read(target_head.size() + new_payload.size());
    ocl_pinlib_material_read_options read_options{};
    read_options.version = OCL_PINLIB_ABI_VERSION;
    read_options.size = sizeof(ocl_pinlib_material_read_options);
    read_options.object = reinterpret_cast<const std::uint8_t*>(target.data());
    read_options.object_length = target.size();
    read_options.out = read.data();
    read_options.out_length = read.size();
    ocl_pinlib_material_read_result_v1 read_result{};
    expect(
      ocl_pinlib_read_material_range_v1(env, &read_options, &read_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "relinked material should read"
    );
    std::vector<std::uint8_t> expected = target_head;
    expected.insert(expected.end(), new_payload.begin(), new_payload.end());
    expect(read == expected, "relinked material should read replacement source payload");
    expect(collect_reverse_audit(env, "", &error).empty(), "relinked reverse index should audit cleanly");

    ocl_pinlib_material_delete_options delete_old{};
    delete_old.version = OCL_PINLIB_ABI_VERSION;
    delete_old.size = sizeof(ocl_pinlib_material_delete_options);
    delete_old.object = reinterpret_cast<const std::uint8_t*>(old_source.data());
    delete_old.object_length = old_source.size();
    delete_old.is_contiguous = 1;
    delete_old.chunk_count = 1;
    delete_old.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
    ocl_pinlib_material_delete_result_v1 delete_result{};
    expect(
      ocl_pinlib_delete_material_v1(env, &delete_old, &delete_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "relinked old source should become deletable"
    );

    ocl_pinlib_material_delete_options delete_new = delete_old;
    delete_new.object = reinterpret_cast<const std::uint8_t*>(new_source.data());
    delete_new.object_length = new_source.size();
    expect(
      ocl_pinlib_delete_material_v1(env, &delete_new, &delete_result, &error) ==
        OCL_PINLIB_STATUS_REFERENCED,
      "replacement source should be protected after relink"
    );
    ocl_pinlib_error_clear(&error);

    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void relinkLinkedDependantsRejectsIncompatibleReplacement() {
  const auto path = temp_lmdb_path("linked-relink-incompatible");
  const std::string old_source = "univ:byt-relink-incompatible-old";
  const std::string new_source = "univ:byt-relink-incompatible-new";
  const std::string target = "glob:img-relink-incompatible:rev-one:native";
  const std::string target_prefix = "glob:img-relink-incompatible:";
  const std::vector<std::uint8_t> source_head = { 's' };
  const std::vector<std::uint8_t> old_payload = { 'o', 'l', 'd', '!' };
  const std::vector<std::uint8_t> new_payload = { 'n', 'e', 'w', '!', 'x' };
  const std::vector<std::uint8_t> target_head = { 't' };
  const std::vector<std::uint8_t> lock_id(16, 0xd5);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.head = source_head.data();
    commit.head_length = source_head.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    commit.object = reinterpret_cast<const std::uint8_t*>(old_source.data());
    commit.object_length = old_source.size();
    commit.payload = old_payload.data();
    commit.payload_length = old_payload.size();
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "incompatible relink old source commit should succeed"
    );
    commit.object = reinterpret_cast<const std::uint8_t*>(new_source.data());
    commit.object_length = new_source.size();
    commit.payload = new_payload.data();
    commit.payload_length = new_payload.size();
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "incompatible relink new source commit should succeed"
    );

    ocl_pinlib_linked_publish_options linked{};
    linked.version = OCL_PINLIB_ABI_VERSION;
    linked.size = sizeof(ocl_pinlib_linked_publish_options);
    linked.object = reinterpret_cast<const std::uint8_t*>(target.data());
    linked.object_length = target.size();
    linked.head = target_head.data();
    linked.head_length = target_head.size();
    linked.source_object = reinterpret_cast<const std::uint8_t*>(old_source.data());
    linked.source_object_length = old_source.size();
    linked.lock_id = lock_id.data();
    linked.lock_id_length = lock_id.size();
    linked.now_ms = 3000;
    linked.pin_created_at_ms = 3000;
    linked.pin_updated_at_ms = 3001;
    linked.lock_expires_at_ms = 4000;
    ocl_pinlib_linked_publish_result_v1 linked_result{};
    expect(
      ocl_pinlib_publish_linked_material_v1(env, &linked, &linked_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "incompatible relink target publish should succeed"
    );

    ocl_pinlib_linked_dependants_relink_options relink{};
    relink.version = OCL_PINLIB_ABI_VERSION;
    relink.size = sizeof(ocl_pinlib_linked_dependants_relink_options);
    relink.source_object = reinterpret_cast<const std::uint8_t*>(old_source.data());
    relink.source_object_length = old_source.size();
    relink.replacement_source_object = reinterpret_cast<const std::uint8_t*>(new_source.data());
    relink.replacement_source_object_length = new_source.size();
    relink.target_prefix = reinterpret_cast<const std::uint8_t*>(target_prefix.data());
    relink.target_prefix_length = target_prefix.size();
    relink.now_ms = 4000;
    relink.pin_updated_at_ms = 4001;
    relink.max_target_count = 8;
    ocl_pinlib_linked_dependants_relink_result_v1 relink_result{};
    expect(
      ocl_pinlib_relink_linked_dependants_v1(env, &relink, &relink_result, &error) ==
        OCL_PINLIB_STATUS_REFERENCED,
      "incompatible linked dependant relink should fail closed"
    );
    expect(relink_result.incompatible_target_count == 1, "incompatible relink should report one incompatible target");
    ocl_pinlib_error_clear(&error);

    std::vector<std::uint8_t> read(target_head.size() + old_payload.size());
    ocl_pinlib_material_read_options read_options{};
    read_options.version = OCL_PINLIB_ABI_VERSION;
    read_options.size = sizeof(ocl_pinlib_material_read_options);
    read_options.object = reinterpret_cast<const std::uint8_t*>(target.data());
    read_options.object_length = target.size();
    read_options.out = read.data();
    read_options.out_length = read.size();
    ocl_pinlib_material_read_result_v1 read_result{};
    expect(
      ocl_pinlib_read_material_range_v1(env, &read_options, &read_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "failed relink material should still read"
    );
    std::vector<std::uint8_t> expected = target_head;
    expected.insert(expected.end(), old_payload.begin(), old_payload.end());
    expect(read == expected, "failed relink should preserve old source payload");

    ocl_pinlib_material_delete_options delete_old{};
    delete_old.version = OCL_PINLIB_ABI_VERSION;
    delete_old.size = sizeof(ocl_pinlib_material_delete_options);
    delete_old.object = reinterpret_cast<const std::uint8_t*>(old_source.data());
    delete_old.object_length = old_source.size();
    delete_old.is_contiguous = 1;
    delete_old.chunk_count = 1;
    delete_old.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
    ocl_pinlib_material_delete_result_v1 delete_result{};
    expect(
      ocl_pinlib_delete_material_v1(env, &delete_old, &delete_result, &error) ==
        OCL_PINLIB_STATUS_REFERENCED,
      "failed relink old source should remain protected"
    );
    ocl_pinlib_error_clear(&error);

    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void relinksManyLinkedDependantsForSourceFanout() {
  const auto path = temp_lmdb_path("linked-relink-fanout");
  const std::string old_source = "univ:byt-relink-fanout-old";
  const std::string new_source = "univ:byt-relink-fanout-new";
  const std::string target_prefix = "glob:img-relink-fanout:";
  const std::vector<std::uint8_t> source_head = { 's' };
  const std::vector<std::uint8_t> old_payload = { 'o', 'l', 'd', 'f' };
  const std::vector<std::uint8_t> new_payload = { 'n', 'e', 'w', 'f' };
  const std::vector<std::uint8_t> target_head = { 't' };
  const std::vector<std::uint8_t> lock_id(16, 0xd6);
  constexpr int kTargetCount = 64;

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.head = source_head.data();
    commit.head_length = source_head.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    commit.object = reinterpret_cast<const std::uint8_t*>(old_source.data());
    commit.object_length = old_source.size();
    commit.payload = old_payload.data();
    commit.payload_length = old_payload.size();
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "fanout relink old source commit should succeed"
    );
    commit.object = reinterpret_cast<const std::uint8_t*>(new_source.data());
    commit.object_length = new_source.size();
    commit.payload = new_payload.data();
    commit.payload_length = new_payload.size();
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "fanout relink new source commit should succeed"
    );

    ocl_pinlib_linked_publish_options linked{};
    linked.version = OCL_PINLIB_ABI_VERSION;
    linked.size = sizeof(ocl_pinlib_linked_publish_options);
    linked.head = target_head.data();
    linked.head_length = target_head.size();
    linked.source_object = reinterpret_cast<const std::uint8_t*>(old_source.data());
    linked.source_object_length = old_source.size();
    linked.lock_id = lock_id.data();
    linked.lock_id_length = lock_id.size();
    linked.now_ms = 3000;
    linked.pin_created_at_ms = 3000;
    linked.pin_updated_at_ms = 3001;
    linked.lock_expires_at_ms = 4000;
    ocl_pinlib_linked_publish_result_v1 linked_result{};
    for (int index = 0; index < kTargetCount; index += 1) {
      const std::string target = target_prefix + "rev-" + std::to_string(index) + ":native";
      linked.object = reinterpret_cast<const std::uint8_t*>(target.data());
      linked.object_length = target.size();
      expect(
        ocl_pinlib_publish_linked_material_v1(env, &linked, &linked_result, &error) ==
          OCL_PINLIB_STATUS_OK,
        "fanout relink target publish should succeed"
      );
    }

    ocl_pinlib_linked_dependants_relink_options relink{};
    relink.version = OCL_PINLIB_ABI_VERSION;
    relink.size = sizeof(ocl_pinlib_linked_dependants_relink_options);
    relink.source_object = reinterpret_cast<const std::uint8_t*>(old_source.data());
    relink.source_object_length = old_source.size();
    relink.replacement_source_object = reinterpret_cast<const std::uint8_t*>(new_source.data());
    relink.replacement_source_object_length = new_source.size();
    relink.target_prefix = reinterpret_cast<const std::uint8_t*>(target_prefix.data());
    relink.target_prefix_length = target_prefix.size();
    relink.now_ms = 4000;
    relink.pin_updated_at_ms = 4001;
    relink.max_target_count = kTargetCount;
    ocl_pinlib_linked_dependants_relink_result_v1 relink_result{};
    expect(
      ocl_pinlib_relink_linked_dependants_v1(env, &relink, &relink_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "fanout linked dependant relink should succeed"
    );
    expect(relink_result.visited_ref_count == kTargetCount, "fanout relink should visit every dependant");
    expect(relink_result.relinked_target_count == kTargetCount, "fanout relink should update every dependant");

    const std::string sample_target = target_prefix + "rev-37:native";
    std::vector<std::uint8_t> read(target_head.size() + new_payload.size());
    ocl_pinlib_material_read_options read_options{};
    read_options.version = OCL_PINLIB_ABI_VERSION;
    read_options.size = sizeof(ocl_pinlib_material_read_options);
    read_options.object = reinterpret_cast<const std::uint8_t*>(sample_target.data());
    read_options.object_length = sample_target.size();
    read_options.out = read.data();
    read_options.out_length = read.size();
    ocl_pinlib_material_read_result_v1 read_result{};
    expect(
      ocl_pinlib_read_material_range_v1(env, &read_options, &read_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "fanout relink sample should read"
    );
    std::vector<std::uint8_t> expected = target_head;
    expected.insert(expected.end(), new_payload.begin(), new_payload.end());
    expect(read == expected, "fanout relink sample should read replacement source payload");

    ocl_pinlib_material_delete_options delete_old{};
    delete_old.version = OCL_PINLIB_ABI_VERSION;
    delete_old.size = sizeof(ocl_pinlib_material_delete_options);
    delete_old.object = reinterpret_cast<const std::uint8_t*>(old_source.data());
    delete_old.object_length = old_source.size();
    delete_old.is_contiguous = 1;
    delete_old.chunk_count = 1;
    delete_old.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
    ocl_pinlib_material_delete_result_v1 delete_result{};
    expect(
      ocl_pinlib_delete_material_v1(env, &delete_old, &delete_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "fanout relink old source should become deletable"
    );

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void blocksIncompatibleReferencedOverwrite() {
  const auto path = temp_lmdb_path("rvrs-overwrite-block");
  const std::string source_object = "univ:byt-overwrite-source";
  const std::string linked_object = "glob:img-overwrite:rev-linked:native";
  const std::vector<std::uint8_t> head = { 's' };
  const std::vector<std::uint8_t> source_payload = { '1', '2', '3', '4', '5', '6' };
  const std::vector<std::uint8_t> replacement_payload = { 'x', 'y', 'z' };
  const std::vector<std::uint8_t> linked_head = { 'l' };
  const std::vector<std::uint8_t> lock_id(16, 0xd2);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    commit.object_length = source_object.size();
    commit.head = head.data();
    commit.head_length = head.size();
    commit.payload = source_payload.data();
    commit.payload_length = source_payload.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "overwrite source commit should succeed"
    );

    ocl_pinlib_linked_publish_options linked{};
    linked.version = OCL_PINLIB_ABI_VERSION;
    linked.size = sizeof(ocl_pinlib_linked_publish_options);
    linked.object = reinterpret_cast<const std::uint8_t*>(linked_object.data());
    linked.object_length = linked_object.size();
    linked.head = linked_head.data();
    linked.head_length = linked_head.size();
    linked.source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    linked.source_object_length = source_object.size();
    linked.lock_id = lock_id.data();
    linked.lock_id_length = lock_id.size();
    linked.now_ms = 2000;
    linked.pin_created_at_ms = 2000;
    linked.pin_updated_at_ms = 2001;
    linked.lock_expires_at_ms = 3000;
    ocl_pinlib_linked_publish_result_v1 linked_result{};
    expect(
      ocl_pinlib_publish_linked_material_v1(env, &linked, &linked_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "linked dependent publish should succeed"
    );

    commit.payload = replacement_payload.data();
    commit.payload_length = replacement_payload.size();
    commit.now_ms = 4000;
    commit.pin_created_at_ms = 4000;
    commit.pin_updated_at_ms = 4001;
    commit.lock_expires_at_ms = 5000;
    commit.flags = OCL_PINLIB_WRITE_OVERWRITE;
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_REFERENCED,
      "incompatible overwrite under linked dependent should be blocked"
    );
    ocl_pinlib_error_clear(&error);

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void rejectsLinkedOverwriteCycleThroughSpanSource() {
  const auto path = temp_lmdb_path("linked-cycle");
  const std::string source_object = "univ:byt-cycle-source";
  const std::string span_object = "glob:img-cycle:rev-span:native";
  const std::vector<std::uint8_t> source_head = { 's' };
  const std::vector<std::uint8_t> source_payload = { 'c', 'y', 'c', 'l', 'e' };
  const std::vector<std::uint8_t> target_head = { 't' };
  const std::vector<std::uint8_t> lock_id(16, 0xd3);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    commit.object_length = source_object.size();
    commit.head = source_head.data();
    commit.head_length = source_head.size();
    commit.payload = source_payload.data();
    commit.payload_length = source_payload.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 1000;
    commit.pin_created_at_ms = 1000;
    commit.pin_updated_at_ms = 1001;
    commit.lock_expires_at_ms = 2000;
    ocl_pinlib_blob_commit_result_v1 commit_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "cycle source commit should succeed"
    );

    ocl_pinlib_span_publish_options span{};
    span.version = OCL_PINLIB_ABI_VERSION;
    span.size = sizeof(ocl_pinlib_span_publish_options);
    span.object = reinterpret_cast<const std::uint8_t*>(span_object.data());
    span.object_length = span_object.size();
    span.head = target_head.data();
    span.head_length = target_head.size();
    span.source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    span.source_object_length = source_object.size();
    span.source_offset = 0;
    span.source_length = source_payload.size();
    span.lock_id = lock_id.data();
    span.lock_id_length = lock_id.size();
    span.now_ms = 2000;
    span.pin_created_at_ms = 2000;
    span.pin_updated_at_ms = 2001;
    span.lock_expires_at_ms = 3000;
    ocl_pinlib_span_publish_result_v1 span_result{};
    expect(
      ocl_pinlib_publish_span_material_v1(env, &span, &span_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "cycle span publish should succeed"
    );

    ocl_pinlib_linked_publish_options linked{};
    linked.version = OCL_PINLIB_ABI_VERSION;
    linked.size = sizeof(ocl_pinlib_linked_publish_options);
    linked.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    linked.object_length = source_object.size();
    linked.head = source_head.data();
    linked.head_length = source_head.size();
    linked.source_object = reinterpret_cast<const std::uint8_t*>(span_object.data());
    linked.source_object_length = span_object.size();
    linked.lock_id = lock_id.data();
    linked.lock_id_length = lock_id.size();
    linked.now_ms = 4000;
    linked.pin_created_at_ms = 4000;
    linked.pin_updated_at_ms = 4001;
    linked.lock_expires_at_ms = 5000;
    linked.flags = OCL_PINLIB_WRITE_OVERWRITE;
    ocl_pinlib_linked_publish_result_v1 linked_result{};
    expect(
      ocl_pinlib_publish_linked_material_v1(env, &linked, &linked_result, &error) ==
        OCL_PINLIB_STATUS_INVALID_ARGUMENT,
      "linked overwrite through span source should reject dependency cycle"
    );
    ocl_pinlib_error_clear(&error);

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void publishesSpanMaterialWithAbsentSourceForReferenceCustody() {
  const auto path = temp_lmdb_path("span-reference");
  const std::string image_object = "glob:img-pinlib-reference:rev-pinlib-reference:native";
  const std::string source_object = "univ:byt-pinlib-reference-source";
  const std::vector<std::uint8_t> image_head = { 'i', 'm', 'g', '-' };
  const std::vector<std::uint8_t> source_head = { 'b', 'y', 't', '-' };
  const std::uint64_t source_offset = 17;
  const std::uint64_t source_length = 23;
  const std::vector<std::uint8_t> lock_id(16, 0xce);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_absent_material_publish_options absent{};
    absent.version = OCL_PINLIB_ABI_VERSION;
    absent.size = sizeof(ocl_pinlib_absent_material_publish_options);
    absent.object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    absent.object_length = source_object.size();
    absent.head = source_head.data();
    absent.head_length = source_head.size();
    absent.payload_length = source_offset + source_length;
    absent.lock_id = lock_id.data();
    absent.lock_id_length = lock_id.size();
    absent.now_ms = 4000;
    absent.pin_created_at_ms = 4000;
    absent.pin_updated_at_ms = 4001;
    absent.lock_expires_at_ms = 5000;
    ocl_pinlib_absent_material_publish_result_v1 absent_result{};
    expect(
      ocl_pinlib_publish_absent_material_v1(env, &absent, &absent_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "reference source absent pin should publish"
    );

    ocl_pinlib_span_publish_options publish_options{};
    publish_options.version = OCL_PINLIB_ABI_VERSION;
    publish_options.size = sizeof(ocl_pinlib_span_publish_options);
    publish_options.object = reinterpret_cast<const std::uint8_t*>(image_object.data());
    publish_options.object_length = image_object.size();
    publish_options.head = image_head.data();
    publish_options.head_length = image_head.size();
    publish_options.source_object = reinterpret_cast<const std::uint8_t*>(source_object.data());
    publish_options.source_object_length = source_object.size();
    publish_options.source_offset = source_offset;
    publish_options.source_length = source_length;
    publish_options.lock_id = lock_id.data();
    publish_options.lock_id_length = lock_id.size();
    publish_options.now_ms = 5000;
    publish_options.pin_created_at_ms = 5000;
    publish_options.pin_updated_at_ms = 5001;
    publish_options.lock_expires_at_ms = 6000;
    ocl_pinlib_span_publish_result_v1 publish_result{};
    expect(
      ocl_pinlib_publish_span_material_v1(env, &publish_options, &publish_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "reference span publish should succeed with absent source"
    );
    expect(publish_result.payload_length == source_length, "reference span publish should report source payload length");

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, image_object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "reference span material should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_INCOMPLETE, "reference span should be incomplete with absent source");
    expect(inspected.reason == OCL_PINLIB_MATERIAL_REASON_SOURCE_ABSENT, "reference span should report source_absent");
    expect(inspected.is_span == 1, "reference span should report span aggregation");
    expect(inspected.source_offset == source_offset, "reference span should report source offset");
    expect(inspected.source_length == source_length, "reference span should report source length");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void scansPinsByPrefixWithoutValidation() {
  const auto path = temp_lmdb_path("scan-prefix");
  const std::string prefix = "univ:img-scan-";
  const std::string object_a = prefix + "a:sq512:srgb";
  const std::string object_b = prefix + "b:sq512:srgb";
  const std::string object_bad = prefix + "c:bad";
  ocl_pinlib_pin_prefix_v1 prefix_a = base_prefix();
  prefix_a.byte_length = 128;
  prefix_a.header_length = 64;
  ocl_pinlib_pin_prefix_v1 prefix_b = base_prefix();
  prefix_b.byte_length = 256;
  prefix_b.header_length = 96;
  const auto pin_a = encode_value(prefix_a);
  const auto pin_b = encode_value(prefix_b);
  const std::vector<std::uint8_t> bad_pin = { 'n', 'o', 't', '-', 'P', 'I', 'N' };

  try {
    seed_pin_fixture(path, "corp:img-scan-outside", pin_a);
    seed_pin_fixture(path, object_b, pin_b);
    seed_pin_fixture(path, object_bad, bad_pin);
    seed_pin_fixture(path, object_a, pin_a);

    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_readonly_env(path, &error);
    ocl_pinlib_material_scan_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_material_scan_options);
    options.prefix = reinterpret_cast<const std::uint8_t*>(prefix.data());
    options.prefix_length = prefix.size();

    ocl_pinlib_material_scan* scan = nullptr;
    expect(
      ocl_pinlib_material_scan_begin(env, &options, &scan, &error) == OCL_PINLIB_STATUS_OK,
      "prefix scan should begin"
    );
    expect(scan != nullptr, "prefix scan handle should be set");

    ocl_pinlib_material_scan_item_v1 item{};
    expect(
      ocl_pinlib_material_scan_next(scan, &item, &error) == OCL_PINLIB_STATUS_OK,
      "prefix scan should return first item"
    );
    expect(scan_object(item) == object_a, "prefix scan first object should be sorted object_a");
    expect(item.material.status == OCL_PINLIB_MATERIAL_UNVALIDATED, "prefix-only scan should not validate object_a");
    expect(item.material.pin.byte_length == prefix_a.byte_length, "prefix scan should expose object_a byte length");

    expect(
      ocl_pinlib_material_scan_next(scan, &item, &error) == OCL_PINLIB_STATUS_OK,
      "prefix scan should return second item"
    );
    expect(scan_object(item) == object_b, "prefix scan second object should be sorted object_b");
    expect(item.material.status == OCL_PINLIB_MATERIAL_UNVALIDATED, "prefix-only scan should not validate object_b");
    expect(item.material.pin.payload_length == prefix_b.byte_length - prefix_b.header_length, "prefix scan should expose payload length");

    expect(
      ocl_pinlib_material_scan_next(scan, &item, &error) == OCL_PINLIB_STATUS_OK,
      "prefix scan should return invalid pin item"
    );
    expect(scan_object(item) == object_bad, "prefix scan third object should be the bad pin");
    expect(item.material.status == OCL_PINLIB_MATERIAL_CORRUPT, "bad pin should scan as corrupt");
    expect(item.material.reason == OCL_PINLIB_MATERIAL_REASON_INVALID_PIN, "bad pin reason should be invalid pin");

    expect(
      ocl_pinlib_material_scan_next(scan, &item, &error) == OCL_PINLIB_STATUS_DONE,
      "prefix scan should finish"
    );

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_material_scan_close(scan);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void scansGlobPinsByImagePrefixWithoutValidation() {
  const auto path = temp_lmdb_path("scan-glob-prefix");
  const std::string prefix = "glob:img-scan-revision:";
  const std::string object_a = prefix + "rev-a:native";
  const std::string object_b = prefix + "rev-b:sq512:srgb";
  const std::string object_outside = "glob:img-scan-other:rev-c:native";
  ocl_pinlib_pin_prefix_v1 prefix_a = base_prefix();
  prefix_a.byte_length = 128;
  prefix_a.header_length = 64;
  ocl_pinlib_pin_prefix_v1 prefix_b = base_prefix();
  prefix_b.byte_length = 256;
  prefix_b.header_length = 96;

  try {
    seed_pin_fixture(path, object_outside, encode_value(prefix_a));
    seed_pin_fixture(path, object_b, encode_value(prefix_b));
    seed_pin_fixture(path, object_a, encode_value(prefix_a));

    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_readonly_env(path, &error);
    ocl_pinlib_material_scan_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_material_scan_options);
    options.prefix = reinterpret_cast<const std::uint8_t*>(prefix.data());
    options.prefix_length = prefix.size();

    ocl_pinlib_material_scan* scan = nullptr;
    expect(
      ocl_pinlib_material_scan_begin(env, &options, &scan, &error) == OCL_PINLIB_STATUS_OK,
      "glob prefix scan should begin"
    );

    ocl_pinlib_material_scan_item_v1 item{};
    expect(
      ocl_pinlib_material_scan_next(scan, &item, &error) == OCL_PINLIB_STATUS_OK,
      "glob prefix scan should return first revision item"
    );
    expect(scan_object(item) == object_a, "glob prefix scan first object should be sorted object_a");
    expect(item.material.pin.byte_length == prefix_a.byte_length, "glob prefix scan should expose object_a byte length");

    expect(
      ocl_pinlib_material_scan_next(scan, &item, &error) == OCL_PINLIB_STATUS_OK,
      "glob prefix scan should return second revision item"
    );
    expect(scan_object(item) == object_b, "glob prefix scan second object should be sorted object_b");
    expect(item.material.pin.payload_length == prefix_b.byte_length - prefix_b.header_length, "glob prefix scan should expose payload length");

    expect(
      ocl_pinlib_material_scan_next(scan, &item, &error) == OCL_PINLIB_STATUS_DONE,
      "glob prefix scan should stop after matching image revisions"
    );
    ocl_pinlib_material_scan_close(scan);
    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void plansStaleLocks() {
  const auto path = temp_lmdb_path("lock-plan");
  const std::string prefix = "univ:lock-plan-";
  const std::string fresh = prefix + "a-fresh";
  const std::string stale = prefix + "b-stale";
  const std::string invalid = prefix + "c-invalid";
  const std::vector<std::uint8_t> fresh_id(16, 0x11);
  const std::vector<std::uint8_t> stale_id(16, 0x22);
  const auto fresh_lock = encode_lock_value(1000, 9000, fresh_id);
  const auto stale_lock = encode_lock_value(1000, 5000, stale_id);
  const std::vector<std::uint8_t> invalid_lock = { 'n', 'o', 't', '-', 'L', 'C', 'K' };

  try {
    seed_sidecar_fixture(path, "pins:lock", fresh, fresh_lock);
    seed_sidecar_fixture(path, "pins:lock", stale, stale_lock);
    seed_sidecar_fixture(path, "pins:lock", invalid, invalid_lock);
    seed_sidecar_fixture(path, "pins:lock", "corp:lock-plan-outside", stale_lock);

    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_readonly_env(path, &error);
    ocl_pinlib_lock_plan_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_lock_plan_options);
    options.prefix = reinterpret_cast<const std::uint8_t*>(prefix.data());
    options.prefix_length = prefix.size();
    options.now_ms = 5001;

    ocl_pinlib_lock_plan* plan = nullptr;
    expect(
      ocl_pinlib_lock_plan_begin(env, &options, &plan, &error) == OCL_PINLIB_STATUS_OK,
      "stale lock plan should begin"
    );
    expect(plan != nullptr, "stale lock plan handle should be set");

    ocl_pinlib_lock_plan_item_v1 item{};
    expect(
      ocl_pinlib_lock_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_OK,
      "stale lock plan should return expired lock"
    );
    expect(lock_object(item) == stale, "expired lock object should match");
    expect(item.reason == OCL_PINLIB_LOCK_PLAN_REASON_EXPIRED, "expired lock reason should be set");
    expect(item.delete_lock == 1, "expired lock should plan lock deletion");
    expect(item.target_value_length == stale_lock.size(), "expired lock value length should be reported");
    expect(item.lock.created_at_ms == 1000, "expired lock created timestamp should decode");
    expect(item.lock.expires_at_ms == 5000, "expired lock expiry timestamp should decode");
    expect(item.lock.lock_id_length == stale_id.size(), "expired lock id length should decode");
    expect(std::memcmp(item.lock.lock_id, stale_id.data(), stale_id.size()) == 0, "expired lock id should decode");
    expect(item.lock.is_expired == 1, "expired lock should be marked expired");

    expect(
      ocl_pinlib_lock_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_OK,
      "stale lock plan should return invalid lock"
    );
    expect(lock_object(item) == invalid, "invalid lock object should match");
    expect(item.reason == OCL_PINLIB_LOCK_PLAN_REASON_INVALID_LOCK, "invalid lock reason should be set");
    expect(item.delete_lock == 1, "invalid lock should plan lock deletion");
    expect(item.target_value_length == invalid_lock.size(), "invalid lock value length should be reported");
    expect(item.lock.lock_id_length == 0, "invalid lock should not invent lock id facts");

    expect(
      ocl_pinlib_lock_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_DONE,
      "stale lock plan should finish"
    );

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_lock_plan_close(plan);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void summarizesChunkLayoutMaterialStore() {
  const auto path = temp_lmdb_path("summary-chunk-layout");
  const std::string prefix = "univ:summary-chunk-";
  const std::string complete = prefix + "a-complete";
  const std::string incomplete = prefix + "b-incomplete";
  const std::string invalid = prefix + "c-invalid";
  const std::string expired = prefix + "d-expired";
  const std::string orphan_head = prefix + "e-orphan-head";
  const std::string orphan_chunk = prefix + "f-orphan-chunk";
  const std::vector<std::uint8_t> complete_head(5, 0x48);
  const std::vector<std::uint8_t> complete_chunk(7, 0x31);
  const std::vector<std::uint8_t> incomplete_head(6, 0x49);
  const std::vector<std::uint8_t> expired_head(4, 0x50);
  const std::vector<std::uint8_t> expired_chunk(2, 0x32);
  const std::vector<std::uint8_t> orphan_head_value(3, 0x51);
  const std::vector<std::uint8_t> orphan_chunk_value(11, 0x33);
  const std::vector<std::uint8_t> invalid_pin = { 'n', 'o', 't', '-', 'P', 'I', 'N' };

  ocl_pinlib_pin_prefix_v1 complete_prefix = base_prefix();
  complete_prefix.header_length = static_cast<std::uint32_t>(complete_head.size());
  complete_prefix.byte_length = complete_head.size() + complete_chunk.size();
  expect(
    ocl_pinlib_required_chunk_count(complete_chunk.size(), &complete_prefix.chunk_count, nullptr) ==
      OCL_PINLIB_STATUS_OK,
    "complete summary chunk count should compute"
  );

  ocl_pinlib_pin_prefix_v1 incomplete_prefix = base_prefix();
  incomplete_prefix.header_length = static_cast<std::uint32_t>(incomplete_head.size());
  incomplete_prefix.byte_length = incomplete_head.size() + 3;
  expect(
    ocl_pinlib_required_chunk_count(3, &incomplete_prefix.chunk_count, nullptr) ==
      OCL_PINLIB_STATUS_OK,
    "incomplete summary chunk count should compute"
  );

  ocl_pinlib_pin_prefix_v1 expired_prefix = base_prefix();
  expired_prefix.header_length = static_cast<std::uint32_t>(expired_head.size());
  expired_prefix.byte_length = expired_head.size() + expired_chunk.size();
  expired_prefix.expires_at_ms = 1500;
  expect(
    ocl_pinlib_required_chunk_count(expired_chunk.size(), &expired_prefix.chunk_count, nullptr) ==
      OCL_PINLIB_STATUS_OK,
    "expired summary chunk count should compute"
  );

  try {
    seed_material_fixture(path, complete, encode_value(complete_prefix), &complete_head, { complete_chunk });
    seed_material_fixture(path, incomplete, encode_value(incomplete_prefix), &incomplete_head, {});
    seed_pin_fixture(path, invalid, invalid_pin);
    seed_material_fixture(path, expired, encode_value(expired_prefix), &expired_head, { expired_chunk });
    seed_sidecar_fixture(path, "head", orphan_head, orphan_head_value);
    seed_sidecar_fixture(path, "chnk", fixture_chunk_key(orphan_chunk, 0), orphan_chunk_value);

    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_readonly_env(path, &error);

    ocl_pinlib_material_summary_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_material_summary_options);
    options.prefix = reinterpret_cast<const std::uint8_t*>(prefix.data());
    options.prefix_length = prefix.size();
    options.now_ms = 2000;
    ocl_pinlib_material_summary_v1 summary{};
    expect(
      ocl_pinlib_summarize_material_v1(env, &options, &summary, &error) ==
        OCL_PINLIB_STATUS_OK,
      "chunk-layout summary should run"
    );
    expect(summary.pin_count == 4, "summary should count all pins under prefix");
    expect(summary.decoded_pin_count == 3, "summary should count decoded pins");
    expect(summary.invalid_pin_count == 1, "summary should count invalid pins");
    expect(summary.material_status_counts[OCL_PINLIB_MATERIAL_COMPLETE] == 2, "summary should count complete materials");
    expect(summary.material_status_counts[OCL_PINLIB_MATERIAL_INCOMPLETE] == 1, "summary should count incomplete materials");
    expect(summary.material_status_counts[OCL_PINLIB_MATERIAL_CORRUPT] == 1, "summary should count corrupt materials");
    expect(summary.gc_candidate_count == 5, "summary should count GC candidates");
    expect(summary.gc_reason_counts[OCL_PINLIB_GC_REASON_INVALID_PIN] == 1, "summary should count invalid-pin GC reason");
    expect(summary.gc_reason_counts[OCL_PINLIB_GC_REASON_INCOMPLETE] == 1, "summary should count incomplete GC reason");
    expect(summary.gc_reason_counts[OCL_PINLIB_GC_REASON_EXPIRED] == 1, "summary should count expired GC reason");
    expect(summary.gc_reason_counts[OCL_PINLIB_GC_REASON_ORPHAN_HEAD] == 1, "summary should count orphan head GC reason");
    expect(summary.gc_reason_counts[OCL_PINLIB_GC_REASON_ORPHAN_CHUNK] == 1, "summary should count orphan chunk GC reason");
    expect(summary.contiguous_pin_count == 3, "summary should count contiguous pins");
    expect(summary.planned_chunk_count == 3, "summary should count planned chunks");
    expect(summary.sidecar_head_count == 4, "summary should count physical head values");
    expect(summary.sidecar_chunk_count == 3, "summary should count physical chunk values");
    expect(summary.orphan_head_count == 1, "summary should count orphan heads");
    expect(summary.orphan_chunk_count == 1, "summary should count orphan chunks");
    expect(summary.payload_bytes == complete_chunk.size() + 3 + expired_chunk.size(), "summary payload bytes should be logical");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void plansAndExecutesChunkLayoutGcCandidates() {
  const auto path = temp_lmdb_path("gc-chunk-layout");
  const std::string prefix = "univ:gc-chunk-layout-";
  const std::string incomplete = prefix + "a-incomplete";
  const std::string orphan_head = prefix + "b-orphan-head";
  const std::string orphan_chunk = prefix + "c-orphan-chunk";
  const std::vector<std::uint8_t> head(9, 0x48);
  const std::vector<std::uint8_t> orphan_head_value(5, 0x51);
  const std::vector<std::uint8_t> orphan_chunk_value(13, 0x33);

  ocl_pinlib_pin_prefix_v1 incomplete_prefix = base_prefix();
  incomplete_prefix.header_length = static_cast<std::uint32_t>(head.size());
  incomplete_prefix.byte_length = head.size() + 7;
  expect(
    ocl_pinlib_required_chunk_count(7, &incomplete_prefix.chunk_count, nullptr) ==
      OCL_PINLIB_STATUS_OK,
    "GC incomplete chunk count should compute"
  );
  const auto incomplete_pin = encode_value(incomplete_prefix);

  try {
    seed_material_fixture(path, incomplete, incomplete_pin, &head, {});
    seed_sidecar_fixture(path, "head", orphan_head, orphan_head_value);
    seed_sidecar_fixture(path, "chnk", fixture_chunk_key(orphan_chunk, 0), orphan_chunk_value);

    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_readonly_env(path, &error);
    ocl_pinlib_gc_plan_options plan_options{};
    plan_options.version = OCL_PINLIB_ABI_VERSION;
    plan_options.size = sizeof(ocl_pinlib_gc_plan_options);
    plan_options.prefix = reinterpret_cast<const std::uint8_t*>(prefix.data());
    plan_options.prefix_length = prefix.size();
    plan_options.now_ms = 5000;

    ocl_pinlib_gc_plan* plan = nullptr;
    expect(
      ocl_pinlib_gc_plan_begin(env, &plan_options, &plan, &error) == OCL_PINLIB_STATUS_OK,
      "chunk-layout GC plan should begin"
    );
    ocl_pinlib_gc_plan_item_v1 item{};
    expect(
      ocl_pinlib_gc_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_OK,
      "chunk-layout GC plan should return incomplete pin"
    );
    expect(gc_object(item) == incomplete, "incomplete GC object should match");
    expect(item.reason == OCL_PINLIB_GC_REASON_INCOMPLETE, "incomplete GC reason should be set");
    expect(item.target == OCL_PINLIB_GC_TARGET_PIN, "incomplete GC target should be pin");
    expect(item.delete_pin == 1, "incomplete GC should delete pin");
    expect(item.delete_head == 1, "incomplete GC should delete head");
    expect(item.delete_chunk_count == 1, "incomplete GC should plan referenced chunk deletion");
    expect(item.material.reason == OCL_PINLIB_MATERIAL_REASON_MISSING_CHUNK, "incomplete material reason should be missing chunk");

    expect(
      ocl_pinlib_gc_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_OK,
      "chunk-layout GC plan should return orphan head"
    );
    expect(gc_object(item) == orphan_head, "orphan head object should match");
    expect(gc_target_key(item) == fixture_head_key(orphan_head), "orphan head target key should be physical head key");
    expect(item.reason == OCL_PINLIB_GC_REASON_ORPHAN_HEAD, "orphan head reason should be set");
    expect(item.target == OCL_PINLIB_GC_TARGET_HEAD, "orphan head target should be head");
    expect(item.delete_head == 1, "orphan head should plan head deletion");

    expect(
      ocl_pinlib_gc_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_OK,
      "chunk-layout GC plan should return orphan chunk"
    );
    expect(gc_object(item) == orphan_chunk, "orphan chunk object should match");
    expect(gc_target_key(item) == fixture_chunk_key(orphan_chunk, 0), "orphan chunk target key should be physical chunk key");
    expect(item.reason == OCL_PINLIB_GC_REASON_ORPHAN_CHUNK, "orphan chunk reason should be set");
    expect(item.target == OCL_PINLIB_GC_TARGET_CHNK, "orphan chunk target should be chnk");
    expect(item.delete_chunk_count == 1, "orphan chunk should plan one chunk deletion");

    expect(
      ocl_pinlib_gc_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_DONE,
      "chunk-layout GC plan should finish"
    );
    ocl_pinlib_gc_plan_close(plan);
    ocl_pinlib_env_close(env);

    env = open_writable_env(path, &error);
    ocl_pinlib_gc_execute_options execute_options{};
    execute_options.version = OCL_PINLIB_ABI_VERSION;
    execute_options.size = sizeof(ocl_pinlib_gc_execute_options);
    execute_options.now_ms = 5000;
    ocl_pinlib_gc_execute_result_v1 execute_result{};

    execute_options.object = reinterpret_cast<const std::uint8_t*>(incomplete.data());
    execute_options.object_length = incomplete.size();
    execute_options.target_key = reinterpret_cast<const std::uint8_t*>(incomplete.data());
    execute_options.target_key_length = incomplete.size();
    execute_options.reason = OCL_PINLIB_GC_REASON_INCOMPLETE;
    execute_options.target = OCL_PINLIB_GC_TARGET_PIN;
    expect(
      ocl_pinlib_gc_execute_v1(env, &execute_options, &execute_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "incomplete pin GC execute should run"
    );
    expect(execute_result.applied == 1, "incomplete pin GC should apply");
    expect(execute_result.deleted_pin == 1, "incomplete pin GC should delete pin");
    expect(execute_result.deleted_head == 1, "incomplete pin GC should delete head");
    expect(execute_result.deleted_chunk_count == 0, "incomplete pin GC should not invent missing chunk deletes");

    const std::string orphan_head_key = fixture_head_key(orphan_head);
    execute_options.object = reinterpret_cast<const std::uint8_t*>(orphan_head.data());
    execute_options.object_length = orphan_head.size();
    execute_options.target_key = reinterpret_cast<const std::uint8_t*>(orphan_head_key.data());
    execute_options.target_key_length = orphan_head_key.size();
    execute_options.reason = OCL_PINLIB_GC_REASON_ORPHAN_HEAD;
    execute_options.target = OCL_PINLIB_GC_TARGET_HEAD;
    expect(
      ocl_pinlib_gc_execute_v1(env, &execute_options, &execute_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "orphan head GC execute should run"
    );
    expect(execute_result.applied == 1, "orphan head GC should apply");
    expect(execute_result.deleted_head == 1, "orphan head GC should delete head");
    expect(execute_result.deleted_value_bytes == orphan_head_value.size(), "orphan head GC should report bytes");

    const std::string orphan_chunk_key = fixture_chunk_key(orphan_chunk, 0);
    execute_options.object = reinterpret_cast<const std::uint8_t*>(orphan_chunk.data());
    execute_options.object_length = orphan_chunk.size();
    execute_options.target_key = reinterpret_cast<const std::uint8_t*>(orphan_chunk_key.data());
    execute_options.target_key_length = orphan_chunk_key.size();
    execute_options.reason = OCL_PINLIB_GC_REASON_ORPHAN_CHUNK;
    execute_options.target = OCL_PINLIB_GC_TARGET_CHNK;
    expect(
      ocl_pinlib_gc_execute_v1(env, &execute_options, &execute_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "orphan chunk GC execute should run"
    );
    expect(execute_result.applied == 1, "orphan chunk GC should apply");
    expect(execute_result.deleted_chunk_count == 1, "orphan chunk GC should delete chunk");
    expect(execute_result.deleted_payload_length == orphan_chunk_value.size(), "orphan chunk GC should report payload bytes");

    ocl_pinlib_material_summary_options summary_options{};
    summary_options.version = OCL_PINLIB_ABI_VERSION;
    summary_options.size = sizeof(ocl_pinlib_material_summary_options);
    summary_options.prefix = reinterpret_cast<const std::uint8_t*>(prefix.data());
    summary_options.prefix_length = prefix.size();
    summary_options.now_ms = 5000;
    ocl_pinlib_material_summary_v1 summary{};
    expect(
      ocl_pinlib_summarize_material_v1(env, &summary_options, &summary, &error) ==
        OCL_PINLIB_STATUS_OK,
      "post-GC summary should run"
    );
    expect(summary.pin_count == 0, "post-GC summary should have no pins");
    expect(summary.sidecar_head_count == 0, "post-GC summary should have no heads");
    expect(summary.sidecar_chunk_count == 0, "post-GC summary should have no chunks");
    expect(summary.gc_candidate_count == 0, "post-GC summary should have no candidates");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void commitsSingleShotMaterial() {
  const auto path = temp_lmdb_path("commit-single-shot");
  const std::string object = "univ:commit-single-shot:sq512:srgb";
  const std::vector<std::uint8_t> head(64, 0x48);
  const std::vector<std::uint8_t> payload(33, 0x62);
  const std::vector<std::uint8_t> lock_id(16, 0x77);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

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
    options.now_ms = 5000;
    options.pin_created_at_ms = 5000;
    options.pin_updated_at_ms = 5001;
    options.lock_expires_at_ms = 9000;

    ocl_pinlib_blob_commit_result_v1 result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "single-shot commit should succeed"
    );
    expect(result.byte_length == head.size() + payload.size(), "single-shot commit should report byte length");
    expect(result.header_length == head.size(), "single-shot commit should report header length");
    expect(result.payload_length == payload.size(), "single-shot commit should report payload length");
    expect(result.pin_value_length == OCL_PINLIB_NATIVE_PIN_PREFIX_V1_SIZE + 1, "single-shot commit should use default empty pin body");
    expect(result.replaced_expired_lock == 0, "fresh single-shot commit should not replace an expired lock");

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "committed material should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_COMPLETE, "committed material should be complete");
    expect(inspected.head_length == head.size(), "committed material head length should match");
    expect(inspected.payload_bytes_present == payload.size(), "committed material payload bytes should match");
    expect(inspected.is_contiguous == 1, "committed material should use contiguous aggregation");
    expect(inspected.pin.chunk_count == 1, "small committed material should use one chunk");
    expect(inspected.pin.created_at_ms == 5000, "committed material created timestamp should match");
    expect(inspected.pin.updated_at_ms == 5001, "committed material updated timestamp should match");
    expect(inspected.pin.byte_length == head.size() + payload.size(), "committed material pin byte length should match");

    ocl_pinlib_lock_plan_options lock_options{};
    lock_options.version = OCL_PINLIB_ABI_VERSION;
    lock_options.size = sizeof(ocl_pinlib_lock_plan_options);
    lock_options.prefix = reinterpret_cast<const std::uint8_t*>(object.data());
    lock_options.prefix_length = object.size();
    lock_options.now_ms = 9001;
    ocl_pinlib_lock_plan* lock_plan = nullptr;
    expect(
      ocl_pinlib_lock_plan_begin(env, &lock_options, &lock_plan, &error) == OCL_PINLIB_STATUS_OK,
      "post-commit lock plan should begin"
    );
    ocl_pinlib_lock_plan_item_v1 lock_item{};
    expect(
      ocl_pinlib_lock_plan_next(lock_plan, &lock_item, &error) == OCL_PINLIB_STATUS_DONE,
      "committed material should not leave a lock"
    );
    ocl_pinlib_lock_plan_close(lock_plan);

    expect(
      ocl_pinlib_commit_blob_material_v1(env, &options, &result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "duplicate single-shot commit should be a successful no-op"
    );

    const std::vector<std::uint8_t> ignored_head(17, 0x41);
    const std::vector<std::uint8_t> ignored_payload(19, 0x42);
    options.head = ignored_head.data();
    options.head_length = ignored_head.size();
    options.payload = ignored_payload.data();
    options.payload_length = ignored_payload.size();
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &options, &result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "duplicate content-addressed commit should return ok without evaluating supplied material"
    );

    std::vector<std::uint8_t> read(head.size() + payload.size());
    ocl_pinlib_material_read_options read_options{};
    read_options.version = OCL_PINLIB_ABI_VERSION;
    read_options.size = sizeof(ocl_pinlib_material_read_options);
    read_options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    read_options.object_length = object.size();
    read_options.out = read.data();
    read_options.out_length = read.size();
    ocl_pinlib_material_read_result_v1 read_result{};
    expect(
      ocl_pinlib_read_material_range_v1(env, &read_options, &read_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "duplicate no-op material should still read"
    );
    std::vector<std::uint8_t> expected = head;
    expected.insert(expected.end(), payload.begin(), payload.end());
    expect(read == expected, "duplicate no-op commit should not replace existing material bytes");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void commitsBlobMaterialBatch() {
  const auto path = temp_lmdb_path("commit-blob-batch");
  const std::string object_a = "univ:commit-blob-batch:a";
  const std::string object_b = "univ:commit-blob-batch:b";
  const std::vector<std::uint8_t> head_a(23, 0x41);
  const std::vector<std::uint8_t> payload_a(31, 0x61);
  const std::vector<std::uint8_t> head_b(29, 0x42);
  const std::vector<std::uint8_t> payload_b(37, 0x62);
  const std::vector<std::uint8_t> lock_id_a(16, 0x7a);
  const std::vector<std::uint8_t> lock_id_b(16, 0x7b);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options items[2]{};
    items[0].version = OCL_PINLIB_ABI_VERSION;
    items[0].size = sizeof(ocl_pinlib_blob_commit_options);
    items[0].object = reinterpret_cast<const std::uint8_t*>(object_a.data());
    items[0].object_length = object_a.size();
    items[0].head = head_a.data();
    items[0].head_length = head_a.size();
    items[0].payload = payload_a.data();
    items[0].payload_length = payload_a.size();
    items[0].lock_id = lock_id_a.data();
    items[0].lock_id_length = lock_id_a.size();
    items[0].now_ms = 6000;
    items[0].pin_created_at_ms = 6000;
    items[0].pin_updated_at_ms = 6001;
    items[0].lock_expires_at_ms = 9000;
    items[1] = items[0];
    items[1].object = reinterpret_cast<const std::uint8_t*>(object_b.data());
    items[1].object_length = object_b.size();
    items[1].head = head_b.data();
    items[1].head_length = head_b.size();
    items[1].payload = payload_b.data();
    items[1].payload_length = payload_b.size();
    items[1].lock_id = lock_id_b.data();
    items[1].lock_id_length = lock_id_b.size();

    ocl_pinlib_blob_commit_result_v1 results[2]{};
    ocl_pinlib_blob_commit_batch_options batch{};
    batch.version = OCL_PINLIB_ABI_VERSION;
    batch.size = sizeof(ocl_pinlib_blob_commit_batch_options);
    batch.items = items;
    batch.item_count = 2;
    batch.results = results;
    batch.results_count = 2;
    ocl_pinlib_blob_commit_batch_result_v1 batch_result{};
    expect(
      ocl_pinlib_commit_blob_material_batch_v1(env, &batch, &batch_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "blob batch commit should succeed"
    );
    expect(batch_result.item_count == 2, "blob batch should report item count");
    expect(batch_result.committed_count == 2, "blob batch should commit both fresh items");
    expect(batch_result.existing_count == 0, "fresh blob batch should not report existing items");
    expect(results[0].byte_length == head_a.size() + payload_a.size(), "first blob result byte length should match");
    expect(results[1].byte_length == head_b.size() + payload_b.size(), "second blob result byte length should match");

    std::vector<std::uint8_t> read_a(head_a.size() + payload_a.size());
    ocl_pinlib_material_read_options read_options{};
    read_options.version = OCL_PINLIB_ABI_VERSION;
    read_options.size = sizeof(ocl_pinlib_material_read_options);
    read_options.object = reinterpret_cast<const std::uint8_t*>(object_a.data());
    read_options.object_length = object_a.size();
    read_options.out = read_a.data();
    read_options.out_length = read_a.size();
    ocl_pinlib_material_read_result_v1 read_result{};
    expect(
      ocl_pinlib_read_material_range_v1(env, &read_options, &read_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "batch committed first material should read"
    );
    std::vector<std::uint8_t> expected_a = head_a;
    expected_a.insert(expected_a.end(), payload_a.begin(), payload_a.end());
    expect(read_a == expected_a, "batch committed first material bytes should match");

    expect(
      ocl_pinlib_commit_blob_material_batch_v1(env, &batch, &batch_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "duplicate blob batch commit should be a successful no-op"
    );
    expect(batch_result.committed_count == 0, "duplicate blob batch should not commit items");
    expect(batch_result.existing_count == 2, "duplicate blob batch should report existing items");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

struct ReaderCommitFixture {
  const std::vector<std::uint8_t>* bytes = nullptr;
  int calls = 0;
};

int read_fixture_payload(
  void* user_data,
  std::uint64_t offset,
  std::uint8_t* out,
  std::size_t out_length,
  std::size_t* bytes_read
) {
  auto* fixture = static_cast<ReaderCommitFixture*>(user_data);
  if (!fixture || !fixture->bytes || !bytes_read) return 1;
  fixture->calls += 1;
  if (offset > fixture->bytes->size()) return 1;
  const std::size_t take = std::min<std::size_t>(
    out_length,
    fixture->bytes->size() - static_cast<std::size_t>(offset)
  );
  std::copy_n(
    fixture->bytes->data() + static_cast<std::ptrdiff_t>(offset),
    take,
    out
  );
  *bytes_read = take;
  return 0;
}

void commitsReaderMaterialBatch() {
  const auto path = temp_lmdb_path("commit-reader-batch");
  const std::string object_a = "univ:commit-reader-batch:a";
  const std::string object_b = "univ:commit-reader-batch:b";
  const std::vector<std::uint8_t> head_a(21, 0x51);
  const std::vector<std::uint8_t> payload_a(31, 0x71);
  const std::vector<std::uint8_t> head_b(27, 0x52);
  const std::vector<std::uint8_t> payload_b(
    static_cast<std::size_t>(OCL_PINLIB_CHUNK_SIZE) + 17,
    0x72
  );
  const std::vector<std::uint8_t> lock_id_a(16, 0x6a);
  const std::vector<std::uint8_t> lock_id_b(16, 0x6b);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);
    ReaderCommitFixture fixture_a{ &payload_a };
    ReaderCommitFixture fixture_b{ &payload_b };

    ocl_pinlib_reader_commit_options items[2]{};
    items[0].version = OCL_PINLIB_ABI_VERSION;
    items[0].size = sizeof(ocl_pinlib_reader_commit_options);
    items[0].object = reinterpret_cast<const std::uint8_t*>(object_a.data());
    items[0].object_length = object_a.size();
    items[0].head = head_a.data();
    items[0].head_length = head_a.size();
    items[0].payload_length = payload_a.size();
    items[0].read_at = read_fixture_payload;
    items[0].user_data = &fixture_a;
    items[0].lock_id = lock_id_a.data();
    items[0].lock_id_length = lock_id_a.size();
    items[0].now_ms = 6100;
    items[0].pin_created_at_ms = 6100;
    items[0].pin_updated_at_ms = 6101;
    items[0].lock_expires_at_ms = 9000;
    items[1] = items[0];
    items[1].object = reinterpret_cast<const std::uint8_t*>(object_b.data());
    items[1].object_length = object_b.size();
    items[1].head = head_b.data();
    items[1].head_length = head_b.size();
    items[1].payload_length = payload_b.size();
    items[1].user_data = &fixture_b;
    items[1].lock_id = lock_id_b.data();
    items[1].lock_id_length = lock_id_b.size();

    ocl_pinlib_blob_commit_result_v1 results[2]{};
    ocl_pinlib_reader_commit_batch_options batch{};
    batch.version = OCL_PINLIB_ABI_VERSION;
    batch.size = sizeof(ocl_pinlib_reader_commit_batch_options);
    batch.items = items;
    batch.item_count = 2;
    batch.results = results;
    batch.results_count = 2;
    ocl_pinlib_blob_commit_batch_result_v1 batch_result{};
    expect(
      ocl_pinlib_commit_reader_material_batch_v1(env, &batch, &batch_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "reader batch commit should succeed"
    );
    expect(batch_result.item_count == 2, "reader batch should report item count");
    expect(batch_result.committed_count == 2, "reader batch should commit both fresh items");
    expect(batch_result.existing_count == 0, "fresh reader batch should not report existing items");
    expect(results[0].byte_length == head_a.size() + payload_a.size(), "first reader result byte length should match");
    expect(results[1].byte_length == head_b.size() + payload_b.size(), "second reader result byte length should match");
    expect(fixture_a.calls == 1, "small reader payload should be read once");
    expect(fixture_b.calls == 2, "chunk-spanning reader payload should be read in exact chunks");

    std::vector<std::uint8_t> read_b(head_b.size() + payload_b.size());
    ocl_pinlib_material_read_options read_options{};
    read_options.version = OCL_PINLIB_ABI_VERSION;
    read_options.size = sizeof(ocl_pinlib_material_read_options);
    read_options.object = reinterpret_cast<const std::uint8_t*>(object_b.data());
    read_options.object_length = object_b.size();
    read_options.out = read_b.data();
    read_options.out_length = read_b.size();
    ocl_pinlib_material_read_result_v1 read_result{};
    expect(
      ocl_pinlib_read_material_range_v1(env, &read_options, &read_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "reader batch committed material should read"
    );
    std::vector<std::uint8_t> expected_b = head_b;
    expected_b.insert(expected_b.end(), payload_b.begin(), payload_b.end());
    expect(read_b == expected_b, "reader batch committed material bytes should match");

    fixture_a.calls = 0;
    fixture_b.calls = 0;
    expect(
      ocl_pinlib_commit_reader_material_batch_v1(env, &batch, &batch_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "duplicate reader batch commit should be a successful no-op"
    );
    expect(batch_result.committed_count == 0, "duplicate reader batch should not commit items");
    expect(batch_result.existing_count == 2, "duplicate reader batch should report existing items");
    expect(fixture_a.calls == 0 && fixture_b.calls == 0, "duplicate reader batch should not read existing payloads");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void commitsSingleShotGlobMaterial() {
  const auto path = temp_lmdb_path("commit-glob-single-shot");
  const std::string object = "glob:img-commit-glob:rev-pinlib-commit:native";
  const std::vector<std::uint8_t> head(19, 0x48);
  const std::vector<std::uint8_t> payload(23, 0x62);
  const std::vector<std::uint8_t> lock_id(16, 0x78);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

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
    options.now_ms = 5000;
    options.pin_created_at_ms = 5000;
    options.pin_updated_at_ms = 5001;
    options.lock_expires_at_ms = 9000;

    ocl_pinlib_blob_commit_result_v1 result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "glob single-shot commit should succeed"
    );
    expect(result.byte_length == head.size() + payload.size(), "glob single-shot commit should report byte length");

    std::vector<std::uint8_t> read(head.size() + payload.size());
    ocl_pinlib_material_read_options read_options{};
    read_options.version = OCL_PINLIB_ABI_VERSION;
    read_options.size = sizeof(ocl_pinlib_material_read_options);
    read_options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    read_options.object_length = object.size();
    read_options.out = read.data();
    read_options.out_length = read.size();
    ocl_pinlib_material_read_result_v1 read_result{};
    expect(
      ocl_pinlib_read_material_range_v1(env, &read_options, &read_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "glob single-shot material read should succeed"
    );
    std::vector<std::uint8_t> expected = head;
    expected.insert(expected.end(), payload.begin(), payload.end());
    expect(read == expected, "glob single-shot read should return head plus payload");
    expect(read_result.is_contiguous == 1, "glob single-shot read should report contiguous aggregation");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void overwritesSingleShotMaterialWhenRequested() {
  const auto path = temp_lmdb_path("commit-overwrite");
  const std::string object = "univ:commit-overwrite:native";
  const std::vector<std::uint8_t> lock_id(16, 0x23);
  const std::vector<std::uint8_t> first_head(13, 0x31);
  const std::vector<std::uint8_t> first_payload(17, 0x32);
  const std::vector<std::uint8_t> second_head(19, 0x41);
  const std::vector<std::uint8_t> second_payload(23, 0x42);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_blob_commit_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_blob_commit_options);
    options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    options.object_length = object.size();
    options.head = first_head.data();
    options.head_length = first_head.size();
    options.payload = first_payload.data();
    options.payload_length = first_payload.size();
    options.lock_id = lock_id.data();
    options.lock_id_length = lock_id.size();
    options.now_ms = 5100;
    options.pin_created_at_ms = 5100;
    options.pin_updated_at_ms = 5101;
    options.lock_expires_at_ms = 9000;

    ocl_pinlib_blob_commit_result_v1 result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "initial overwrite fixture commit should succeed"
    );

    options.head = second_head.data();
    options.head_length = second_head.size();
    options.payload = second_payload.data();
    options.payload_length = second_payload.size();
    options.now_ms = 5200;
    options.pin_created_at_ms = 5200;
    options.pin_updated_at_ms = 5201;
    options.lock_expires_at_ms = 9100;
    options.flags = OCL_PINLIB_WRITE_OVERWRITE;
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "flagged single-shot commit should overwrite existing material"
    );
    expect(result.header_length == second_head.size(), "overwrite result should report replacement head length");
    expect(result.payload_length == second_payload.size(), "overwrite result should report replacement payload length");

    std::vector<std::uint8_t> read(second_head.size() + second_payload.size());
    ocl_pinlib_material_read_options read_options{};
    read_options.version = OCL_PINLIB_ABI_VERSION;
    read_options.size = sizeof(ocl_pinlib_material_read_options);
    read_options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    read_options.object_length = object.size();
    read_options.out = read.data();
    read_options.out_length = read.size();
    ocl_pinlib_material_read_result_v1 read_result{};
    expect(
      ocl_pinlib_read_material_range_v1(env, &read_options, &read_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "overwritten material should read"
    );
    std::vector<std::uint8_t> expected = second_head;
    expected.insert(expected.end(), second_payload.begin(), second_payload.end());
    expect(read == expected, "flagged overwrite should replace stored material bytes");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void replacesExpiredLockForSingleShotCommit() {
  const auto path = temp_lmdb_path("commit-expired-lock");
  const std::string object = "univ:commit-expired-lock:sq512:srgb";
  const std::vector<std::uint8_t> stale_id(16, 0x11);
  const std::vector<std::uint8_t> lock_id(16, 0x22);
  const auto stale_lock = encode_lock_value(1000, 2000, stale_id);
  const std::vector<std::uint8_t> head(64, 0x48);
  const std::vector<std::uint8_t> payload(33, 0x62);

  try {
    seed_sidecar_fixture(path, "pins:lock", object, stale_lock);
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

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
    options.now_ms = 5000;
    options.pin_created_at_ms = 5000;
    options.pin_updated_at_ms = 5001;
    options.lock_expires_at_ms = 9000;

    ocl_pinlib_blob_commit_result_v1 result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "single-shot commit should replace expired lock"
    );
    expect(result.replaced_expired_lock == 1, "single-shot commit should report expired lock replacement");

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "expired-lock single-shot commit should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_COMPLETE, "expired-lock single-shot commit should be complete");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void rejectsActiveLockForSingleShotCommit() {
  const auto path = temp_lmdb_path("commit-active-lock");
  const std::string object = "univ:commit-active-lock:sq512:srgb";
  const std::vector<std::uint8_t> active_id(16, 0x11);
  const std::vector<std::uint8_t> lock_id(16, 0x22);
  const auto active_lock = encode_lock_value(1000, 9000, active_id);
  const std::vector<std::uint8_t> head(64, 0x48);
  const std::vector<std::uint8_t> payload(33, 0x62);

  try {
    seed_sidecar_fixture(path, "pins:lock", object, active_lock);
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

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
    options.now_ms = 5000;
    options.pin_created_at_ms = 5000;
    options.pin_updated_at_ms = 5001;
    options.lock_expires_at_ms = 9000;

    ocl_pinlib_blob_commit_result_v1 result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &options, &result, &error) ==
        OCL_PINLIB_STATUS_LOCKED,
      "single-shot commit should reject active lock"
    );

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "active-lock rejected material should inspect as missing"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_MISSING, "active-lock rejected material should not publish pin");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void commitsChunkedMaterial() {
  const auto path = temp_lmdb_path("commit-chunked");
  const std::string object = "univ:commit-chunked:sq2048:srgb";
  const std::vector<std::uint8_t> head(64, 0x48);
  const std::vector<std::uint8_t> chunk_0(static_cast<std::size_t>(OCL_PINLIB_CHUNK_SIZE), 0x31);
  const std::vector<std::uint8_t> chunk_1(7, 0x32);
  const std::vector<std::uint8_t> lock_id(16, 0x77);
  const std::uint64_t payload_length = OCL_PINLIB_CHUNK_SIZE + chunk_1.size();

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_chunked_write_begin_options begin_options{};
    begin_options.version = OCL_PINLIB_ABI_VERSION;
    begin_options.size = sizeof(ocl_pinlib_chunked_write_begin_options);
    begin_options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    begin_options.object_length = object.size();
    begin_options.head = head.data();
    begin_options.head_length = head.size();
    begin_options.payload_length = payload_length;
    begin_options.lock_id = lock_id.data();
    begin_options.lock_id_length = lock_id.size();
    begin_options.now_ms = 5000;
    begin_options.pin_created_at_ms = 5000;
    begin_options.pin_updated_at_ms = 5001;
    begin_options.lock_expires_at_ms = 9000;

    ocl_pinlib_chunked_write* write = nullptr;
    ocl_pinlib_chunked_write_begin_result_v1 begin_result{};
    expect(
      ocl_pinlib_chunked_write_begin(env, &begin_options, &write, &begin_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "chunked write begin should succeed"
    );
    expect(write != nullptr, "chunked write handle should be set");
    expect(begin_result.byte_length == head.size() + payload_length, "chunked begin should report byte length");
    expect(begin_result.header_length == head.size(), "chunked begin should report head length");
    expect(begin_result.payload_length == payload_length, "chunked begin should report payload length");
    expect(begin_result.chunk_count == 2, "chunked begin should report chunk count");
    expect(begin_result.replaced_expired_lock == 0, "fresh chunked begin should not replace a lock");

    ocl_pinlib_chunked_write_chunk_options chunk_options{};
    chunk_options.version = OCL_PINLIB_ABI_VERSION;
    chunk_options.size = sizeof(ocl_pinlib_chunked_write_chunk_options);
    chunk_options.chunk_number = 1;
    chunk_options.chunk = chunk_1.data();
    chunk_options.chunk_length = chunk_1.size();
    chunk_options.now_ms = 5002;
    ocl_pinlib_chunked_write_chunk_result_v1 chunk_result{};
    expect(
      ocl_pinlib_chunked_write_chunk(write, &chunk_options, &chunk_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "chunked write should accept last chunk first"
    );
    expect(chunk_result.chunk_number == 1, "chunk write should report chunk number");
    expect(chunk_result.chunk_length == chunk_1.size(), "chunk write should report chunk length");

    chunk_options.chunk_number = 0;
    chunk_options.chunk = chunk_0.data();
    chunk_options.chunk_length = chunk_0.size();
    expect(
      ocl_pinlib_chunked_write_chunk(write, &chunk_options, &chunk_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "chunked write should accept first chunk"
    );

    ocl_pinlib_chunked_write_finish_options finish_options{};
    finish_options.version = OCL_PINLIB_ABI_VERSION;
    finish_options.size = sizeof(ocl_pinlib_chunked_write_finish_options);
    finish_options.now_ms = 5003;
    ocl_pinlib_chunked_write_finish_result_v1 finish_result{};
    expect(
      ocl_pinlib_chunked_write_finish(write, &finish_options, &finish_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "chunked write finish should publish pin"
    );
    expect(finish_result.byte_length == head.size() + payload_length, "chunked finish should report byte length");
    expect(finish_result.header_length == head.size(), "chunked finish should report head length");
    expect(finish_result.payload_length == payload_length, "chunked finish should report payload length");
    expect(finish_result.chunk_count == 2, "chunked finish should report chunk count");
    expect(finish_result.pin_value_length == OCL_PINLIB_NATIVE_PIN_PREFIX_V1_SIZE + 1, "chunked finish should use empty pin body");

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "committed chunked material should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_COMPLETE, "committed chunked material should be complete");
    expect(inspected.is_contiguous == 1, "committed chunked material should be chunked");
    expect(inspected.checked_chunk_count == 2, "committed chunked material should check both chunks");
    expect(inspected.payload_bytes_present == payload_length, "committed chunked payload bytes should match");
    expect(inspected.pin.chunk_count == 2, "committed contiguous pin should store chunk count");

    ocl_pinlib_lock_plan_options lock_options{};
    lock_options.version = OCL_PINLIB_ABI_VERSION;
    lock_options.size = sizeof(ocl_pinlib_lock_plan_options);
    lock_options.prefix = reinterpret_cast<const std::uint8_t*>(object.data());
    lock_options.prefix_length = object.size();
    lock_options.now_ms = 9001;
    ocl_pinlib_lock_plan* lock_plan = nullptr;
    expect(
      ocl_pinlib_lock_plan_begin(env, &lock_options, &lock_plan, &error) == OCL_PINLIB_STATUS_OK,
      "post-chunked-commit lock plan should begin"
    );
    ocl_pinlib_lock_plan_item_v1 lock_item{};
    expect(
      ocl_pinlib_lock_plan_next(lock_plan, &lock_item, &error) == OCL_PINLIB_STATUS_DONE,
      "committed chunked material should not leave a lock"
    );
    ocl_pinlib_lock_plan_close(lock_plan);

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_chunked_write_close(write);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void materialWriteStoresSmallPayloadAsSingleChunk() {
  const auto path = temp_lmdb_path("material-write-small-chunk");
  const std::string object = "univ:material-write-small-chunk:sq512:srgb";
  const std::vector<std::uint8_t> head(17, 0x48);
  const std::vector<std::uint8_t> first(11, 0x61);
  const std::vector<std::uint8_t> second(13, 0x62);
  const std::vector<std::uint8_t> lock_id(16, 0x81);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_material_write_begin_options begin_options{};
    begin_options.version = OCL_PINLIB_ABI_VERSION;
    begin_options.size = sizeof(ocl_pinlib_material_write_begin_options);
    begin_options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    begin_options.object_length = object.size();
    begin_options.head = head.data();
    begin_options.head_length = head.size();
    begin_options.lock_id = lock_id.data();
    begin_options.lock_id_length = lock_id.size();
    begin_options.now_ms = 5000;
    begin_options.pin_created_at_ms = 5000;
    begin_options.pin_updated_at_ms = 5001;
    begin_options.lock_expires_at_ms = 9000;

    ocl_pinlib_material_write* write = nullptr;
    ocl_pinlib_material_write_begin_result_v1 begin_result{};
    expect(
      ocl_pinlib_material_write_begin(env, &begin_options, &write, &begin_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "small material write begin should succeed"
    );
    expect(write != nullptr, "small material write handle should be set");
    expect(begin_result.header_length == head.size(), "small material begin should report head length");
    expect(begin_result.chunk_size == OCL_PINLIB_CHUNK_SIZE, "small material begin should report chunk size");

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "unpublished material write should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_MISSING, "unpublished material write should have no pin facts");

    ocl_pinlib_material_write_bytes_options bytes_options{};
    bytes_options.version = OCL_PINLIB_ABI_VERSION;
    bytes_options.size = sizeof(ocl_pinlib_material_write_bytes_options);
    bytes_options.bytes = first.data();
    bytes_options.bytes_length = first.size();
    bytes_options.now_ms = 5002;
    ocl_pinlib_material_write_bytes_result_v1 bytes_result{};
    expect(
      ocl_pinlib_material_write_bytes(write, &bytes_options, &bytes_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "small material write should accept first bytes"
    );
    expect(bytes_result.payload_length == first.size(), "first material write should report discovered payload");
    expect(bytes_result.is_contiguous == 1, "small material should be chunk-routed immediately");
    expect(bytes_result.chunk_count == 0, "small material should not flush a partial chunk before finish");

    bytes_options.bytes = second.data();
    bytes_options.bytes_length = second.size();
    expect(
      ocl_pinlib_material_write_bytes(write, &bytes_options, &bytes_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "small material write should accept second bytes"
    );
    expect(bytes_result.payload_length == first.size() + second.size(), "second material write should update payload");
    expect(bytes_result.is_contiguous == 1, "small material should remain chunk routed");
    expect(bytes_result.chunk_count == 0, "small material should still hold one partial chunk before finish");

    ocl_pinlib_material_write_finish_options finish_options{};
    finish_options.version = OCL_PINLIB_ABI_VERSION;
    finish_options.size = sizeof(ocl_pinlib_material_write_finish_options);
    finish_options.now_ms = 5003;
    ocl_pinlib_material_write_finish_result_v1 finish_result{};
    expect(
      ocl_pinlib_material_write_finish(write, &finish_options, &finish_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "small material write finish should publish"
    );
    expect(finish_result.is_contiguous == 1, "small material finish should publish contiguous aggregation");
    expect(finish_result.header_length == head.size(), "small material finish should report head length");
    expect(finish_result.payload_length == first.size() + second.size(), "small material finish should discover payload length");
    expect(finish_result.byte_length == head.size() + first.size() + second.size(), "small material finish should report byte length");
    expect(finish_result.chunk_count == 1, "small material finish should publish one chunk");

    expect(
      ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "small published material should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_COMPLETE, "small material should be complete");
    expect(inspected.is_contiguous == 1, "small material should inspect as chunked");
    expect(inspected.checked_chunk_count == 1, "small material should validate one chunk");
    expect(inspected.payload_length == first.size() + second.size(), "small material pin payload length should match");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_material_write_close(write);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void materialWriteRoutesLargePayloadToChunks() {
  const auto path = temp_lmdb_path("material-write-chunked");
  const std::string object = "univ:material-write-chunked:sq2048:srgb";
  const std::vector<std::uint8_t> head(17, 0x48);
  std::vector<std::uint8_t> payload(static_cast<std::size_t>(OCL_PINLIB_CHUNK_SIZE) + 7, 0x31);
  for (std::size_t index = 0; index < payload.size(); index += 1) {
    payload[index] = static_cast<std::uint8_t>(index % 251);
  }
  const std::vector<std::uint8_t> lock_id(16, 0x82);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_material_write_begin_options begin_options{};
    begin_options.version = OCL_PINLIB_ABI_VERSION;
    begin_options.size = sizeof(ocl_pinlib_material_write_begin_options);
    begin_options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    begin_options.object_length = object.size();
    begin_options.head = head.data();
    begin_options.head_length = head.size();
    begin_options.lock_id = lock_id.data();
    begin_options.lock_id_length = lock_id.size();
    begin_options.now_ms = 5000;
    begin_options.pin_created_at_ms = 5000;
    begin_options.pin_updated_at_ms = 5001;
    begin_options.lock_expires_at_ms = 9000;

    ocl_pinlib_material_write* write = nullptr;
    ocl_pinlib_material_write_begin_result_v1 begin_result{};
    expect(
      ocl_pinlib_material_write_begin(env, &begin_options, &write, &begin_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "large material write begin should succeed"
    );
    expect(begin_result.chunk_size == OCL_PINLIB_CHUNK_SIZE, "large material begin should report chunk size");

    ocl_pinlib_material_write_bytes_options bytes_options{};
    bytes_options.version = OCL_PINLIB_ABI_VERSION;
    bytes_options.size = sizeof(ocl_pinlib_material_write_bytes_options);
    bytes_options.bytes = payload.data();
    bytes_options.bytes_length = payload.size();
    bytes_options.now_ms = 5002;
    ocl_pinlib_material_write_bytes_result_v1 bytes_result{};
    expect(
      ocl_pinlib_material_write_bytes(write, &bytes_options, &bytes_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "large material write should accept payload without caller length"
    );
    expect(bytes_result.bytes_written == payload.size(), "large material write should report accepted bytes");
    expect(bytes_result.payload_length == payload.size(), "large material write should report discovered payload");
    expect(bytes_result.is_contiguous == 1, "large material should be chunk routed");
    expect(bytes_result.chunk_count == 1, "large material write should have one full committed chunk before finish");

    ocl_pinlib_material_write_finish_options finish_options{};
    finish_options.version = OCL_PINLIB_ABI_VERSION;
    finish_options.size = sizeof(ocl_pinlib_material_write_finish_options);
    finish_options.now_ms = 5003;
    ocl_pinlib_material_write_finish_result_v1 finish_result{};
    expect(
      ocl_pinlib_material_write_finish(write, &finish_options, &finish_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "large material write finish should publish"
    );
    expect(finish_result.is_contiguous == 1, "large material finish should choose chunks");
    expect(finish_result.payload_length == payload.size(), "large material finish should discover payload length");
    expect(finish_result.chunk_count == 2, "large material finish should publish full chunk and tail");

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "large published material should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_COMPLETE, "large material should be complete");
    expect(inspected.is_contiguous == 1, "large material should inspect as chunked");
    expect(inspected.checked_chunk_count == 2, "large material should validate both chunks");
    expect(inspected.payload_length == payload.size(), "large material pin payload length should match");

    std::vector<std::uint8_t> window(18);
    ocl_pinlib_material_read_options read_options{};
    read_options.version = OCL_PINLIB_ABI_VERSION;
    read_options.size = sizeof(ocl_pinlib_material_read_options);
    read_options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    read_options.object_length = object.size();
    read_options.offset = static_cast<std::uint64_t>(head.size()) + OCL_PINLIB_CHUNK_SIZE - 11;
    read_options.out = window.data();
    read_options.out_length = window.size();
    ocl_pinlib_material_read_result_v1 read_result{};
    expect(
      ocl_pinlib_read_material_range_v1(env, &read_options, &read_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "large material should read across routed chunk boundary"
    );
    expect(read_result.bytes_read == window.size(), "large material boundary read should fill window");
    expect(
      std::memcmp(window.data(), payload.data() + OCL_PINLIB_CHUNK_SIZE - 11, window.size()) == 0,
      "large material boundary read should match payload bytes"
    );

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_material_write_close(write);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void readsUnpublishedHeadAndChunkValuesThroughNativeAbi() {
  const auto path = temp_lmdb_path("material-value-read");
  const std::string object = "univ:material-value-read:sq2048:srgb";
  const std::vector<std::uint8_t> head(41, 0x48);
  std::vector<std::uint8_t> payload(static_cast<std::size_t>(OCL_PINLIB_CHUNK_SIZE));
  for (std::size_t index = 0; index < payload.size(); index += 1) {
    payload[index] = static_cast<std::uint8_t>(index % 251);
  }
  const std::vector<std::uint8_t> lock_id(16, 0x52);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_material_write_begin_options begin_options{};
    begin_options.version = OCL_PINLIB_ABI_VERSION;
    begin_options.size = sizeof(ocl_pinlib_material_write_begin_options);
    begin_options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    begin_options.object_length = object.size();
    begin_options.head = head.data();
    begin_options.head_length = head.size();
    begin_options.lock_id = lock_id.data();
    begin_options.lock_id_length = lock_id.size();
    begin_options.now_ms = 1000;
    begin_options.pin_created_at_ms = 1000;
    begin_options.pin_updated_at_ms = 1000;
    begin_options.lock_expires_at_ms = 10000;

    ocl_pinlib_material_write* write = nullptr;
    ocl_pinlib_material_write_begin_result_v1 begin_result{};
    expect(
      ocl_pinlib_material_write_begin(env, &begin_options, &write, &begin_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "value-read fixture write begin should succeed"
    );

    ocl_pinlib_value_read_options value_options{};
    value_options.version = OCL_PINLIB_ABI_VERSION;
    value_options.size = sizeof(ocl_pinlib_value_read_options);
    value_options.key = reinterpret_cast<const std::uint8_t*>(object.data());
    value_options.key_length = object.size();

    ocl_pinlib_value_read_result_v1 value_result{};
    expect(
      ocl_pinlib_read_material_head_v1(env, &value_options, &value_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "unpublished head should be readable"
    );
    expect(value_result.byte_length == head.size(), "head info should report full value length");
    expect(value_result.bytes_read == 0, "empty head read should not copy bytes");

    std::vector<std::uint8_t> head_read(head.size());
    value_options.out = head_read.data();
    value_options.out_length = head_read.size();
    expect(
      ocl_pinlib_read_material_head_v1(env, &value_options, &value_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "unpublished head bytes should be readable"
    );
    expect(head_read == head, "unpublished head bytes should match");
    expect(value_result.done == 1, "complete head read should be done");

    ocl_pinlib_material_write_bytes_options bytes_options{};
    bytes_options.version = OCL_PINLIB_ABI_VERSION;
    bytes_options.size = sizeof(ocl_pinlib_material_write_bytes_options);
    bytes_options.bytes = payload.data();
    bytes_options.bytes_length = payload.size();
    bytes_options.now_ms = 1001;
    ocl_pinlib_material_write_bytes_result_v1 bytes_result{};
    expect(
      ocl_pinlib_material_write_bytes(write, &bytes_options, &bytes_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "value-read fixture should write first chunk"
    );
    expect(bytes_result.chunk_count == 1, "full chunk should be committed before finish");

    const std::string chunk = fixture_chunk_key(object, 0);
    std::vector<std::uint8_t> chunk_window(37);
    value_options.key = reinterpret_cast<const std::uint8_t*>(chunk.data());
    value_options.key_length = chunk.size();
    value_options.offset = 11;
    value_options.out = chunk_window.data();
    value_options.out_length = chunk_window.size();
    expect(
      ocl_pinlib_read_chunk_v1(env, &value_options, &value_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "committed chunk should be readable before pin publication"
    );
    expect(value_result.byte_length == payload.size(), "chunk read should report full chunk length");
    expect(value_result.bytes_read == chunk_window.size(), "chunk read should fill requested window");
    for (std::size_t index = 0; index < chunk_window.size(); index += 1) {
      expect(chunk_window[index] == payload[index + 11], "chunk window bytes should match payload");
    }

    ocl_pinlib_material_write_finish_options finish_options{};
    finish_options.version = OCL_PINLIB_ABI_VERSION;
    finish_options.size = sizeof(ocl_pinlib_material_write_finish_options);
    finish_options.now_ms = 1002;
    ocl_pinlib_material_write_finish_result_v1 finish_result{};
    expect(
      ocl_pinlib_material_write_finish(write, &finish_options, &finish_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "value-read fixture should publish"
    );
    expect(finish_result.chunk_count == 1, "published value-read fixture should have one chunk");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_material_write_close(write);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void publishesAbsentMaterialForReferenceCustody() {
  const auto path = temp_lmdb_path("material-absent-publish");
  const std::string object = "univ:byt-absent";
  const std::string replace_object = "univ:byt-absent-replace";
  const std::string image_object = "glob:img-from-absent:rev-pinlib-absent:native";
  const std::vector<std::uint8_t> head(17, 0x31);
  const std::vector<std::uint8_t> resident_head(23, 0x33);
  const std::vector<std::uint8_t> payload(11, 0x71);
  const std::vector<std::uint8_t> lock_id(16, 0x58);
  const std::vector<std::uint8_t> span_head(13, 0x61);
  const std::vector<std::uint8_t> span_lock_id(16, 0x59);
  const std::uint64_t absent_payload_length = 1024;

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_absent_material_publish_options absent{};
    absent.version = OCL_PINLIB_ABI_VERSION;
    absent.size = sizeof(ocl_pinlib_absent_material_publish_options);
    absent.object = reinterpret_cast<const std::uint8_t*>(object.data());
    absent.object_length = object.size();
    absent.head = head.data();
    absent.head_length = head.size();
    absent.payload_length = absent_payload_length;
    absent.lock_id = lock_id.data();
    absent.lock_id_length = lock_id.size();
    absent.now_ms = 1000;
    absent.pin_created_at_ms = 1000;
    absent.pin_updated_at_ms = 1000;
    absent.lock_expires_at_ms = 2000;

    ocl_pinlib_absent_material_publish_result_v1 absent_result{};
    expect(
      ocl_pinlib_publish_absent_material_v1(env, &absent, &absent_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "absent material publish should succeed"
    );
    expect(absent_result.byte_length == head.size() + absent_payload_length, "absent material should report logical byte length");
    expect(absent_result.header_length == head.size(), "absent material should report header length");
    expect(absent_result.payload_length == absent_payload_length, "absent material should report declared payload length");
    expect(absent_result.chunk_count == 0, "absent material should publish no chunks");
    expect(read_material_head(env, object, &error) == head, "absent material read should expose its head");

    ocl_pinlib_material_inspect_v1 inspected_absent{};
    expect(
      ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected_absent, &error) ==
        OCL_PINLIB_STATUS_OK,
      "absent material should inspect"
    );
    expect(inspected_absent.aggregation == OCL_PINLIB_AGGREGATION_ABSENT, "absent material should report absent aggregation");
    expect(inspected_absent.status == OCL_PINLIB_MATERIAL_INCOMPLETE, "absent material should inspect incomplete");
    expect(inspected_absent.reason == OCL_PINLIB_MATERIAL_REASON_SOURCE_ABSENT, "absent material reason should be source_absent");

    ocl_pinlib_span_publish_options span{};
    span.version = OCL_PINLIB_ABI_VERSION;
    span.size = sizeof(ocl_pinlib_span_publish_options);
    span.object = reinterpret_cast<const std::uint8_t*>(image_object.data());
    span.object_length = image_object.size();
    span.head = span_head.data();
    span.head_length = span_head.size();
    span.source_object = reinterpret_cast<const std::uint8_t*>(object.data());
    span.source_object_length = object.size();
    span.source_offset = 128;
    span.source_length = 256;
    span.lock_id = span_lock_id.data();
    span.lock_id_length = span_lock_id.size();
    span.now_ms = 1100;
    span.pin_created_at_ms = 1100;
    span.pin_updated_at_ms = 1100;
    span.lock_expires_at_ms = 2100;
    ocl_pinlib_span_publish_result_v1 span_result{};
    expect(
      ocl_pinlib_publish_span_material_v1(env, &span, &span_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "span material should publish against an absent source pin"
    );

    ocl_pinlib_material_inspect_v1 inspected_span{};
    expect(
      ocl_pinlib_inspect_material_v1(env, image_object.c_str(), nullptr, &inspected_span, &error) ==
        OCL_PINLIB_STATUS_OK,
      "span against absent source should inspect"
    );
    expect(inspected_span.aggregation == OCL_PINLIB_AGGREGATION_SPAN, "image material should still report span aggregation");
    expect(inspected_span.status == OCL_PINLIB_MATERIAL_INCOMPLETE, "span against absent source should be incomplete");
    expect(inspected_span.reason == OCL_PINLIB_MATERIAL_REASON_SOURCE_ABSENT, "span against absent source should report source_absent");

    absent.object = reinterpret_cast<const std::uint8_t*>(replace_object.data());
    absent.object_length = replace_object.size();
    absent.now_ms = 1200;
    absent.pin_created_at_ms = 1200;
    absent.pin_updated_at_ms = 1200;
    absent.lock_expires_at_ms = 2200;
    expect(
      ocl_pinlib_publish_absent_material_v1(env, &absent, &absent_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "second absent material publish should succeed"
    );

    ocl_pinlib_blob_commit_options commit{};
    commit.version = OCL_PINLIB_ABI_VERSION;
    commit.size = sizeof(ocl_pinlib_blob_commit_options);
    commit.object = reinterpret_cast<const std::uint8_t*>(replace_object.data());
    commit.object_length = replace_object.size();
    commit.head = resident_head.data();
    commit.head_length = resident_head.size();
    commit.payload = payload.data();
    commit.payload_length = payload.size();
    commit.lock_id = lock_id.data();
    commit.lock_id_length = lock_id.size();
    commit.now_ms = 2000;
    commit.pin_created_at_ms = 2000;
    commit.pin_updated_at_ms = 2000;
    commit.lock_expires_at_ms = 3000;
    commit.flags = OCL_PINLIB_WRITE_OVERWRITE;

    ocl_pinlib_blob_commit_result_v1 commit_result{};
    expect(
      ocl_pinlib_commit_blob_material_v1(env, &commit, &commit_result, &error) == OCL_PINLIB_STATUS_OK,
      "resident overwrite should replace absent material"
    );
    expect(read_material_head(env, replace_object, &error) == resident_head, "resident commit should own the stored head");

    ocl_pinlib_material_inspect_v1 inspected_resident{};
    expect(
      ocl_pinlib_inspect_material_v1(env, replace_object.c_str(), nullptr, &inspected_resident, &error) ==
        OCL_PINLIB_STATUS_OK,
      "resident material should inspect after replacing absent material"
    );
    expect(inspected_resident.aggregation == OCL_PINLIB_AGGREGATION_CONTIGUOUS, "resident replacement should be contiguous");
    expect(inspected_resident.status == OCL_PINLIB_MATERIAL_COMPLETE, "resident replacement should be complete");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void deletesChunkedMaterialFromPlacementFacts() {
  const auto path = temp_lmdb_path("delete-chunked");
  const std::string object = "univ:delete-chunked:sq2048:srgb";
  const std::vector<std::uint8_t> head(64, 0x48);
  std::vector<std::vector<std::uint8_t>> chunks;
  chunks.emplace_back(static_cast<std::size_t>(OCL_PINLIB_CHUNK_SIZE), 0x31);
  chunks.emplace_back(7, 0x32);
  const std::vector<std::uint8_t> stale_tail(19, 0x33);
  const std::uint64_t payload_length = OCL_PINLIB_CHUNK_SIZE + chunks[1].size();

  ocl_pinlib_pin_prefix_v1 chunked_prefix = base_prefix();
  chunked_prefix.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
  chunked_prefix.header_length = static_cast<std::uint32_t>(head.size());
  chunked_prefix.byte_length = head.size() + payload_length;
  expect(
    ocl_pinlib_required_chunk_count(payload_length, &chunked_prefix.chunk_count, nullptr) ==
      OCL_PINLIB_STATUS_OK,
    "delete chunked fixture chunk count should compute"
  );
  const auto pin_value = encode_value(chunked_prefix);

  try {
    seed_material_fixture(path, object, pin_value, &head, chunks);
    seed_sidecar_fixture(path, "chnk", fixture_chunk_key(object, 2), stale_tail);

    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "delete chunked fixture should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_COMPLETE, "delete chunked fixture should be complete");
    expect(inspected.is_contiguous == 1, "delete chunked fixture should be chunked");
    expect(inspected.pin.chunk_count == 2, "delete chunked fixture should have two chunks");

    ocl_pinlib_material_delete_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_material_delete_options);
    options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    options.object_length = object.size();
    options.is_contiguous = inspected.is_contiguous;
    options.chunk_count = inspected.pin.chunk_count;

    ocl_pinlib_material_delete_result_v1 result{};
    expect(
      ocl_pinlib_delete_material_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "chunked material delete should run"
    );
    expect(result.deleted_pin == 1, "chunked delete should delete pin");
    expect(result.deleted_head == 1, "chunked delete should delete head");
    expect(result.deleted_chunk_count == 2, "chunked delete should delete referenced chunks");
    expect(result.deleted_pin_value_bytes == pin_value.size(), "chunked delete should report pin value bytes");
    expect(result.deleted_head_bytes == head.size(), "chunked delete should report head bytes");
    expect(result.deleted_payload_bytes == payload_length, "chunked delete should report payload bytes");
    expect(
      result.deleted_value_bytes == pin_value.size() + head.size() + payload_length,
      "chunked delete should report total deleted bytes"
    );

    expect(
      ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "deleted chunked material should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_MISSING, "deleted chunked material should be missing");

    ocl_pinlib_material_summary_options summary_options{};
    summary_options.version = OCL_PINLIB_ABI_VERSION;
    summary_options.size = sizeof(ocl_pinlib_material_summary_options);
    summary_options.prefix = reinterpret_cast<const std::uint8_t*>(object.data());
    summary_options.prefix_length = object.size();

    ocl_pinlib_material_summary_v1 summary{};
    expect(
      ocl_pinlib_summarize_material_v1(env, &summary_options, &summary, &error) ==
        OCL_PINLIB_STATUS_OK,
      "deleted chunked summary should run"
    );
    expect(summary.pin_count == 0, "deleted chunked summary should have no pins");
    expect(summary.sidecar_head_count == 0, "deleted chunked summary should have no heads");
    expect(summary.sidecar_chunk_count == 1, "deleted chunked summary should leave stale tail chunk");
    expect(summary.orphan_chunk_count == 1, "deleted chunked summary should count stale tail as orphan");
    expect(summary.gc_candidate_count == 1, "deleted chunked summary should leave one GC candidate");

    expect(
      ocl_pinlib_delete_material_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "repeated chunked material delete should run"
    );
    expect(result.deleted_value_bytes == 0, "repeated chunked material delete should be idempotent");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void rejectsInvalidMaterialDeleteFacts() {
  const auto path = temp_lmdb_path("delete-invalid-facts");
  const std::string object = "univ:delete-invalid-facts";

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_material_delete_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_material_delete_options);
    options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    options.object_length = object.size();
    ocl_pinlib_material_delete_result_v1 result{};

    options.is_contiguous = 1;
    options.chunk_count = 0;
    expect(
      ocl_pinlib_delete_material_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "zero-chunk material delete should be valid"
    );
    expect(result.deleted_value_bytes == 0, "zero-chunk material delete should be idempotent on empty store");

    options.is_contiguous = 2;
    options.chunk_count = 1;
    expect(
      ocl_pinlib_delete_material_v1(env, &options, &result, &error) ==
        OCL_PINLIB_STATUS_INVALID_ARGUMENT,
      "material delete should reject unknown aggregation"
    );

    options.is_contiguous = 0;
    options.chunk_count = 0;
    options.flags = 1;
    expect(
      ocl_pinlib_delete_material_v1(env, &options, &result, &error) ==
        OCL_PINLIB_STATUS_INVALID_ARGUMENT,
      "material delete should reject unknown flags"
    );

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void rejectsMissingChunkOnFinish() {
  const auto path = temp_lmdb_path("commit-chunked-missing");
  const std::string object = "univ:commit-chunked-missing:sq2048:srgb";
  const std::vector<std::uint8_t> head(64, 0x48);
  const std::vector<std::uint8_t> chunk_0(static_cast<std::size_t>(OCL_PINLIB_CHUNK_SIZE), 0x31);
  const std::vector<std::uint8_t> lock_id(16, 0x77);
  const std::uint64_t payload_length = OCL_PINLIB_CHUNK_SIZE + 7;

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_chunked_write_begin_options begin_options{};
    begin_options.version = OCL_PINLIB_ABI_VERSION;
    begin_options.size = sizeof(ocl_pinlib_chunked_write_begin_options);
    begin_options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    begin_options.object_length = object.size();
    begin_options.head = head.data();
    begin_options.head_length = head.size();
    begin_options.payload_length = payload_length;
    begin_options.lock_id = lock_id.data();
    begin_options.lock_id_length = lock_id.size();
    begin_options.now_ms = 5000;
    begin_options.pin_created_at_ms = 5000;
    begin_options.pin_updated_at_ms = 5001;
    begin_options.lock_expires_at_ms = 9000;

    ocl_pinlib_chunked_write* write = nullptr;
    ocl_pinlib_chunked_write_begin_result_v1 begin_result{};
    expect(
      ocl_pinlib_chunked_write_begin(env, &begin_options, &write, &begin_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "missing-chunk write begin should succeed"
    );
    expect(begin_result.chunk_count == 2, "missing-chunk fixture should need two chunks");

    ocl_pinlib_chunked_write_chunk_options chunk_options{};
    chunk_options.version = OCL_PINLIB_ABI_VERSION;
    chunk_options.size = sizeof(ocl_pinlib_chunked_write_chunk_options);
    chunk_options.chunk_number = 0;
    chunk_options.chunk = chunk_0.data();
    chunk_options.chunk_length = chunk_0.size();
    chunk_options.now_ms = 5002;
    ocl_pinlib_chunked_write_chunk_result_v1 chunk_result{};
    expect(
      ocl_pinlib_chunked_write_chunk(write, &chunk_options, &chunk_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "missing-chunk fixture should write first chunk"
    );

    ocl_pinlib_chunked_write_finish_options finish_options{};
    finish_options.version = OCL_PINLIB_ABI_VERSION;
    finish_options.size = sizeof(ocl_pinlib_chunked_write_finish_options);
    finish_options.now_ms = 5003;
    ocl_pinlib_chunked_write_finish_result_v1 finish_result{};
    expect(
      ocl_pinlib_chunked_write_finish(write, &finish_options, &finish_result, &error) ==
        OCL_PINLIB_STATUS_INCOMPLETE,
      "chunked finish should reject missing chunk"
    );

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "missing-chunk failed publish should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_MISSING, "missing-chunk failure should not publish pin");

    ocl_pinlib_chunked_write_abort_options abort_options{};
    abort_options.version = OCL_PINLIB_ABI_VERSION;
    abort_options.size = sizeof(ocl_pinlib_chunked_write_abort_options);
    abort_options.now_ms = 5004;
    ocl_pinlib_chunked_write_abort_result_v1 abort_result{};
    expect(
      ocl_pinlib_chunked_write_abort(write, &abort_options, &abort_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "missing-chunk abort should succeed"
    );
    expect(abort_result.deleted_lock == 1, "missing-chunk abort should delete owned lock");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_chunked_write_close(write);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void abortsChunkedWriteLockOnly() {
  const auto path = temp_lmdb_path("commit-chunked-abort");
  const std::string object = "univ:commit-chunked-abort:sq2048:srgb";
  const std::vector<std::uint8_t> head(64, 0x48);
  const std::vector<std::uint8_t> chunk(7, 0x31);
  const std::vector<std::uint8_t> lock_id(16, 0x77);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_chunked_write_begin_options begin_options{};
    begin_options.version = OCL_PINLIB_ABI_VERSION;
    begin_options.size = sizeof(ocl_pinlib_chunked_write_begin_options);
    begin_options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    begin_options.object_length = object.size();
    begin_options.head = head.data();
    begin_options.head_length = head.size();
    begin_options.payload_length = chunk.size();
    begin_options.lock_id = lock_id.data();
    begin_options.lock_id_length = lock_id.size();
    begin_options.now_ms = 5000;
    begin_options.pin_created_at_ms = 5000;
    begin_options.pin_updated_at_ms = 5001;
    begin_options.lock_expires_at_ms = 9000;

    ocl_pinlib_chunked_write* write = nullptr;
    ocl_pinlib_chunked_write_begin_result_v1 begin_result{};
    expect(
      ocl_pinlib_chunked_write_begin(env, &begin_options, &write, &begin_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "abort fixture write begin should succeed"
    );
    expect(begin_result.chunk_count == 1, "abort fixture should need one chunk");

    ocl_pinlib_chunked_write_chunk_options chunk_options{};
    chunk_options.version = OCL_PINLIB_ABI_VERSION;
    chunk_options.size = sizeof(ocl_pinlib_chunked_write_chunk_options);
    chunk_options.chunk_number = 0;
    chunk_options.chunk = chunk.data();
    chunk_options.chunk_length = chunk.size();
    chunk_options.now_ms = 5002;
    ocl_pinlib_chunked_write_chunk_result_v1 chunk_result{};
    expect(
      ocl_pinlib_chunked_write_chunk(write, &chunk_options, &chunk_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "abort fixture should write chunk"
    );

    ocl_pinlib_gc_plan_options gc_options{};
    gc_options.version = OCL_PINLIB_ABI_VERSION;
    gc_options.size = sizeof(ocl_pinlib_gc_plan_options);
    gc_options.prefix = reinterpret_cast<const std::uint8_t*>(object.data());
    gc_options.prefix_length = object.size();
    gc_options.now_ms = 5003;
    ocl_pinlib_gc_plan* plan = nullptr;
    expect(
      ocl_pinlib_gc_plan_begin(env, &gc_options, &plan, &error) == OCL_PINLIB_STATUS_OK,
      "active chunked write GC plan should begin"
    );
    ocl_pinlib_gc_plan_item_v1 item{};
    expect(
      ocl_pinlib_gc_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_DONE,
      "active chunked write sidecars should not plan as orphans"
    );
    ocl_pinlib_gc_plan_close(plan);

    ocl_pinlib_chunked_write_abort_options abort_options{};
    abort_options.version = OCL_PINLIB_ABI_VERSION;
    abort_options.size = sizeof(ocl_pinlib_chunked_write_abort_options);
    abort_options.now_ms = 5004;
    ocl_pinlib_chunked_write_abort_result_v1 abort_result{};
    expect(
      ocl_pinlib_chunked_write_abort(write, &abort_options, &abort_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "chunked abort should succeed"
    );
    expect(abort_result.deleted_lock == 1, "chunked abort should delete the owned lock");

    expect(
      ocl_pinlib_gc_plan_begin(env, &gc_options, &plan, &error) == OCL_PINLIB_STATUS_OK,
      "post-abort GC plan should begin"
    );
    expect(
      ocl_pinlib_gc_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_OK,
      "post-abort GC plan should return head orphan"
    );
    expect(item.reason == OCL_PINLIB_GC_REASON_ORPHAN_HEAD, "post-abort first orphan should be head");
    expect(
      ocl_pinlib_gc_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_OK,
      "post-abort GC plan should return chunk orphan"
    );
    expect(item.reason == OCL_PINLIB_GC_REASON_ORPHAN_CHUNK, "post-abort second orphan should be chunk");
    expect(
      ocl_pinlib_gc_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_DONE,
      "post-abort GC plan should finish"
    );
    ocl_pinlib_gc_plan_close(plan);

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_chunked_write_close(write);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void replacesExpiredLockAndLeavesTailChunkOrphan() {
  const auto path = temp_lmdb_path("commit-chunked-tail-orphan");
  const std::string object = "univ:commit-chunked-tail-orphan:sq2048:srgb";
  const std::vector<std::uint8_t> stale_id(16, 0x11);
  const std::vector<std::uint8_t> lock_id(16, 0x22);
  const auto stale_lock = encode_lock_value(1000, 2000, stale_id);
  const std::vector<std::uint8_t> head(64, 0x48);
  const std::vector<std::uint8_t> chunk_0(static_cast<std::size_t>(OCL_PINLIB_CHUNK_SIZE), 0x31);
  const std::vector<std::uint8_t> chunk_1(7, 0x32);
  const std::vector<std::uint8_t> stale_tail(17, 0x33);
  const std::uint64_t payload_length = OCL_PINLIB_CHUNK_SIZE + chunk_1.size();

  try {
    seed_sidecar_fixture(path, "pins:lock", object, stale_lock);
    seed_sidecar_fixture(path, "chnk", fixture_chunk_key(object, 0), chunk_0);
    seed_sidecar_fixture(path, "chnk", fixture_chunk_key(object, 1), chunk_0);
    seed_sidecar_fixture(path, "chnk", fixture_chunk_key(object, 2), stale_tail);

    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_chunked_write_begin_options begin_options{};
    begin_options.version = OCL_PINLIB_ABI_VERSION;
    begin_options.size = sizeof(ocl_pinlib_chunked_write_begin_options);
    begin_options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    begin_options.object_length = object.size();
    begin_options.head = head.data();
    begin_options.head_length = head.size();
    begin_options.payload_length = payload_length;
    begin_options.lock_id = lock_id.data();
    begin_options.lock_id_length = lock_id.size();
    begin_options.now_ms = 5000;
    begin_options.pin_created_at_ms = 5000;
    begin_options.pin_updated_at_ms = 5001;
    begin_options.lock_expires_at_ms = 9000;

    ocl_pinlib_chunked_write* write = nullptr;
    ocl_pinlib_chunked_write_begin_result_v1 begin_result{};
    expect(
      ocl_pinlib_chunked_write_begin(env, &begin_options, &write, &begin_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "chunked write should replace expired lock"
    );
    expect(begin_result.replaced_expired_lock == 1, "chunked begin should report expired lock replacement");

    ocl_pinlib_chunked_write_chunk_options chunk_options{};
    chunk_options.version = OCL_PINLIB_ABI_VERSION;
    chunk_options.size = sizeof(ocl_pinlib_chunked_write_chunk_options);
    chunk_options.chunk_number = 0;
    chunk_options.chunk = chunk_0.data();
    chunk_options.chunk_length = chunk_0.size();
    chunk_options.now_ms = 5002;
    ocl_pinlib_chunked_write_chunk_result_v1 chunk_result{};
    expect(
      ocl_pinlib_chunked_write_chunk(write, &chunk_options, &chunk_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "tail-orphan fixture should write chunk 0"
    );
    chunk_options.chunk_number = 1;
    chunk_options.chunk = chunk_1.data();
    chunk_options.chunk_length = chunk_1.size();
    expect(
      ocl_pinlib_chunked_write_chunk(write, &chunk_options, &chunk_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "tail-orphan fixture should write chunk 1"
    );

    ocl_pinlib_chunked_write_finish_options finish_options{};
    finish_options.version = OCL_PINLIB_ABI_VERSION;
    finish_options.size = sizeof(ocl_pinlib_chunked_write_finish_options);
    finish_options.now_ms = 5003;
    ocl_pinlib_chunked_write_finish_result_v1 finish_result{};
    expect(
      ocl_pinlib_chunked_write_finish(write, &finish_options, &finish_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "tail-orphan fixture should publish shorter chunked material"
    );

    ocl_pinlib_material_summary_options summary_options{};
    summary_options.version = OCL_PINLIB_ABI_VERSION;
    summary_options.size = sizeof(ocl_pinlib_material_summary_options);
    summary_options.prefix = reinterpret_cast<const std::uint8_t*>(object.data());
    summary_options.prefix_length = object.size();
    ocl_pinlib_material_summary_v1 summary{};
    expect(
      ocl_pinlib_summarize_material_v1(env, &summary_options, &summary, &error) ==
        OCL_PINLIB_STATUS_OK,
      "tail-orphan summary should run"
    );
    expect(summary.sidecar_chunk_count == 3, "tail-orphan summary should count all chunks");
    expect(summary.orphan_chunk_count == 1, "tail-orphan summary should count stale tail chunk");
    expect(summary.orphan_chunk_bytes == stale_tail.size(), "tail-orphan summary should count tail bytes");

    ocl_pinlib_gc_plan_options gc_options{};
    gc_options.version = OCL_PINLIB_ABI_VERSION;
    gc_options.size = sizeof(ocl_pinlib_gc_plan_options);
    gc_options.prefix = reinterpret_cast<const std::uint8_t*>(object.data());
    gc_options.prefix_length = object.size();
    ocl_pinlib_gc_plan* plan = nullptr;
    expect(
      ocl_pinlib_gc_plan_begin(env, &gc_options, &plan, &error) == OCL_PINLIB_STATUS_OK,
      "tail-orphan GC plan should begin"
    );
    ocl_pinlib_gc_plan_item_v1 item{};
    expect(
      ocl_pinlib_gc_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_OK,
      "tail-orphan GC plan should return stale tail chunk"
    );
    expect(gc_object(item) == object, "tail-orphan GC object should match");
    expect(gc_target_key(item) == fixture_chunk_key(object, 2), "tail-orphan GC target should be chunk 2");
    expect(item.reason == OCL_PINLIB_GC_REASON_ORPHAN_CHUNK, "tail-orphan GC reason should be orphan chunk");
    expect(item.target == OCL_PINLIB_GC_TARGET_CHNK, "tail-orphan GC target should be chnk");
    expect(item.planned_payload_length == stale_tail.size(), "tail-orphan GC payload bytes should match");
    expect(
      ocl_pinlib_gc_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_DONE,
      "tail-orphan GC plan should finish"
    );
    ocl_pinlib_gc_plan_close(plan);

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_chunked_write_close(write);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void cleansStaleLocks() {
  const auto path = temp_lmdb_path("lock-cleanup");
  const std::string prefix = "univ:lock-cleanup-";
  const std::string active = prefix + "a-active";
  const std::string expired = prefix + "b-expired";
  const std::string invalid = prefix + "c-invalid";
  const std::string changed = prefix + "d-changed";
  const std::string missing = prefix + "e-missing";
  const std::vector<std::uint8_t> active_id(16, 0x11);
  const std::vector<std::uint8_t> expired_id(16, 0x22);
  const auto active_lock = encode_lock_value(1000, 9000, active_id);
  const auto expired_lock = encode_lock_value(1000, 5000, expired_id);
  const std::vector<std::uint8_t> invalid_lock = { 'b', 'a', 'd', '-', 'l', 'o', 'c', 'k' };

  try {
    seed_sidecar_fixture(path, "pins:lock", active, active_lock);
    seed_sidecar_fixture(path, "pins:lock", expired, expired_lock);
    seed_sidecar_fixture(path, "pins:lock", invalid, invalid_lock);
    seed_sidecar_fixture(path, "pins:lock", changed, expired_lock);
    seed_sidecar_fixture(path, "pins:lock", changed, active_lock);

    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_lock_cleanup_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_lock_cleanup_options);
    options.now_ms = 5001;
    ocl_pinlib_lock_cleanup_result_v1 result{};

    options.object = reinterpret_cast<const std::uint8_t*>(expired.data());
    options.object_length = expired.size();
    expect(
      ocl_pinlib_cleanup_lock_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "expired lock cleanup should run"
    );
    expect(result.deleted_lock == 1, "expired lock cleanup should delete lock");
    expect(result.reason == OCL_PINLIB_LOCK_PLAN_REASON_EXPIRED, "expired lock cleanup reason should be expired");
    expect(result.target_value_length == expired_lock.size(), "expired lock cleanup should report value length");

    options.object = reinterpret_cast<const std::uint8_t*>(invalid.data());
    options.object_length = invalid.size();
    expect(
      ocl_pinlib_cleanup_lock_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "invalid lock cleanup should run"
    );
    expect(result.deleted_lock == 1, "invalid lock cleanup should delete lock");
    expect(result.reason == OCL_PINLIB_LOCK_PLAN_REASON_INVALID_LOCK, "invalid lock cleanup reason should be invalid");
    expect(result.target_value_length == invalid_lock.size(), "invalid lock cleanup should report value length");

    options.object = reinterpret_cast<const std::uint8_t*>(active.data());
    options.object_length = active.size();
    expect(
      ocl_pinlib_cleanup_lock_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "active lock cleanup should run"
    );
    expect(result.deleted_lock == 0, "active lock cleanup should not delete lock");
    expect(result.reason == OCL_PINLIB_LOCK_PLAN_REASON_NONE, "active lock cleanup should have no reason");

    options.object = reinterpret_cast<const std::uint8_t*>(changed.data());
    options.object_length = changed.size();
    expect(
      ocl_pinlib_cleanup_lock_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "changed lock cleanup should run"
    );
    expect(result.deleted_lock == 0, "changed active lock cleanup should not delete lock");

    options.object = reinterpret_cast<const std::uint8_t*>(missing.data());
    options.object_length = missing.size();
    expect(
      ocl_pinlib_cleanup_lock_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "missing lock cleanup should run"
    );
    expect(result.deleted_lock == 0, "missing lock cleanup should be idempotent");

    ocl_pinlib_lock_plan_options plan_options{};
    plan_options.version = OCL_PINLIB_ABI_VERSION;
    plan_options.size = sizeof(ocl_pinlib_lock_plan_options);
    plan_options.prefix = reinterpret_cast<const std::uint8_t*>(prefix.data());
    plan_options.prefix_length = prefix.size();
    plan_options.now_ms = 5001;
    ocl_pinlib_lock_plan* plan = nullptr;
    expect(
      ocl_pinlib_lock_plan_begin(env, &plan_options, &plan, &error) == OCL_PINLIB_STATUS_OK,
      "post-cleanup lock plan should begin"
    );
    ocl_pinlib_lock_plan_item_v1 item{};
    expect(
      ocl_pinlib_lock_plan_next(plan, &item, &error) == OCL_PINLIB_STATUS_DONE,
      "post-cleanup lock plan should have no stale locks"
    );
    ocl_pinlib_lock_plan_close(plan);

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void recoversInterruptedChunkedWrite() {
  const auto path = temp_lmdb_path("recover-interrupted-chunked");
  const std::string prefix = "univ:recover-interrupted-";
  const std::string object = prefix + "a:sq2048:srgb";
  const std::vector<std::uint8_t> head(21, 0x48);
  const std::vector<std::uint8_t> chunk(17, 0x31);
  const std::vector<std::uint8_t> lock_id(16, 0x88);

  try {
    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_chunked_write_begin_options begin_options{};
    begin_options.version = OCL_PINLIB_ABI_VERSION;
    begin_options.size = sizeof(ocl_pinlib_chunked_write_begin_options);
    begin_options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    begin_options.object_length = object.size();
    begin_options.head = head.data();
    begin_options.head_length = head.size();
    begin_options.payload_length = chunk.size();
    begin_options.lock_id = lock_id.data();
    begin_options.lock_id_length = lock_id.size();
    begin_options.now_ms = 1000;
    begin_options.pin_created_at_ms = 1000;
    begin_options.pin_updated_at_ms = 1000;
    begin_options.lock_expires_at_ms = 2000;

    ocl_pinlib_chunked_write* write = nullptr;
    ocl_pinlib_chunked_write_begin_result_v1 begin_result{};
    expect(
      ocl_pinlib_chunked_write_begin(env, &begin_options, &write, &begin_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "recovery fixture write begin should succeed"
    );
    expect(write != nullptr, "recovery fixture write handle should be set");
    expect(begin_result.chunk_count == 1, "recovery fixture should use one chunk");

    ocl_pinlib_chunked_write_chunk_options chunk_options{};
    chunk_options.version = OCL_PINLIB_ABI_VERSION;
    chunk_options.size = sizeof(ocl_pinlib_chunked_write_chunk_options);
    chunk_options.chunk_number = 0;
    chunk_options.chunk = chunk.data();
    chunk_options.chunk_length = chunk.size();
    chunk_options.now_ms = 1001;
    ocl_pinlib_chunked_write_chunk_result_v1 chunk_result{};
    expect(
      ocl_pinlib_chunked_write_chunk(write, &chunk_options, &chunk_result, &error) ==
        OCL_PINLIB_STATUS_OK,
      "recovery fixture should write chunk before interruption"
    );

    ocl_pinlib_material_summary_options summary_options{};
    summary_options.version = OCL_PINLIB_ABI_VERSION;
    summary_options.size = sizeof(ocl_pinlib_material_summary_options);
    summary_options.prefix = reinterpret_cast<const std::uint8_t*>(prefix.data());
    summary_options.prefix_length = prefix.size();
    summary_options.now_ms = 1500;
    ocl_pinlib_material_summary_v1 summary{};
    expect(
      ocl_pinlib_summarize_material_v1(env, &summary_options, &summary, &error) ==
        OCL_PINLIB_STATUS_OK,
      "active interrupted write summary should run"
    );
    expect(summary.sidecar_head_count == 1, "active interrupted write should have a head sidecar");
    expect(summary.sidecar_chunk_count == 1, "active interrupted write should have a chunk sidecar");
    expect(summary.gc_candidate_count == 0, "active interrupted write should not be GC candidate before lock expiry");

    recover_native_store(env, prefix, 3000, &error);

    ocl_pinlib_material_inspect_v1 inspected{};
    expect(
      ocl_pinlib_inspect_material_v1(env, object.c_str(), nullptr, &inspected, &error) ==
        OCL_PINLIB_STATUS_OK,
      "recovered interrupted material should inspect"
    );
    expect(inspected.status == OCL_PINLIB_MATERIAL_MISSING, "recovered interrupted material should have no published pin");

    summary_options.now_ms = 3000;
    expect(
      ocl_pinlib_summarize_material_v1(env, &summary_options, &summary, &error) ==
        OCL_PINLIB_STATUS_OK,
      "recovered interrupted write summary should run"
    );
    expect(summary.sidecar_head_count == 0, "recovery should remove orphan head");
    expect(summary.sidecar_chunk_count == 0, "recovery should remove orphan chunk");
    expect(summary.gc_candidate_count == 0, "recovery should converge");

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_chunked_write_close(write);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

void executesInvalidPinGc() {
  const auto path = temp_lmdb_path("gc-execute-invalid-pin");
  const std::string object = "univ:gc-execute-invalid-pin";
  const std::vector<std::uint8_t> invalid_pin = { 'n', 'o', 't', '-', 'P', 'I', 'N' };

  try {
    seed_pin_fixture(path, object, invalid_pin);

    ocl_pinlib_error error{};
    ocl_pinlib_env* env = open_writable_env(path, &error);

    ocl_pinlib_gc_execute_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(ocl_pinlib_gc_execute_options);
    options.object = reinterpret_cast<const std::uint8_t*>(object.data());
    options.object_length = object.size();
    options.target_key = reinterpret_cast<const std::uint8_t*>(object.data());
    options.target_key_length = object.size();
    options.reason = OCL_PINLIB_GC_REASON_INVALID_PIN;
    options.target = OCL_PINLIB_GC_TARGET_PIN;

    ocl_pinlib_gc_execute_result_v1 result{};
    expect(
      ocl_pinlib_gc_execute_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK,
      "invalid pin GC execute should run"
    );
    expect(result.applied == 1, "invalid pin GC execute should apply");
    expect(result.deleted_pin == 1, "invalid pin GC execute should delete pin");
    expect(result.deleted_head == 0, "invalid pin GC execute should not delete head");
    expect(result.deleted_chunk_count == 0, "invalid pin GC execute should not delete chunks");
    expect(result.deleted_value_bytes == invalid_pin.size(), "invalid pin GC execute should report pin bytes");

    ocl_pinlib_pin_prefix_v1 decoded{};
    expect(
      ocl_pinlib_read_pin_prefix_v1(env, object.c_str(), &decoded, &error) ==
        OCL_PINLIB_STATUS_NOT_FOUND,
      "invalid pin GC execute should remove pin"
    );

    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
}

} // namespace

int main() {
  try {
    constantsMatchSpec();
    roundTripsChunkedPrefix();
    roundTripsNativeLock();
    rejectsAsciiVersionShorthand();
    rejectsInvalidChunkFacts();
    rejectsNonChunkedPinPrefix();
    rejectsUnknownFlagBits();
    rejectsInvalidLockFacts();
    readsNativePinFromLmdbPinsDbi();
    rejectsPopulatedLegacyStoreWithoutRvrs();
    rejectsLegacyStoreWithOnlyPinsSidecarWithoutRvrs();
    inspectsCompleteChunkedMaterial();
    reportsMissingHeadAndChunkAsIncomplete();
    readsChunkedMaterialAcrossChunkBoundary();
    publishesAndReadsSpanMaterial();
    publishesSpanMaterialBatch();
    publishesAndReadsLinkedMaterial();
    prunesStaleReverseEntriesDuringSourceDelete();
    staleReverseEntriesDoNotHideLiveDependants();
    reverseAuditReportsNoRowsForHealthyIndex();
    reverseAuditReportsMissingStaleAndWrongSourceRefs();
    reverseAuditReportsDependencyShapeFaults();
    reverseRebuildRepairsDerivedIndexInOneCall();
    reverseRebuildAbortsOnMalformedDependencyAndPreservesIndex();
    reverseRebuildOnEmptyStoreIsHarmless();
    forceDeletesMaterialDependencyClosureAtomically();
    closureDeleteBoundFailurePreservesMaterial();
    closureDeleteMalformedIndexedTargetFailsClosed();
    relinksLinkedDependantsAtomically();
    relinkLinkedDependantsRejectsIncompatibleReplacement();
    relinksManyLinkedDependantsForSourceFanout();
    blocksIncompatibleReferencedOverwrite();
    rejectsLinkedOverwriteCycleThroughSpanSource();
    publishesSpanMaterialWithAbsentSourceForReferenceCustody();
    scansPinsByPrefixWithoutValidation();
    scansGlobPinsByImagePrefixWithoutValidation();
    plansStaleLocks();
    summarizesChunkLayoutMaterialStore();
    plansAndExecutesChunkLayoutGcCandidates();
    commitsSingleShotMaterial();
    commitsBlobMaterialBatch();
    commitsReaderMaterialBatch();
    commitsSingleShotGlobMaterial();
    overwritesSingleShotMaterialWhenRequested();
    replacesExpiredLockForSingleShotCommit();
    rejectsActiveLockForSingleShotCommit();
    commitsChunkedMaterial();
    materialWriteStoresSmallPayloadAsSingleChunk();
    materialWriteRoutesLargePayloadToChunks();
    readsUnpublishedHeadAndChunkValuesThroughNativeAbi();
    publishesAbsentMaterialForReferenceCustody();
    deletesChunkedMaterialFromPlacementFacts();
    rejectsInvalidMaterialDeleteFacts();
    rejectsMissingChunkOnFinish();
    abortsChunkedWriteLockOnly();
    replacesExpiredLockAndLeavesTailChunkOrphan();
    cleansStaleLocks();
    recoversInterruptedChunkedWrite();
    executesInvalidPinGc();
  } catch (const std::exception& error) {
    std::cerr << error.what() << "\n";
    return 1;
  }
  return 0;
}
