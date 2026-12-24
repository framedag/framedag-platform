find_package(OpenCV REQUIRED)
find_package(nlohmann_json 3 REQUIRED)

add_library(framedag_torch STATIC
  TorchModels.cpp
)
target_include_directories(framedag_torch
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    ${OpenCV_INCLUDE_DIRS}
)
target_link_libraries(framedag_torch
  PUBLIC
    ${TORCH_LIBRARIES}
    ${OpenCV_LIBS}
    nlohmann_json::nlohmann_json
)
target_compile_definitions(framedag_torch PUBLIC FRAMEDAG_HAS_LIBTORCH=1)
if(FRAMEDAG_LIBTORCH_DIR)
  set_target_properties(framedag_torch PROPERTIES
    BUILD_RPATH "${FRAMEDAG_LIBTORCH_DIR}/lib"
  )
endif()
