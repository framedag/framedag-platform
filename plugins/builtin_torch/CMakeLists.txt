find_package(OpenCV REQUIRED)
find_package(nlohmann_json 3 REQUIRED)

add_library(framedag_plugin_torch SHARED
  BuiltinTorchPlugin.cpp
)
target_include_directories(framedag_plugin_torch
  PRIVATE
    "${CMAKE_SOURCE_DIR}/libs/framedag_sdk"
    "${CMAKE_SOURCE_DIR}/libs/framedag_infer"
    ${OpenCV_INCLUDE_DIRS}
)
target_link_libraries(framedag_plugin_torch
  PRIVATE
    framedag_torch
    framedag_infer
    nlohmann_json::nlohmann_json
    ${OpenCV_LIBS}
)
set_target_properties(framedag_plugin_torch PROPERTIES
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)
if(FRAMEDAG_LIBTORCH_DIR)
  set_target_properties(framedag_plugin_torch PROPERTIES
    BUILD_RPATH "${FRAMEDAG_LIBTORCH_DIR}/lib"
  )
endif()
