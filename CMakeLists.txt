cmake_minimum_required(VERSION 3.20)

project(ocl_pinlib VERSION 0.1.0 LANGUAGES C CXX)

find_package(Threads REQUIRED)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(OCL_LMDB_VENDOR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/liblmdb")

add_library(ocl_pinlib_lmdb STATIC
  ${OCL_LMDB_VENDOR_DIR}/mdb.c
  ${OCL_LMDB_VENDOR_DIR}/midl.c
)

# LMDB accesses memory-mapped database pages through its own page structures.
# UBSan reports those intentional casts as alignment violations inside the
# vendored implementation; keep sanitizer instrumentation on Pinlib and tests.
set_source_files_properties(
  ${OCL_LMDB_VENDOR_DIR}/mdb.c
  ${OCL_LMDB_VENDOR_DIR}/midl.c
  PROPERTIES COMPILE_OPTIONS "-fno-sanitize=undefined"
)

target_include_directories(ocl_pinlib_lmdb
  PUBLIC
    $<BUILD_INTERFACE:${OCL_LMDB_VENDOR_DIR}>
)

set_target_properties(ocl_pinlib_lmdb PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(ocl_pinlib_lmdb PUBLIC Threads::Threads)

add_library(ocl_pinlib STATIC
  src/pinlib.cpp
)

set_target_properties(ocl_pinlib PROPERTIES POSITION_INDEPENDENT_CODE ON)

target_include_directories(ocl_pinlib
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

target_compile_features(ocl_pinlib PUBLIC cxx_std_20)
target_link_libraries(ocl_pinlib PUBLIC ocl_pinlib_lmdb)

option(OCL_PINLIB_BUILD_SQLITE "Build OCL Pinlib SQLite module" ON)

if(OCL_PINLIB_BUILD_SQLITE)
  find_package(SQLite3)
endif()

if(OCL_PINLIB_BUILD_SQLITE AND SQLite3_FOUND)
  if(NOT TARGET SQLite3::SQLite3)
    add_library(SQLite3::SQLite3 UNKNOWN IMPORTED)
    set_target_properties(SQLite3::SQLite3 PROPERTIES
      IMPORTED_LOCATION "${SQLite3_LIBRARIES}"
      INTERFACE_INCLUDE_DIRECTORIES "${SQLite3_INCLUDE_DIRS}"
    )
  endif()

  add_library(ocl_pinlib_sqlite MODULE
    src/pinlib_sqlite.cpp
  )
  target_compile_features(ocl_pinlib_sqlite PRIVATE cxx_std_20)
  target_include_directories(ocl_pinlib_sqlite PRIVATE ${SQLite3_INCLUDE_DIRS})
  target_link_libraries(ocl_pinlib_sqlite PRIVATE ocl_pinlib SQLite3::SQLite3)
  set_target_properties(ocl_pinlib_sqlite PROPERTIES
    PREFIX ""
    OUTPUT_NAME "ocl_pinlib"
  )
  if(MSVC)
    target_compile_options(ocl_pinlib_sqlite PRIVATE /W4)
  else()
    target_compile_options(ocl_pinlib_sqlite PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endif()

if(MSVC)
  target_compile_options(ocl_pinlib PRIVATE /W4)
else()
  target_compile_options(ocl_pinlib PRIVATE -Wall -Wextra -Wpedantic)
endif()

option(OCL_PINLIB_BUILD_TESTS "Build OCL Pinlib native tests" ON)

if(OCL_PINLIB_BUILD_TESTS)
  enable_testing()
  add_executable(ocl_pinlib_test
    tests/pinlib_test.cpp
  )
  target_link_libraries(ocl_pinlib_test PRIVATE ocl_pinlib)
  add_test(NAME ocl_pinlib_test COMMAND ocl_pinlib_test)

  add_executable(ocl_pinlib_c_abi_test
    tests/pinlib_c_abi_test.c
  )
  target_link_libraries(ocl_pinlib_c_abi_test PRIVATE ocl_pinlib)
  add_test(NAME ocl_pinlib_c_abi_test COMMAND ocl_pinlib_c_abi_test)

  add_executable(ocl_pinlib_fixture_test
    tests/pinlib_fixture_test.cpp
  )
  target_link_libraries(ocl_pinlib_fixture_test PRIVATE ocl_pinlib)
  add_test(NAME ocl_pinlib_fixture_test COMMAND ocl_pinlib_fixture_test)
  set_tests_properties(ocl_pinlib_fixture_test PROPERTIES
    SKIP_RETURN_CODE 77
  )

  add_executable(ocl_pinlib_perf_test
    tests/pinlib_perf_test.cpp
  )
  target_link_libraries(ocl_pinlib_perf_test PRIVATE ocl_pinlib)
  add_test(NAME ocl_pinlib_perf_test COMMAND ocl_pinlib_perf_test)
  set_tests_properties(ocl_pinlib_perf_test PROPERTIES
    LABELS "pinlib;perf"
    SKIP_RETURN_CODE 77
  )

  if(SQLite3_FOUND)
    add_executable(ocl_pinlib_sqlite_test
      src/pinlib_sqlite.cpp
      tests/pinlib_sqlite_test.cpp
    )
    target_link_libraries(ocl_pinlib_sqlite_test PRIVATE ocl_pinlib SQLite3::SQLite3)
    target_compile_features(ocl_pinlib_sqlite_test PRIVATE cxx_std_20)
    target_compile_definitions(ocl_pinlib_sqlite_test PRIVATE
      SQLITE_CORE
    )
    add_test(NAME ocl_pinlib_sqlite_test COMMAND ocl_pinlib_sqlite_test)
  endif()
endif()

install(
  TARGETS ocl_pinlib_lmdb ocl_pinlib
  EXPORT ocl_pinlibTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

if(TARGET ocl_pinlib_sqlite)
  install(
    TARGETS ocl_pinlib_sqlite
    EXPORT ocl_pinlibTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  )
endif()

install(
  DIRECTORY include/
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(
  EXPORT ocl_pinlibTargets
  FILE ocl_pinlibTargets.cmake
  NAMESPACE OCL::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ocl_pinlib
)

configure_package_config_file(
  cmake/ocl_pinlibConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/ocl_pinlibConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ocl_pinlib
)

write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/ocl_pinlibConfigVersion.cmake
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY SameMajorVersion
)

install(
  FILES
    ${CMAKE_CURRENT_BINARY_DIR}/ocl_pinlibConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/ocl_pinlibConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ocl_pinlib
)
