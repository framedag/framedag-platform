find_package(Threads REQUIRED)
find_package(OpenCV REQUIRED)
find_package(nlohmann_json 3 REQUIRED)

add_executable(framedag_trainer main.cpp)
target_link_libraries(framedag_trainer PRIVATE
  framedag_torch
  nlohmann_json::nlohmann_json
  ${OpenCV_LIBS}
  Threads::Threads
)
if(FRAMEDAG_LIBTORCH_DIR)
  set_target_properties(framedag_trainer PROPERTIES
    BUILD_RPATH "${FRAMEDAG_LIBTORCH_DIR}/lib"
    INSTALL_RPATH "${FRAMEDAG_LIBTORCH_DIR}/lib"
  )
endif()
