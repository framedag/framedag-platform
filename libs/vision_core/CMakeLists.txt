find_package(OpenCV REQUIRED)
find_package(ZLIB REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)

add_library(vision_core STATIC
  ImageBuffer.cpp
  FramePacket.cpp
  DagSpec.cpp
  PluginLoader.cpp
  ZipWriter.cpp
)

target_include_directories(vision_core
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/libs/vision_sdk"
    ${OpenCV_INCLUDE_DIRS}
)

target_link_libraries(vision_core
  PUBLIC
    ${OpenCV_LIBS}
    ZLIB::ZLIB
    nlohmann_json::nlohmann_json
    ${CMAKE_DL_LIBS}
    Threads::Threads
)
