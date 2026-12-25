find_package(GTest REQUIRED)
find_package(OpenCV REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(Boost REQUIRED COMPONENTS system)
find_package(Threads REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(PkgConfig REQUIRED)

pkg_check_modules(GRPC REQUIRED IMPORTED_TARGET grpc++ protobuf)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libswscale libavutil)
pkg_check_modules(NICE REQUIRED IMPORTED_TARGET nice)
pkg_check_modules(SRTP2 REQUIRED IMPORTED_TARGET libsrtp2)
pkg_check_modules(GLIB2 REQUIRED IMPORTED_TARGET glib-2.0 gobject-2.0)

# Generate deterministic ONNX test models at configure time
set(FRAMEDAG_TEST_MODELS_DIR "${CMAKE_CURRENT_BINARY_DIR}/models")
execute_process(
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_test_onnx.py" "${FRAMEDAG_TEST_MODELS_DIR}"
  RESULT_VARIABLE _gen_res
)
if(NOT _gen_res EQUAL 0)
  message(FATAL_ERROR "Failed to generate ONNX test models")
endif()

# Shared helper for test executables: wires shared test headers/dependencies,
# ORT BUILD_RPATH and CTest timeout/labels in one place.
function(framedag_add_test target source test_name)
  cmake_parse_arguments(ARG "" "TIMEOUT;LABELS" "LIBRARIES;DEFINITIONS" ${ARGN})
  if(NOT ARG_TIMEOUT)
    set(ARG_TIMEOUT 180)
  endif()

  add_executable(${target} ${source})
  target_include_directories(${target} PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/libs/framedag_sdk"
    "${FRAMEDAG_ORT_DIR}/include"
    ${OpenCV_INCLUDE_DIRS}
  )
  target_link_directories(${target} PRIVATE "${FRAMEDAG_ORT_DIR}/lib")
  target_link_libraries(${target} PRIVATE
    ${ARG_LIBRARIES}
    ${OpenCV_LIBS}
    nlohmann_json::nlohmann_json
    Threads::Threads
    GTest::gtest_main
  )
  if(ARG_DEFINITIONS)
    target_compile_definitions(${target} PRIVATE ${ARG_DEFINITIONS})
  endif()
  set_target_properties(${target} PROPERTIES
    BUILD_RPATH "${FRAMEDAG_ORT_DIR}/lib"
  )
  add_test(NAME ${test_name} COMMAND ${target})
  set_tests_properties(${test_name} PROPERTIES
    TIMEOUT ${ARG_TIMEOUT}
    LABELS "${ARG_LABELS}"
  )
endfunction()

framedag_add_test(test_framedag_core test_framedag_core.cpp framedag_core_and_auth
  TIMEOUT 120
  LABELS unit
  LIBRARIES
    framedag_core
    framedag_auth
    OpenSSL::SSL
    OpenSSL::Crypto
    Boost::system
)

framedag_add_test(test_engine_and_ort test_engine_and_ort.cpp engine_and_ort
  TIMEOUT 300
  LABELS integration
  LIBRARIES
    framedag_engine_lib
    framedag_ort
    onnxruntime
    PkgConfig::GRPC
  DEFINITIONS
    FRAMEDAG_PLUGINS_DIR="${CMAKE_BINARY_DIR}/plugins"
    FRAMEDAG_TEST_MODELS_DIR="${FRAMEDAG_TEST_MODELS_DIR}"
    FRAMEDAG_SANDBOX_DIR="${CMAKE_SOURCE_DIR}/python_sandbox"
)

framedag_add_test(test_image_graph test_image_graph.cpp image_graph
  TIMEOUT 180
  LABELS integration
  LIBRARIES
    framedag_engine_lib
    PkgConfig::GRPC
  DEFINITIONS
    FRAMEDAG_PLUGINS_DIR="${CMAKE_BINARY_DIR}/plugins"
    FRAMEDAG_TEST_MODELS_DIR="${FRAMEDAG_TEST_MODELS_DIR}"
    FRAMEDAG_SANDBOX_DIR="${CMAKE_SOURCE_DIR}/python_sandbox"
)

framedag_add_test(test_python_sandbox test_python_sandbox.cpp python_shm_sandbox
  TIMEOUT 180
  LABELS integration
  LIBRARIES
    framedag_core
  DEFINITIONS
    FRAMEDAG_PLUGINS_DIR="${CMAKE_BINARY_DIR}/plugins"
    FRAMEDAG_SANDBOX_DIR="${CMAKE_SOURCE_DIR}/python_sandbox"
)

framedag_add_test(test_media_stream_hub test_media_stream_hub.cpp media_stream_hub_and_ffmpeg
  TIMEOUT 180
  LABELS integration
  LIBRARIES
    framedag_engine_lib
    PkgConfig::FFMPEG
)

framedag_add_test(test_whep_native test_whep_native.cpp whep_native_client
  TIMEOUT 180
  LABELS integration
  LIBRARIES
    framedag_engine_lib
    OpenSSL::SSL
    OpenSSL::Crypto
    PkgConfig::FFMPEG
    PkgConfig::NICE
    PkgConfig::SRTP2
    PkgConfig::GLIB2
)

framedag_add_test(test_policy_engine test_policy_engine.cpp policy_engine_and_triggers
  TIMEOUT 120
  LABELS unit
  LIBRARIES
    framedag_control_plane_lib
    framedag_engine_lib
)

framedag_add_test(test_device_discovery test_device_discovery.cpp device_discovery_and_vault
  TIMEOUT 180
  LABELS unit
  LIBRARIES
    framedag_engine_lib
    framedag_auth
)

framedag_add_test(test_onvif_and_isapi test_onvif_and_isapi.cpp onvif_and_isapi_clients
  TIMEOUT 120
  LABELS unit
  LIBRARIES
    framedag_engine_lib
)

framedag_add_test(test_gb28181_native test_gb28181_native.cpp gb28181_native_sip_and_ps
  TIMEOUT 180
  LABELS integration
  LIBRARIES
    framedag_control_plane_lib
    framedag_engine_lib
    framedag_auth
    PkgConfig::FFMPEG
)

if(TARGET framedag_torch)
  framedag_add_test(test_libtorch_workflow test_libtorch_workflow.cpp libtorch_workflow
    TIMEOUT 300
    LABELS integration
    LIBRARIES
      framedag_torch
  )
  if(FRAMEDAG_LIBTORCH_DIR)
    set_target_properties(test_libtorch_workflow PROPERTIES
      BUILD_RPATH "${FRAMEDAG_LIBTORCH_DIR}/lib"
    )
  endif()
endif()

if(FRAMEDAG_LIBTORCH_FOUND)
  add_test(
    NAME training_workflow_e2e
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/training_e2e.py" "${CMAKE_BINARY_DIR}" "${CMAKE_SOURCE_DIR}"
  )
  set_tests_properties(training_workflow_e2e PROPERTIES
    TIMEOUT 300
    LABELS integration
    ENVIRONMENT "FRAMEDAG_TRAINER_BIN=${CMAKE_BINARY_DIR}/services/trainer/framedag_trainer"
  )
endif()

framedag_add_test(test_control_plane test_control_plane.cpp control_plane_integration
  TIMEOUT 300
  LABELS integration
  LIBRARIES
    framedag_control_plane_lib
    framedag_engine_lib
    Boost::system
    PkgConfig::GRPC
    SQLite::SQLite3
    OpenSSL::SSL
    OpenSSL::Crypto
  DEFINITIONS
    FRAMEDAG_PLUGINS_DIR="${CMAKE_BINARY_DIR}/plugins"
    FRAMEDAG_TEST_MODELS_DIR="${FRAMEDAG_TEST_MODELS_DIR}"
)

# Optional external algorithm example tests (SAM / VGGT / 4DGS). They require
# model checkpoints, Python ML dependencies and a CUDA GPU, so they are not part
# of the default platform core test suite.
option(FRAMEDAG_ENABLE_FOUNDATION_EXAMPLES_TESTS
       "Build optional SAM/VGGT/4DGS example integration tests" OFF)
if(FRAMEDAG_ENABLE_FOUNDATION_EXAMPLES_TESTS)
  framedag_add_test(test_foundation_models
    "${CMAKE_SOURCE_DIR}/examples/foundation_models/tests/test_foundation_models.cpp"
    foundation_models_example
    TIMEOUT 300
    LABELS examples
    LIBRARIES
      framedag_core
    DEFINITIONS
      FRAMEDAG_PLUGINS_DIR="${CMAKE_BINARY_DIR}/plugins"
      FRAMEDAG_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
  )

  framedag_add_test(test_fourdgs
    "${CMAKE_SOURCE_DIR}/examples/foundation_models/tests/test_fourdgs.cpp"
    four_d_gaussian_splatting_example
    TIMEOUT 300
    LABELS examples
    LIBRARIES
      framedag_core
    DEFINITIONS
      FRAMEDAG_PLUGINS_DIR="${CMAKE_BINARY_DIR}/plugins"
      FRAMEDAG_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
  )
endif()
