find_package(Threads REQUIRED)
find_package(nlohmann_json 3 REQUIRED)

add_library(framedag_ort STATIC
  OrtBackend.cpp
)

target_include_directories(framedag_ort
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FRAMEDAG_ORT_DIR}/include"
)

target_link_directories(framedag_ort
  PUBLIC
    "${FRAMEDAG_ORT_DIR}/lib"
)

target_link_libraries(framedag_ort
  PUBLIC
    framedag_infer
    onnxruntime
    nlohmann_json::nlohmann_json
    Threads::Threads
)
