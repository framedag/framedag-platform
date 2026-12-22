find_package(OpenCV REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json 3 REQUIRED)

pkg_check_modules(GRPC REQUIRED IMPORTED_TARGET grpc++ protobuf)
pkg_check_modules(SPDLOG REQUIRED IMPORTED_TARGET spdlog)

add_library(vision_engine_lib STATIC
  MediaSource.cpp
  DagExecutor.cpp
  WorkerService.cpp
)

target_include_directories(vision_engine_lib
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${VISION_ORT_DIR}/include"
)

target_link_directories(vision_engine_lib
  PUBLIC
    "${VISION_ORT_DIR}/lib"
)

target_link_libraries(vision_engine_lib
  PUBLIC
    vision_core
    vision_protos
    vision_auth
    onnxruntime
    ${OpenCV_LIBS}
    nlohmann_json::nlohmann_json
    PkgConfig::GRPC
    PkgConfig::SPDLOG
    Threads::Threads
)

set_target_properties(vision_engine_lib PROPERTIES
  BUILD_RPATH "${VISION_ORT_DIR}/lib"
)

add_executable(vision_worker main.cpp)
target_link_libraries(vision_worker PRIVATE vision_engine_lib)
set_target_properties(vision_worker PROPERTIES
  BUILD_RPATH "${VISION_ORT_DIR}/lib"
  INSTALL_RPATH "${VISION_ORT_DIR}/lib"
)
