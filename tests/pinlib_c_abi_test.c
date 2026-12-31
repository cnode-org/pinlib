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

static int inspect_aggregation(
  ocl_pinlib_env *env,
  const uint8_t *object,
  size_t object_length,
  uint32_t aggregation,
  uint32_t status,
  ocl_pinlib_error *error
) {
  ocl_pinlib_material_inspect_options options = {0};
  ocl_pinlib_material_inspect_v1 result = {0};
  options.version = OCL_PINLIB_ABI_VERSION;
  options.size = sizeof(options);
  options.now_ms = 1500;
  if (ocl_pinlib_inspect_material_v1(env, (const char *)object, &options, &result, error) != OCL_PINLIB_STATUS_OK) return 1;
  return result.aggregation == aggregation && result.status == status ? 0 : 1;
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
  const uint8_t span_object[] = "artifact:span";
  const uint8_t linked_object[] = "artifact:linked";
  const uint8_t absent_object[] = "artifact:absent";
  const uint8_t span_head[] = {0xa1};
  const uint8_t linked_head[] = {0xb1};
  const uint8_t absent_head[] = {0xc1};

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

  {
    ocl_pinlib_span_publish_options options = {0};
    ocl_pinlib_span_publish_result_v1 result = {0};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(options);
    options.object = span_object;
    options.object_length = sizeof(span_object) - 1;
    options.head = span_head;
    options.head_length = sizeof(span_head);
    options.source_object = object;
    options.source_object_length = sizeof(object) - 1;
    options.source_offset = 1;
    options.source_length = 2;
    options.lock_id = lock_id;
    options.lock_id_length = sizeof(lock_id);
    options.now_ms = 1100;
    options.pin_created_at_ms = 1100;
    options.pin_updated_at_ms = 1100;
    options.lock_expires_at_ms = 2100;
    if (check(ocl_pinlib_publish_span_material_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK) != 0) goto fail;
  }

  {
    ocl_pinlib_linked_publish_options options = {0};
    ocl_pinlib_linked_publish_result_v1 result = {0};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(options);
    options.object = linked_object;
    options.object_length = sizeof(linked_object) - 1;
    options.head = linked_head;
    options.head_length = sizeof(linked_head);
    options.source_object = object;
    options.source_object_length = sizeof(object) - 1;
    options.lock_id = lock_id;
    options.lock_id_length = sizeof(lock_id);
    options.now_ms = 1101;
    options.pin_created_at_ms = 1101;
    options.pin_updated_at_ms = 1101;
    options.lock_expires_at_ms = 2101;
    if (check(ocl_pinlib_publish_linked_material_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK) != 0) goto fail;
  }

  {
    ocl_pinlib_absent_material_publish_options options = {0};
    ocl_pinlib_absent_material_publish_result_v1 result = {0};
    options.version = OCL_PINLIB_ABI_VERSION;
    options.size = sizeof(options);
    options.object = absent_object;
    options.object_length = sizeof(absent_object) - 1;
    options.head = absent_head;
    options.head_length = sizeof(absent_head);
    options.payload_length = 2;
    options.lock_id = lock_id;
    options.lock_id_length = sizeof(lock_id);
    options.now_ms = 1102;
    options.pin_created_at_ms = 1102;
    options.pin_updated_at_ms = 1102;
    options.lock_expires_at_ms = 2102;
    if (check(ocl_pinlib_publish_absent_material_v1(env, &options, &result, &error) == OCL_PINLIB_STATUS_OK) != 0) goto fail;
  }

  ocl_pinlib_env_close(env);
  ocl_pinlib_error_clear(&error);
  env = NULL;
  if (check(ocl_pinlib_env_open(&env_options, &env, &error) == OCL_PINLIB_STATUS_OK) != 0) goto fail;
  if (inspect_aggregation(env, span_object, sizeof(span_object) - 1, OCL_PINLIB_AGGREGATION_SPAN, OCL_PINLIB_MATERIAL_COMPLETE, &error) != 0) goto fail;
  if (inspect_aggregation(env, linked_object, sizeof(linked_object) - 1, OCL_PINLIB_AGGREGATION_LINKED, OCL_PINLIB_MATERIAL_COMPLETE, &error) != 0) goto fail;
  if (inspect_aggregation(env, absent_object, sizeof(absent_object) - 1, OCL_PINLIB_AGGREGATION_ABSENT, OCL_PINLIB_MATERIAL_INCOMPLETE, &error) != 0) goto fail;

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

fail:
  ocl_pinlib_error_clear(&error);
  if (env) ocl_pinlib_env_close(env);
  cleanup_path(path);
  return 1;
}
