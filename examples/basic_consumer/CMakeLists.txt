cmake_minimum_required(VERSION 3.20)
project(ocl_pinlib_basic_consumer LANGUAGES C CXX)

find_package(ocl_pinlib CONFIG REQUIRED)

add_executable(ocl_pinlib_basic_consumer main.c)
target_link_libraries(ocl_pinlib_basic_consumer PRIVATE OCL::ocl_pinlib)
