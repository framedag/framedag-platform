find_package(OpenCV REQUIRED)
find_package(ZLIB REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)

add_library(framedag_core STATIC
  ImageBuffer.cpp
  FramePacket.cpp
  Event.cpp
  DagSpec.cpp
  PluginLoader.cpp
  ZipWriter.cpp
)

target_include_directories(framedag_core
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/libs/framedag_sdk"
    ${OpenCV_INCLUDE_DIRS}
)

target_link_libraries(framedag_core
  PUBLIC
    ${OpenCV_LIBS}
    ZLIB::ZLIB
    nlohmann_json::nlohmann_json
    ${CMAKE_DL_LIBS}
    Threads::Threads
)
