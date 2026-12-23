find_package(OpenCV REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)

add_library(framedag_plugin_ort SHARED
  BuiltinOrtPlugin.cpp
)

target_include_directories(framedag_plugin_ort
  PRIVATE
    "${CMAKE_SOURCE_DIR}/libs/framedag_sdk"
    "${FRAMEDAG_ORT_DIR}/include"
    ${OpenCV_INCLUDE_DIRS}
)

target_link_directories(framedag_plugin_ort
  PRIVATE
    "${FRAMEDAG_ORT_DIR}/lib"
)

target_link_libraries(framedag_plugin_ort
  PRIVATE
    framedag_infer
    framedag_ort
    onnxruntime
    ${OpenCV_LIBS}
    nlohmann_json::nlohmann_json
    Threads::Threads
)

set_target_properties(framedag_plugin_ort PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  BUILD_RPATH "${FRAMEDAG_ORT_DIR}/lib"
  INSTALL_RPATH "${FRAMEDAG_ORT_DIR}/lib"
)
