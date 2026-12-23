cmake_minimum_required(VERSION 3.25)

project(framedag VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(FRAMEDAG_BUILD_TESTS "Build FrameDAG GTest unit and integration tests" ON)
set(FRAMEDAG_ORT_DIR "${CMAKE_SOURCE_DIR}/third_party/onnxruntime" CACHE PATH "Path to unpacked ONNX Runtime C++ SDK")

find_package(OpenCV REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(ZLIB REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(Boost REQUIRED COMPONENTS system)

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
