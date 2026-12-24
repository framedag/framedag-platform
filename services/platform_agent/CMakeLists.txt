# FrameDAG Platform Agent: platform engine hosted as a framedag agent.
# Enabled when FRAMEDAG_AGENT_ROOT / FRAMEDAG_AGENT_BUILD point at a built
# framedag source tree and build directory.

set(FRAMEDAG_AGENT_ROOT "" CACHE PATH "Path to framedag source root")
set(FRAMEDAG_AGENT_BUILD "" CACHE PATH "Path to framedag build dir")

if(NOT EXISTS "${FRAMEDAG_AGENT_ROOT}/source/protos/platform_agent.proto" OR
   NOT EXISTS "${FRAMEDAG_AGENT_BUILD}/source/protos/platform_agent.grpc.pb.h")
  message(STATUS "framedag platform agent skipped (set FRAMEDAG_AGENT_ROOT and FRAMEDAG_AGENT_BUILD)")
  return()
endif()

find_package(OpenSSL REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(AGENT_FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale)
pkg_check_modules(AGENT_OPUS REQUIRED IMPORTED_TARGET opus)
pkg_check_modules(AGENT_SWRESAMPLE REQUIRED IMPORTED_TARGET libswresample)
find_library(AGENT_LIBYUV_LIBRARY NAMES yuv REQUIRED)

set(FD_SRC "${FRAMEDAG_AGENT_ROOT}/source")
set(FD_BUILD "${FRAMEDAG_AGENT_BUILD}")

add_executable(framedag_platform_agent
  main.cpp
  PlatformAgentService.cpp
  FramedagInternalStreamIn.cpp
)

target_include_directories(framedag_platform_agent PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${FD_SRC}/core/framedag_base"
  "${FD_SRC}/core/framedag_base/internal"
  "${FD_SRC}/core/common"
  "${FD_SRC}/cluster_manager/cpp"
  "${FD_SRC}/agent/audio/cpp"
  "${FRAMEDAG_AGENT_ROOT}/third_party/asio/include"
  "${FD_BUILD}/source/protos"
)

target_compile_definitions(framedag_platform_agent PRIVATE ASIO_STANDALONE ASIO_NO_DEPRECATED)

target_link_libraries(framedag_platform_agent PRIVATE
  framedag_engine_lib
  "${FD_BUILD}/source/agent/audio/cpp/libframedag_audio_agent_lib.a"
  "${FD_BUILD}/source/core/framedag_base/libframedag_base.a"
  "${FD_BUILD}/source/core/common/libframedag_common.a"
  "${FD_BUILD}/source/cluster_manager/cpp/libframedag_cluster_client.a"
  "${FD_BUILD}/source/protos/libframedag_protos.a"
  PkgConfig::GRPC
  PkgConfig::AGENT_FFMPEG
  PkgConfig::AGENT_OPUS
  PkgConfig::AGENT_SWRESAMPLE
  ${AGENT_LIBYUV_LIBRARY}
  OpenSSL::SSL
  OpenSSL::Crypto
  nlohmann_json::nlohmann_json
  Threads::Threads
)

set_target_properties(framedag_platform_agent PROPERTIES
  BUILD_RPATH "${FRAMEDAG_ORT_DIR}/lib;${FD_BUILD}/source/core/rtc_adapter"
  INSTALL_RPATH "${FRAMEDAG_ORT_DIR}/lib"
)
