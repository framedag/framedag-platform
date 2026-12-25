find_package(OpenCV REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)

add_library(framedag_sdk STATIC
  src/framedag_inference.cpp
)
target_include_directories(framedag_sdk
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    ${OpenCV_INCLUDE_DIRS}
)
target_link_libraries(framedag_sdk
  PUBLIC
    ${OpenCV_LIBS}
    nlohmann_json::nlohmann_json
    Threads::Threads
)
