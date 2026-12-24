find_package(OpenCV REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)

add_library(framedag_plugin_ort SHARED
  BuiltinOrtPlugin.cpp
)

target_include_directories(framedag_plugin_ort
  PRIVATE
    "${CMAKE_SOURCE_DIR}/libs/framedag_sdk"
    "${FRAMEDAG_ORT_INCLUDE_DIR}"
    ${OpenCV_INCLUDE_DIRS}
)

target_link_libraries(framedag_plugin_ort
  PRIVATE
    framedag_infer
    framedag_ort
    "${FRAMEDAG_ORT_LIBRARY}"
    ${OpenCV_LIBS}
    nlohmann_json::nlohmann_json
    Threads::Threads
)

get_filename_component(FRAMEDAG_ORT_LIB_DIR "${FRAMEDAG_ORT_LIBRARY}" DIRECTORY)
set_target_properties(framedag_plugin_ort PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
  BUILD_RPATH "${FRAMEDAG_ORT_LIB_DIR}"
  INSTALL_RPATH "${FRAMEDAG_ORT_LIB_DIR}"
)
