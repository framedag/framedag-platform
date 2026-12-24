cmake_minimum_required(VERSION 3.25)

project(framedag VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS "-std=c++20")
check_cxx_source_compiles([=[
#include <format>
#include <string>
int main() {
    std::string s = std::format("{}-{:02d}", "ok", 1);
    return s.empty() ? 1 : 0;
}
]=] FRAMEDAG_HAS_STD_FORMAT)
unset(CMAKE_REQUIRED_FLAGS)
if(NOT FRAMEDAG_HAS_STD_FORMAT)
  message(FATAL_ERROR
    "FrameDAG requires C++20 <format> support. Use GCC >= 13 (validated with GCC 14.3) "
    "or Clang with libstdc++ >= 13. On Ubuntu 22.04 install g++-14 from "
    "ppa:ubuntu-toolchain-r/test and select it with update-alternatives.")
endif()

option(FRAMEDAG_BUILD_TESTS "Build FrameDAG GTest unit and integration tests" ON)
option(FRAMEDAG_ENABLE_WARNINGS "Enable compiler warning flags" ON)
set(FRAMEDAG_ORT_DIR "${CMAKE_SOURCE_DIR}/third_party/onnxruntime" CACHE PATH "Path to unpacked ONNX Runtime C++ SDK")

if(FRAMEDAG_ENABLE_WARNINGS)
  if(MSVC)
    add_compile_options(/W4)
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic)
  endif()
endif()

find_package(OpenCV REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(ZLIB REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(Boost REQUIRED COMPONENTS system)

find_path(FRAMEDAG_ORT_INCLUDE_DIR onnxruntime_cxx_api.h HINTS "${FRAMEDAG_ORT_DIR}/include" REQUIRED)
find_library(FRAMEDAG_ORT_LIBRARY NAMES onnxruntime HINTS "${FRAMEDAG_ORT_DIR}/lib" REQUIRED)

pkg_check_modules(GRPC REQUIRED IMPORTED_TARGET grpc++ protobuf)
pkg_check_modules(SPDLOG REQUIRED IMPORTED_TARGET spdlog)

add_subdirectory(proto)
add_subdirectory(libs/framedag_infer)
add_subdirectory(libs/framedag_ort)
add_subdirectory(libs/framedag_auth)
add_subdirectory(libs/framedag_core)

set(_saved_lib_out_dir "${CMAKE_LIBRARY_OUTPUT_DIRECTORY}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins")
add_subdirectory(plugins/builtin_cv)
add_subdirectory(plugins/builtin_ort)
add_subdirectory(plugins/builtin_tracking)
add_subdirectory(plugins/builtin_python_proxy)
add_subdirectory(plugins/builtin_openvino)
add_subdirectory(plugins/builtin_tensorrt)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${_saved_lib_out_dir}")

add_subdirectory(services/engine_worker)
add_subdirectory(services/control_plane)

if(FRAMEDAG_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
