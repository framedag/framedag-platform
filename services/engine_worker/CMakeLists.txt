find_package(OpenCV REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Boost REQUIRED COMPONENTS system)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json 3 REQUIRED)

pkg_check_modules(GRPC REQUIRED IMPORTED_TARGET grpc++ protobuf)
pkg_check_modules(SPDLOG REQUIRED IMPORTED_TARGET spdlog)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libswscale libavutil)
pkg_check_modules(NICE REQUIRED IMPORTED_TARGET nice)
pkg_check_modules(SRTP2 REQUIRED IMPORTED_TARGET libsrtp2)
pkg_check_modules(GLIB2 REQUIRED IMPORTED_TARGET glib-2.0 gobject-2.0)

add_library(framedag_engine_lib STATIC
  MediaSource.cpp
  TypedGraph.cpp
  NodeEventProcessor.cpp
  DagExecutor.cpp
  WorkerService.cpp
  stream/FFmpegVideoDecoder.cpp
  stream/LiveStreamIn.cpp
  stream/WhepStreamIn.cpp
  stream/Gb28181StreamIn.cpp
  stream/MotionDetector.cpp
  stream/MediaStreamHub.cpp
  device/SADPScanner.cpp
  device/IsapiClient.cpp
  device/OnvifClient.cpp
  device/DhipScanner.cpp
  device/MdnsAndLocalScanner.cpp
  device/DeviceScannerHub.cpp
)

target_include_directories(framedag_engine_lib
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/stream"
    "${CMAKE_CURRENT_SOURCE_DIR}/device"
    "${FRAMEDAG_ORT_DIR}/include"
    ${Boost_INCLUDE_DIRS}
)

target_link_directories(framedag_engine_lib
  PUBLIC
    "${FRAMEDAG_ORT_DIR}/lib"
)

target_link_libraries(framedag_engine_lib
  PUBLIC
    framedag_core
    framedag_infer
    framedag_ort
    framedag_protos
    framedag_auth
    onnxruntime
    ${OpenCV_LIBS}
    Boost::system
    OpenSSL::SSL
    OpenSSL::Crypto
    nlohmann_json::nlohmann_json
    PkgConfig::GRPC
    PkgConfig::SPDLOG
    PkgConfig::FFMPEG
    PkgConfig::NICE
    PkgConfig::SRTP2
    PkgConfig::GLIB2
    Threads::Threads
)

if(FRAMEDAG_LIBTORCH_CUDA_FOUND)
  target_compile_definitions(framedag_engine_lib PUBLIC FRAMEDAG_LIBTORCH_CUDA=1)
endif()

set_target_properties(framedag_engine_lib PROPERTIES
  BUILD_RPATH "${FRAMEDAG_ORT_DIR}/lib"
)

add_executable(framedag_worker main.cpp)
target_link_libraries(framedag_worker PRIVATE framedag_engine_lib)
set_target_properties(framedag_worker PROPERTIES
  BUILD_RPATH "${FRAMEDAG_ORT_DIR}/lib"
  INSTALL_RPATH "${FRAMEDAG_ORT_DIR}/lib"
)
