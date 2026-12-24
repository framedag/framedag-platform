find_package(OpenCV REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)

option(FRAMEDAG_ENABLE_TENSORRT "Build TensorRT inference backend plugin if SDK is available" ON)
if(NOT FRAMEDAG_ENABLE_TENSORRT)
  message(STATUS "TensorRT backend plugin disabled by FRAMEDAG_ENABLE_TENSORRT=OFF")
  return()
endif()

set(FRAMEDAG_TENSORRT_DIR "" CACHE PATH "Path to unpacked TensorRT SDK (include/ and lib/)")
find_path(FRAMEDAG_TENSORRT_INCLUDE_DIR
  NAMES NvInfer.h
  HINTS
    "${FRAMEDAG_TENSORRT_DIR}/include"
    "/usr/include/x86_64-linux-gnu"
    "/usr/include"
    "/usr/local/include"
)
find_path(FRAMEDAG_TENSORRT_ONNX_PARSER_INCLUDE_DIR
  NAMES NvOnnxParser.h
  HINTS
    "${FRAMEDAG_TENSORRT_DIR}/include"
    "/usr/include/x86_64-linux-gnu"
    "/usr/include"
    "/usr/local/include"
)
find_library(FRAMEDAG_TENSORRT_NVINFER_LIBRARY
  NAMES nvinfer
  HINTS
    "${FRAMEDAG_TENSORRT_DIR}/lib"
    "${FRAMEDAG_TENSORRT_DIR}/lib64"
    "/usr/lib/x86_64-linux-gnu"
    "/usr/lib"
    "/usr/local/lib"
)
find_library(FRAMEDAG_TENSORRT_NVONNXPARSER_LIBRARY
  NAMES nvonnxparser
  HINTS
    "${FRAMEDAG_TENSORRT_DIR}/lib"
    "${FRAMEDAG_TENSORRT_DIR}/lib64"
    "/usr/lib/x86_64-linux-gnu"
    "/usr/lib"
    "/usr/local/lib"
)
find_path(FRAMEDAG_CUDA_INCLUDE_DIR
  NAMES cuda_runtime_api.h
  HINTS
    "$ENV{CUDA_HOME}/include"
    "/usr/local/cuda/include"
    "/usr/include"
)
find_library(FRAMEDAG_CUDART_LIBRARY
  NAMES cudart
  HINTS
    "$ENV{CUDA_HOME}/lib64"
    "/usr/local/cuda/lib64"
    "/usr/lib/x86_64-linux-gnu"
    "/usr/lib"
)

if(NOT (FRAMEDAG_TENSORRT_INCLUDE_DIR AND FRAMEDAG_TENSORRT_ONNX_PARSER_INCLUDE_DIR AND
        FRAMEDAG_TENSORRT_NVINFER_LIBRARY AND FRAMEDAG_TENSORRT_NVONNXPARSER_LIBRARY AND
        FRAMEDAG_CUDA_INCLUDE_DIR AND FRAMEDAG_CUDART_LIBRARY))
  message(STATUS "TensorRT SDK/CUDA runtime not found; skipping framedag_plugin_tensorrt (set FRAMEDAG_TENSORRT_DIR to enable)")
  return()
endif()

add_library(framedag_plugin_tensorrt SHARED
  BuiltinTensorRtPlugin.cpp
)

target_include_directories(framedag_plugin_tensorrt
  PRIVATE
    "${CMAKE_SOURCE_DIR}/libs/framedag_sdk"
    "${FRAMEDAG_TENSORRT_INCLUDE_DIR}"
    "${FRAMEDAG_TENSORRT_ONNX_PARSER_INCLUDE_DIR}"
    "${FRAMEDAG_CUDA_INCLUDE_DIR}"
    ${OpenCV_INCLUDE_DIRS}
)

target_link_libraries(framedag_plugin_tensorrt
  PRIVATE
    framedag_infer
    ${OpenCV_LIBS}
    nlohmann_json::nlohmann_json
    Threads::Threads
    "${FRAMEDAG_TENSORRT_NVINFER_LIBRARY}"
    "${FRAMEDAG_TENSORRT_NVONNXPARSER_LIBRARY}"
    "${FRAMEDAG_CUDART_LIBRARY}"
)

get_filename_component(FRAMEDAG_TENSORRT_LIB_DIR "${FRAMEDAG_TENSORRT_NVINFER_LIBRARY}" DIRECTORY)
get_filename_component(FRAMEDAG_CUDA_LIB_DIR "${FRAMEDAG_CUDART_LIBRARY}" DIRECTORY)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  # TensorRT headers emit deprecation warnings from legacy API declarations.
  target_compile_options(framedag_plugin_tensorrt PRIVATE -Wno-deprecated-declarations)
endif()
set_target_properties(framedag_plugin_tensorrt PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  BUILD_RPATH "${FRAMEDAG_TENSORRT_LIB_DIR};${FRAMEDAG_CUDA_LIB_DIR}"
  INSTALL_RPATH "${FRAMEDAG_TENSORRT_LIB_DIR};${FRAMEDAG_CUDA_LIB_DIR}"
)
