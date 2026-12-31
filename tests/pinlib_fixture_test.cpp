#include "ocl/pinlib/pinlib.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void expect(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

std::string error_message(ocl_pinlib_error& error) {
  return error.message ? error.message : "Pinlib operation failed";
}

std::filesystem::path temp_path() {
  return std::filesystem::temp_directory_path() / "ocl-pinlib-fixture-test";
}

std::vector<std::uint8_t> read_file(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  expect(input.good(), "fixture should be readable");
  return std::vector<std::uint8_t>(
    std::istreambuf_iterator<char>(input),
    std::istreambuf_iterator<char>()
  );
}

void commit(
  ocl_pinlib_env* env,
  const std::string& object,
  const std::vector<std::uint8_t>& bytes,
  ocl_pinlib_error* error
) {
  const std::uint8_t lock_id[OCL_PINLIB_MIN_LOCK_ID_SIZE] = {0x51};
  ocl_pinlib_blob_commit_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(options);
  options.object = reinterpret_cast<const std::uint8_t*>(object.data());
  options.object_length = object.size();
  options.payload = bytes.data();
  options.payload_length = bytes.size();
  options.lock_id = lock_id;
  options.lock_id_length = sizeof(lock_id);
  options.now_ms = 1000;
  options.pin_created_at_ms = 1000;
  options.pin_updated_at_ms = 1000;
  options.lock_expires_at_ms = 5000;

  ocl_pinlib_blob_commit_result_v1 result{};
  const auto status = ocl_pinlib_commit_blob_material_v1(env, &options, &result, error);
  if (status != OCL_PINLIB_STATUS_OK) throw std::runtime_error(error_message(*error));
}

std::vector<std::uint8_t> read_material(
  ocl_pinlib_env* env,
  const std::string& object,
  std::size_t length,
  ocl_pinlib_error* error
) {
  std::vector<std::uint8_t> result_bytes(length);
  ocl_pinlib_material_read_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(options);
  options.object = reinterpret_cast<const std::uint8_t*>(object.data());
  options.object_length = object.size();
  options.out = result_bytes.data();
  options.out_length = result_bytes.size();

  ocl_pinlib_material_read_result_v1 result{};
  const auto status = ocl_pinlib_read_material_range_v1(env, &options, &result, error);
  if (status != OCL_PINLIB_STATUS_OK) throw std::runtime_error(error_message(*error));
  expect(result.bytes_read == length, "fixture read should return all bytes");
  return result_bytes;
}

} // namespace

int main() {
  const char* fixture_root = std::getenv("OCL_PINLIB_FIXTURES");
  if (!fixture_root) return 77;

  const std::vector<std::filesystem::path> fixture_names = {
    "untitled-1.psd",
    "spot.psd",
    "pak004-boom.png",
    "charlotte-3.tiff"
  };
  const auto root = std::filesystem::path(fixture_root);
  std::vector<std::pair<std::string, std::vector<std::uint8_t>>> fixtures;
  for (const auto& name : fixture_names) {
    const auto bytes = read_file(root / name);
    expect(!bytes.empty(), "fixture should not be empty");
    fixtures.emplace_back(name.filename().string(), bytes);
  }

  const auto path = temp_path();
  std::filesystem::remove_all(path);
  ocl_pinlib_error error{};
  try {
    const std::string path_text = path.string();
    ocl_pinlib_env_options options{};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(options);
    options.path = path_text.c_str();
    ocl_pinlib_env* env = nullptr;
    expect(ocl_pinlib_env_open(&options, &env, &error) == OCL_PINLIB_STATUS_OK, "fixture environment should open");

    for (const auto& fixture : fixtures) commit(env, "fixture:" + fixture.first, fixture.second, &error);
    ocl_pinlib_env_close(env);
    env = nullptr;
    ocl_pinlib_error_clear(&error);
    expect(ocl_pinlib_env_open(&options, &env, &error) == OCL_PINLIB_STATUS_OK, "fixture environment should reopen");

    for (const auto& fixture : fixtures) {
      const auto actual = read_material(env, "fixture:" + fixture.first, fixture.second.size(), &error);
      expect(actual == fixture.second, "fixture bytes should survive close and reopen");
    }
    ocl_pinlib_env_close(env);
  } catch (...) {
    ocl_pinlib_error_clear(&error);
    std::filesystem::remove_all(path);
    throw;
  }
  ocl_pinlib_error_clear(&error);
  std::filesystem::remove_all(path);
  return 0;
}
