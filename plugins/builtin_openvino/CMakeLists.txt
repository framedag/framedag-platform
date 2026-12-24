find_package(OpenCV REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)

option(FRAMEDAG_ENABLE_OPENVINO "Build OpenVINO inference backend plugin if SDK is available" ON)
if(NOT FRAMEDAG_ENABLE_OPENVINO)
  message(STATUS "OpenVINO backend plugin disabled by FRAMEDAG_ENABLE_OPENVINO=OFF")
  return()
endif()

set(FRAMEDAG_OPENVINO_DIR "" CACHE PATH "Path to unpacked OpenVINO runtime SDK")
set(FRAMEDAG_OPENVINO_TARGET "")
find_package(OpenVINO QUIET COMPONENTS Runtime HINTS "${FRAMEDAG_OPENVINO_DIR}")
if(OpenVINO_FOUND)
  if(TARGET openvino::runtime)
    set(FRAMEDAG_OPENVINO_TARGET openvino::runtime)
  endif()
endif()

if(NOT OpenVINO_FOUND)
  find_path(FRAMEDAG_OPENVINO_INCLUDE_DIR
    NAMES openvino/openvino.hpp
    PATHS
      "${FRAMEDAG_OPENVINO_DIR}/include"
      "${FRAMEDAG_OPENVINO_DIR}/runtime/include"
      "$ENV{OpenVINO_DIR}/include"
      "$ENV{OpenVINO_DIR}/runtime/include"
      "/usr/include"
      "/usr/local/include"
    PATH_SUFFIXES openvino
  )
  find_library(FRAMEDAG_OPENVINO_LIBRARY
    NAMES openvino
    PATHS
      "${FRAMEDAG_OPENVINO_DIR}/lib"
      "${FRAMEDAG_OPENVINO_DIR}/libs"
      "${FRAMEDAG_OPENVINO_DIR}/lib/intel64"
      "${FRAMEDAG_OPENVINO_DIR}/runtime/lib"
      "${FRAMEDAG_OPENVINO_DIR}/runtime/lib/intel64"
      "$ENV{OpenVINO_DIR}/lib"
      "$ENV{OpenVINO_DIR}/runtime/lib/intel64"
      "/usr/lib"
      "/usr/lib/x86_64-linux-gnu"
      "/usr/local/lib"
  )
endif()

if(NOT OpenVINO_FOUND AND NOT (FRAMEDAG_OPENVINO_INCLUDE_DIR AND FRAMEDAG_OPENVINO_LIBRARY))
  message(STATUS "OpenVINO SDK not found; skipping framedag_plugin_openvino (set FRAMEDAG_OPENVINO_DIR or OpenVINO_DIR to enable)")
  return()
endif()

add_library(framedag_plugin_openvino SHARED
  BuiltinOpenVinoPlugin.cpp
)

target_include_directories(framedag_plugin_openvino
  PRIVATE
    "${CMAKE_SOURCE_DIR}/libs/framedag_sdk"
    ${OpenCV_INCLUDE_DIRS}
)
if(FRAMEDAG_OPENVINO_INCLUDE_DIR)
  target_include_directories(framedag_plugin_openvino PRIVATE "${FRAMEDAG_OPENVINO_INCLUDE_DIR}")
endif()

target_link_libraries(framedag_plugin_openvino
  PRIVATE
    framedag_infer
    ${OpenCV_LIBS}
    nlohmann_json::nlohmann_json
    Threads::Threads
)
if(FRAMEDAG_OPENVINO_TARGET)
  target_link_libraries(framedag_plugin_openvino PRIVATE ${FRAMEDAG_OPENVINO_TARGET})
else()
  target_link_libraries(framedag_plugin_openvino PRIVATE "${FRAMEDAG_OPENVINO_LIBRARY}")
endif()

set(_openvino_rpath "")
if(FRAMEDAG_OPENVINO_LIBRARY)
  get_filename_component(_openvino_lib_dir "${FRAMEDAG_OPENVINO_LIBRARY}" DIRECTORY)
  set(_openvino_rpath "${_openvino_lib_dir}")
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  # OpenVINO public headers are not warning-clean under -Wall -Wextra -Wpedantic.
  target_compile_options(framedag_plugin_openvino PRIVATE -Wno-unused-parameter -Wno-pedantic)
endif()
set_target_properties(framedag_plugin_openvino PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  BUILD_RPATH "${_openvino_rpath}"
  INSTALL_RPATH "${_openvino_rpath}"
)
