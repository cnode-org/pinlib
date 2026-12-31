# Basic consumer

This example uses only Pinlib's installed C ABI. It opens an LMDB environment
and publishes one opaque artifact with a small payload.

Build Pinlib and install it first, then configure this example:

```sh
cmake -S examples/basic_consumer -B build-example \
  -DCMAKE_PREFIX_PATH=/path/to/pinlib/install
cmake --build build-example
./build-example/ocl_pinlib_basic_consumer /tmp/example-pinlib.lmdb
```

The application owns the object-key vocabulary. Pinlib only stores and
publishes the supplied bytes.
