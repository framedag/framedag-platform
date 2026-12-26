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
  graph/TypedGraphValues.cpp
  graph/TypedGraphDescriptors.cpp
  graph/TypedGraphImageOps.cpp
  graph/TypedGraphMaskOps.cpp
  graph/TypedGraphCascadeOps.cpp
  graph/TypedGraphPluginBridge.cpp
  graph/TypedGraphGroups.cpp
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
    "${CMAKE_CURRENT_SOURCE_DIR}/graph"
    "${CMAKE_CURRENT_SOURCE_DIR}/stream"
    "${CMAKE_CURRENT_SOURCE_DIR}/device"
    ${Boost_INCLUDE_DIRS}
)

target_link_libraries(framedag_engine_lib
  PUBLIC
    framedag_core
    framedag_protos
    framedag_auth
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

add_executable(framedag_worker main.cpp)
target_link_libraries(framedag_worker PRIVATE framedag_engine_lib)
