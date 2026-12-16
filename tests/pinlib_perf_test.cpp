#include "ocl/pinlib/pinlib.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

bool getenvBool(const char* name) {
  const char* value = std::getenv(name);
  if (!value) return false;
  const std::string text(value);
  return text == "1" || text == "true" || text == "TRUE" || text == "yes";
}

std::uint64_t getenvU64(const char* name, std::uint64_t fallback) {
  const char* value = std::getenv(name);
  if (!value || !*value) return fallback;
  return std::stoull(value);
}

std::filesystem::path tempLmdbPath() {
  const auto base = std::filesystem::temp_directory_path() / (
    std::string("ocl-pinlib-perf-") +
    std::to_string(static_cast<unsigned long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count()
    )) +
    "-" +
    std::to_string(static_cast<unsigned long long>(std::rand()))
  );
  std::filesystem::remove_all(base);
  return base;
}

std::uint64_t elapsedMs(Clock::time_point started) {
  return static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()
  );
}

std::vector<std::uint8_t> bytes(std::string_view value) {
  return { value.begin(), value.end() };
}

std::string errorMessage(const ocl_pinlib_error& error) {
  return error.message ? std::string(error.message) : std::string("Pinlib error");
}

void require(ocl_pinlib_status_code status, ocl_pinlib_error& error, const char* operation) {
  if (status == OCL_PINLIB_STATUS_OK) {
    ocl_pinlib_error_clear(&error);
    return;
  }
  const std::string message = std::string(operation) + ": " + errorMessage(error);
  ocl_pinlib_error_clear(&error);
  throw std::runtime_error(message);
}

struct EnvGuard {
  ocl_pinlib_env* env = nullptr;
  ~EnvGuard() {
    if (env) ocl_pinlib_env_close(env);
  }
};

EnvGuard openEnv(const std::filesystem::path& path) {
  const std::string pathText = path.string();
  ocl_pinlib_env_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(ocl_pinlib_env_options);
  options.path = pathText.c_str();

  EnvGuard guard;
  ocl_pinlib_error error{};
  require(ocl_pinlib_env_open(&options, &guard.env, &error), error, "ocl_pinlib_env_open");
  return guard;
}

void commitSource(
  ocl_pinlib_env* env,
  const std::string& object,
  const std::vector<std::uint8_t>& payload,
  std::uint64_t now,
  std::uint8_t lockByte
) {
  const std::vector<std::uint8_t> head = bytes("h");
  const std::vector<std::uint8_t> lockId(OCL_PINLIB_MIN_LOCK_ID_SIZE, lockByte);
  ocl_pinlib_blob_commit_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(ocl_pinlib_blob_commit_options);
  options.object = reinterpret_cast<const std::uint8_t*>(object.data());
  options.object_length = object.size();
  options.head = head.data();
  options.head_length = head.size();
  options.payload = payload.data();
  options.payload_length = payload.size();
  options.lock_id = lockId.data();
  options.lock_id_length = lockId.size();
  options.now_ms = now;
  options.pin_created_at_ms = now;
  options.pin_updated_at_ms = now + 1;
  options.lock_expires_at_ms = now + 1000;

  ocl_pinlib_blob_commit_result_v1 result{};
  ocl_pinlib_error error{};
  require(ocl_pinlib_commit_blob_material_v1(env, &options, &result, &error), error, "commit source");
}

void publishLinkedTarget(
  ocl_pinlib_env* env,
  const std::string& target,
  const std::string& source,
  std::uint64_t now,
  std::uint8_t lockByte
) {
  const std::vector<std::uint8_t> head = bytes("t");
  const std::vector<std::uint8_t> lockId(OCL_PINLIB_MIN_LOCK_ID_SIZE, lockByte);
  ocl_pinlib_linked_publish_options options{};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(ocl_pinlib_linked_publish_options);
  options.object = reinterpret_cast<const std::uint8_t*>(target.data());
  options.object_length = target.size();
  options.head = head.data();
  options.head_length = head.size();
  options.source_object = reinterpret_cast<const std::uint8_t*>(source.data());
  options.source_object_length = source.size();
  options.lock_id = lockId.data();
  options.lock_id_length = lockId.size();
  options.now_ms = now;
  options.pin_created_at_ms = now;
  options.pin_updated_at_ms = now + 1;
  options.lock_expires_at_ms = now + 1000;

  ocl_pinlib_linked_publish_result_v1 result{};
  ocl_pinlib_error error{};
  require(ocl_pinlib_publish_linked_material_v1(env, &options, &result, &error), error, "publish linked target");
}

