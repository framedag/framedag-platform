find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)

add_library(framedag_plugin_python SHARED
  PythonProxyPlugin.cpp
)

target_include_directories(framedag_plugin_python
  PRIVATE
    "${CMAKE_SOURCE_DIR}/sdk/cpp/include"
)

target_compile_definitions(framedag_plugin_python
  PRIVATE
    FRAMEDAG_SANDBOX_DIR="${CMAKE_SOURCE_DIR}/python_sandbox"
    FRAMEDAG_PYTHON_SDK_DIR="${CMAKE_SOURCE_DIR}/sdk/python"
)

find_library(FRAMEDAG_RT_LIBRARY NAMES rt)
target_link_libraries(framedag_plugin_python
  PRIVATE
    nlohmann_json::nlohmann_json
    Threads::Threads
)
if(FRAMEDAG_RT_LIBRARY)
  target_link_libraries(framedag_plugin_python PRIVATE "${FRAMEDAG_RT_LIBRARY}")
endif()

set_target_properties(framedag_plugin_python PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)
