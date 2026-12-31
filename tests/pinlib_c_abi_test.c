#include "ocl/pinlib/pinlib.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int check(int condition) {
  return condition ? 0 : 1;
}

static void cleanup_path(const char *path) {
  char file[256];
  strcpy(file, path);
  strcat(file, "/data.mdb");
  unlink(file);
  strcpy(file, path);
  strcat(file, "/lock.mdb");
  unlink(file);
  rmdir(path);
}

int main(void) {
  char path[] = "/tmp/ocl-pinlib-c-abi-test-XXXXXX";
  const uint8_t object[] = "artifact:example";
  const uint8_t head[] = {0x01, 0x02, 0x03};
  const uint8_t payload[] = {0x10, 0x20, 0x30, 0x40};
  const uint8_t lock_id[OCL_PINLIB_MIN_LOCK_ID_SIZE] = {0};
  ocl_pinlib_error error = {0};
  ocl_pinlib_env_options env_options = {0};
  ocl_pinlib_env *env = NULL;
  ocl_pinlib_blob_commit_options commit = {0};
  ocl_pinlib_blob_commit_result_v1 result = {0};
  ocl_pinlib_material_read_options read_options = {0};
  ocl_pinlib_material_read_result_v1 read_result = {0};
  uint8_t read_buffer[sizeof(head) + sizeof(payload)];

  if (mkdtemp(path) == NULL) return 1;

  if (check(ocl_pinlib_abi_version() == OCL_PINLIB_ABI_VERSION) != 0) return 1;

  env_options.version = OCL_PINLIB_ABI_VERSION;
  env_options.size = sizeof(env_options);
  env_options.path = path;
  if (check(ocl_pinlib_env_open(&env_options, &env, &error) == OCL_PINLIB_STATUS_OK) != 0) {
    cleanup_path(path);
    return 1;
  }

  commit.version = OCL_PINLIB_ABI_VERSION;
  commit.size = sizeof(commit);
  commit.object = object;
  commit.object_length = strlen((const char *)object);
  commit.head = head;
  commit.head_length = sizeof(head);
  commit.payload = payload;
  commit.payload_length = sizeof(payload);
  commit.lock_id = lock_id;
  commit.lock_id_length = sizeof(lock_id);
  commit.now_ms = 1000;
  commit.pin_created_at_ms = 1000;
  commit.pin_updated_at_ms = 1000;
  commit.lock_expires_at_ms = 2000;

  if (check(ocl_pinlib_commit_blob_material_v1(env, &commit, &result, &error) == OCL_PINLIB_STATUS_OK) != 0) {
    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
    cleanup_path(path);
    return 1;
  }

  ocl_pinlib_env_close(env);
  ocl_pinlib_error_clear(&error);

  env = NULL;
  if (check(ocl_pinlib_env_open(&env_options, &env, &error) == OCL_PINLIB_STATUS_OK) != 0) {
    cleanup_path(path);
    return 1;
  }

  read_options.version = OCL_PINLIB_ABI_VERSION;
  read_options.size = sizeof(read_options);
  read_options.object = object;
  read_options.object_length = strlen((const char *)object);
  read_options.out = read_buffer;
  read_options.out_length = sizeof(read_buffer);
  if (check(ocl_pinlib_read_material_range_v1(env, &read_options, &read_result, &error) == OCL_PINLIB_STATUS_OK) != 0 ||
      check(read_result.bytes_read == sizeof(read_buffer)) != 0 ||
      check(memcmp(read_buffer, head, sizeof(head)) == 0) != 0 ||
      check(memcmp(read_buffer + sizeof(head), payload, sizeof(payload)) == 0) != 0) {
    ocl_pinlib_error_clear(&error);
    ocl_pinlib_env_close(env);
    cleanup_path(path);
    return 1;
  }

  ocl_pinlib_env_close(env);
  ocl_pinlib_error_clear(&error);
  cleanup_path(path);
  return 0;
}