int run() {
  if (!getenvBool("OCL_PINLIB_PERF")) {
    std::cout << "OCL_PINLIB_PERF is not set; skipping Pinlib perf harness\n";
    return 77;
  }

  const std::uint64_t targetCount = getenvU64("OCL_PINLIB_PERF_TARGETS", 1000);
  const std::uint64_t payloadBytes = getenvU64("OCL_PINLIB_PERF_PAYLOAD_BYTES", 4096);
  const std::filesystem::path path = tempLmdbPath();
  const std::string oldSource = "univ:byt-perf-old";
  const std::string newSource = "univ:byt-perf-new";
  const std::string targetPrefix = "glob:img-pinlib-perf:";
  const std::vector<std::uint8_t> oldPayload(static_cast<std::size_t>(payloadBytes), 0x6f);
  const std::vector<std::uint8_t> newPayload(static_cast<std::size_t>(payloadBytes), 0x6e);

  try {
    EnvGuard env = openEnv(path);
    commitSource(env.env, oldSource, oldPayload, 1000, 0x10);
    commitSource(env.env, newSource, newPayload, 2000, 0x11);

    const auto publishStarted = Clock::now();
    for (std::uint64_t index = 0; index < targetCount; index += 1) {
      publishLinkedTarget(
        env.env,
        targetPrefix + "rev-" + std::to_string(index) + ":native",
        oldSource,
        3000 + index,
        static_cast<std::uint8_t>(0x20 + (index % 100))
      );
    }
    const std::uint64_t publishMs = elapsedMs(publishStarted);

    ocl_pinlib_linked_dependants_relink_options relink{};
    relink.version = OCL_PINLIB_ABI_VERSION;
    relink.size = sizeof(ocl_pinlib_linked_dependants_relink_options);
    relink.source_object = reinterpret_cast<const std::uint8_t*>(oldSource.data());
    relink.source_object_length = oldSource.size();
    relink.replacement_source_object = reinterpret_cast<const std::uint8_t*>(newSource.data());
    relink.replacement_source_object_length = newSource.size();
    relink.target_prefix = reinterpret_cast<const std::uint8_t*>(targetPrefix.data());
    relink.target_prefix_length = targetPrefix.size();
    relink.now_ms = 10000;
    relink.pin_updated_at_ms = 10001;
    relink.max_target_count = targetCount;

    ocl_pinlib_linked_dependants_relink_result_v1 relinkResult{};
    ocl_pinlib_error error{};
    const auto relinkStarted = Clock::now();
    require(
      ocl_pinlib_relink_linked_dependants_v1(env.env, &relink, &relinkResult, &error),
      error,
      "relink linked dependants"
    );
    const std::uint64_t relinkMs = elapsedMs(relinkStarted);

    ocl_pinlib_material_delete_options del{};
    del.version = OCL_PINLIB_ABI_VERSION;
    del.size = sizeof(ocl_pinlib_material_delete_options);
    del.object = reinterpret_cast<const std::uint8_t*>(oldSource.data());
    del.object_length = oldSource.size();
    del.is_contiguous = 1;
    del.chunk_count = 1;
    del.aggregation = OCL_PINLIB_AGGREGATION_CONTIGUOUS;
    ocl_pinlib_material_delete_result_v1 deleteResult{};
    const auto deleteStarted = Clock::now();
    require(ocl_pinlib_delete_material_v1(env.env, &del, &deleteResult, &error), error, "delete old source");
    const std::uint64_t deleteMs = elapsedMs(deleteStarted);

    std::cout
      << "{"
      << "\"targets\":" << targetCount
      << ",\"payload_bytes\":" << payloadBytes
      << ",\"publish_ms\":" << publishMs
      << ",\"relink_ms\":" << relinkMs
      << ",\"delete_ms\":" << deleteMs
      << ",\"visited_refs\":" << relinkResult.visited_ref_count
      << ",\"relinked_targets\":" << relinkResult.relinked_target_count
      << "}\n";
  } catch (...) {
    std::filesystem::remove_all(path);
    throw;
  }
  std::filesystem::remove_all(path);
  return 0;
}

} // namespace

int main() {
  try {
    return run();
  } catch (const std::exception& caught) {
    std::cerr << caught.what() << "\n";
    return 1;
  }
}
