find_package(OpenCV REQUIRED)
find_package(nlohmann_json 3 REQUIRED)

add_library(framedag_plugin_cv SHARED
  BuiltinCvPlugin.cpp
)

target_include_directories(framedag_plugin_cv
  PRIVATE
    "${CMAKE_SOURCE_DIR}/libs/framedag_sdk"
    ${OpenCV_INCLUDE_DIRS}
)

target_link_libraries(framedag_plugin_cv
  PRIVATE
    ${OpenCV_LIBS}
    nlohmann_json::nlohmann_json
)

set_target_properties(framedag_plugin_cv PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)
