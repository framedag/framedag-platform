find_package(OpenCV REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)

add_library(framedag_infer STATIC
  InferenceCommon.cpp
)

target_include_directories(framedag_infer
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/libs/framedag_sdk"
    ${OpenCV_INCLUDE_DIRS}
)

target_link_libraries(framedag_infer
  PUBLIC
    ${OpenCV_LIBS}
    nlohmann_json::nlohmann_json
    Threads::Threads
)
