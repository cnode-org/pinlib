#include "ocl/pinlib/pinlib.h"

#include <stdio.h>
#include <string.h>

static int fail(const char *operation, ocl_pinlib_error *error) {
  fprintf(stderr, "%s: %s\n", operation, error->message ? error->message : "Pinlib error");
  ocl_pinlib_error_clear(error);
  return 1;
}

int main(int argc, char **argv) {
  const char *path = argc > 1 ? argv[1] : "pinlib-example.lmdb";
  const uint8_t object[] = "example:greeting";
  const uint8_t payload[] = "Hello from Pinlib\n";
  const uint8_t lock_id[OCL_PINLIB_MIN_LOCK_ID_SIZE] = {0x42};
  ocl_pinlib_error error = {0};
  ocl_pinlib_env_options env_options = {0};
  ocl_pinlib_blob_commit_options commit_options = {0};
  ocl_pinlib_blob_commit_result_v1 result = {0};
  ocl_pinlib_env *env = NULL;

  env_options.version = OCL_PINLIB_ABI_VERSION;
  env_options.size = sizeof(env_options);
  env_options.path = path;
  if (ocl_pinlib_env_open(&env_options, &env, &error) != OCL_PINLIB_STATUS_OK) {
    return fail("open", &error);
  }

  commit_options.version = OCL_PINLIB_ABI_VERSION;
  commit_options.size = sizeof(commit_options);
  commit_options.object = object;
  commit_options.object_length = sizeof(object) - 1;
  commit_options.payload = payload;
  commit_options.payload_length = sizeof(payload) - 1;
  commit_options.lock_id = lock_id;
  commit_options.lock_id_length = sizeof(lock_id);
  commit_options.now_ms = 1000;
  commit_options.pin_created_at_ms = 1000;
  commit_options.pin_updated_at_ms = 1000;
  commit_options.lock_expires_at_ms = 5000;
  if (ocl_pinlib_commit_blob_material_v1(env, &commit_options, &result, &error) != OCL_PINLIB_STATUS_OK) {
    ocl_pinlib_env_close(env);
    return fail("commit", &error);
  }

  printf("published %.*s (%llu bytes) in %s\n",
         (int)commit_options.object_length,
         commit_options.object,
         (unsigned long long)result.byte_length,
         path);
  ocl_pinlib_env_close(env);
  ocl_pinlib_error_clear(&error);
  return 0;
}
