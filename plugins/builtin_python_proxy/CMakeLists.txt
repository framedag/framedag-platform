find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)

add_library(vision_plugin_python SHARED
  PythonProxyPlugin.cpp
)

target_include_directories(vision_plugin_python
  PRIVATE
    "${CMAKE_SOURCE_DIR}/libs/vision_sdk"
)

target_compile_definitions(vision_plugin_python
  PRIVATE
    VISION_SANDBOX_DIR="${CMAKE_SOURCE_DIR}/python_sandbox"
)

target_link_libraries(vision_plugin_python
  PRIVATE
    nlohmann_json::nlohmann_json
    rt
    Threads::Threads
)

set_target_properties(vision_plugin_python PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)
