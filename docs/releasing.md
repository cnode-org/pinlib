# Releasing Pinlib

This procedure is for a public Pinlib release.

## Before tagging

1. Update `CHANGELOG.md` with the release version and date.
2. Confirm the MIT `LICENSE` and `vendor/liblmdb/LICENSE` are present.
3. Configure and build a clean release tree:

   ```sh
   cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
   cmake --build build-release --parallel
   ```

4. Run the standard tests:

   ```sh
   ctest --test-dir build-release --output-on-failure
   ```

5. Run the external fixture test when private fixtures are available:

   ```sh
   OCL_PINLIB_FIXTURES=/path/to/fixtures \
     ctest --test-dir build-release --output-on-failure
   ```

6. Verify the SQLite-disabled build and installed external consumer using the
   workflow documented in `.github/workflows/ci.yml`.
7. Install to a temporary prefix and confirm the exported CMake package is
   usable by `examples/basic_consumer`.
8. Review the public diff, generated package files, and repository status.

## Tagging

Use the project version from `CMakeLists.txt` and create an annotated tag:

```sh
git tag -a v0.1.0 -m "Pinlib v0.1.0"
git push origin main v0.1.0
```

Create the hosting-platform release from that tag and copy the matching
`CHANGELOG.md` section into the release notes.

## Release notes should include

- the Pinlib version and supported environments;
- the storage and API capabilities included;
- whether the SQLite extension is included;
- build and installation instructions;
- known limitations or skipped checks;
- the MIT and vendored LMDB licensing notice.
