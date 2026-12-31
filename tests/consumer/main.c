#include "ocl/pinlib/pinlib.h"

int main(void) {
  return ocl_pinlib_abi_version() == OCL_PINLIB_ABI_VERSION ? 0 : 1;
}
