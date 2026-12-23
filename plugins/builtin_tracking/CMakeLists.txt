find_package(nlohmann_json 3 REQUIRED)

add_library(framedag_plugin_tracking SHARED
  BuiltinTrackingPlugin.cpp
)

target_include_directories(framedag_plugin_tracking
  PRIVATE
    "${CMAKE_SOURCE_DIR}/libs/framedag_sdk"
)

target_link_libraries(framedag_plugin_tracking
  PRIVATE
    nlohmann_json::nlohmann_json
)

set_target_properties(framedag_plugin_tracking PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)
