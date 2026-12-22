find_package(OpenCV REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)

add_library(vision_plugin_ort SHARED
  BuiltinOrtPlugin.cpp
)

target_include_directories(vision_plugin_ort
  PRIVATE
    "${CMAKE_SOURCE_DIR}/libs/vision_sdk"
    "${VISION_ORT_DIR}/include"
    ${OpenCV_INCLUDE_DIRS}
)

target_link_directories(vision_plugin_ort
  PRIVATE
    "${VISION_ORT_DIR}/lib"
)

target_link_libraries(vision_plugin_ort
  PRIVATE
    onnxruntime
    ${OpenCV_LIBS}
    nlohmann_json::nlohmann_json
    Threads::Threads
)

set_target_properties(vision_plugin_ort PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  BUILD_RPATH "${VISION_ORT_DIR}/lib"
  INSTALL_RPATH "${VISION_ORT_DIR}/lib"
)
