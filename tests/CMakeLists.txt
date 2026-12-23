find_package(GTest REQUIRED)
find_package(Boost REQUIRED COMPONENTS system)
find_package(Threads REQUIRED)
find_package(nlohmann_json 3 REQUIRED)

# Generate deterministic ONNX test models at configure time
set(FRAMEDAG_TEST_MODELS_DIR "${CMAKE_CURRENT_BINARY_DIR}/models")
execute_process(
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_test_onnx.py" "${FRAMEDAG_TEST_MODELS_DIR}"
  RESULT_VARIABLE _gen_res
)
if(NOT _gen_res EQUAL 0)
  message(FATAL_ERROR "Failed to generate ONNX test models")
endif()

add_executable(test_framedag_core test_framedag_core.cpp)
target_link_libraries(test_framedag_core PRIVATE framedag_core framedag_auth GTest::gtest_main)
add_test(NAME framedag_core_and_auth COMMAND test_framedag_core)

add_executable(test_engine_and_ort test_engine_and_ort.cpp)
target_link_libraries(test_engine_and_ort PRIVATE framedag_engine_lib GTest::gtest_main)
target_compile_definitions(test_engine_and_ort PRIVATE
  FRAMEDAG_PLUGINS_DIR="${CMAKE_BINARY_DIR}/plugins"
  FRAMEDAG_TEST_MODELS_DIR="${FRAMEDAG_TEST_MODELS_DIR}"
  FRAMEDAG_SANDBOX_DIR="${CMAKE_SOURCE_DIR}/python_sandbox"
)
set_target_properties(test_engine_and_ort PROPERTIES BUILD_RPATH "${FRAMEDAG_ORT_DIR}/lib")
add_test(NAME engine_and_ort COMMAND test_engine_and_ort)

add_executable(test_python_sandbox test_python_sandbox.cpp)
target_link_libraries(test_python_sandbox PRIVATE framedag_core GTest::gtest_main)
target_compile_definitions(test_python_sandbox PRIVATE
  FRAMEDAG_PLUGINS_DIR="${CMAKE_BINARY_DIR}/plugins"
  FRAMEDAG_SANDBOX_DIR="${CMAKE_SOURCE_DIR}/python_sandbox"
)
add_test(NAME python_shm_sandbox COMMAND test_python_sandbox)

add_executable(test_stream_hub test_stream_hub.cpp)
target_link_libraries(test_stream_hub PRIVATE framedag_engine_lib GTest::gtest_main)
set_target_properties(test_stream_hub PROPERTIES BUILD_RPATH "${FRAMEDAG_ORT_DIR}/lib")
add_test(NAME stream_hub_and_ffmpeg COMMAND test_stream_hub)

add_executable(test_whep_native test_whep_native.cpp)
target_link_libraries(test_whep_native PRIVATE framedag_engine_lib Boost::system GTest::gtest_main)
set_target_properties(test_whep_native PROPERTIES BUILD_RPATH "${FRAMEDAG_ORT_DIR}/lib")
add_test(NAME whep_native_client COMMAND test_whep_native)

add_executable(test_policy_engine test_policy_engine.cpp)
target_link_libraries(test_policy_engine PRIVATE framedag_control_plane_lib framedag_engine_lib GTest::gtest_main)
set_target_properties(test_policy_engine PROPERTIES BUILD_RPATH "${FRAMEDAG_ORT_DIR}/lib")
add_test(NAME policy_engine_and_triggers COMMAND test_policy_engine)

add_executable(test_device_discovery test_device_discovery.cpp)
target_link_libraries(test_device_discovery PRIVATE framedag_engine_lib framedag_auth GTest::gtest_main)
set_target_properties(test_device_discovery PROPERTIES BUILD_RPATH "${FRAMEDAG_ORT_DIR}/lib")
add_test(NAME device_discovery_and_vault COMMAND test_device_discovery)

add_executable(test_onvif_and_isapi test_onvif_and_isapi.cpp)
target_link_libraries(test_onvif_and_isapi PRIVATE framedag_engine_lib Boost::system GTest::gtest_main)
set_target_properties(test_onvif_and_isapi PROPERTIES BUILD_RPATH "${FRAMEDAG_ORT_DIR}/lib")
add_test(NAME onvif_and_isapi_clients COMMAND test_onvif_and_isapi)

add_executable(test_gb28181_native test_gb28181_native.cpp)
target_link_libraries(test_gb28181_native PRIVATE framedag_control_plane_lib framedag_engine_lib GTest::gtest_main)
set_target_properties(test_gb28181_native PROPERTIES BUILD_RPATH "${FRAMEDAG_ORT_DIR}/lib")
add_test(NAME gb28181_native_sip_and_ps COMMAND test_gb28181_native)

add_executable(test_control_plane test_control_plane.cpp)
target_link_libraries(test_control_plane PRIVATE
  framedag_control_plane_lib
  framedag_engine_lib
  Boost::system
  GTest::gtest_main
)
target_compile_definitions(test_control_plane PRIVATE
  FRAMEDAG_PLUGINS_DIR="${CMAKE_BINARY_DIR}/plugins"
  FRAMEDAG_TEST_MODELS_DIR="${FRAMEDAG_TEST_MODELS_DIR}"
)
set_target_properties(test_control_plane PROPERTIES BUILD_RPATH "${FRAMEDAG_ORT_DIR}/lib")
add_test(NAME control_plane_integration COMMAND test_control_plane)

add_executable(test_foundation_models test_foundation_models.cpp)
target_link_libraries(test_foundation_models PRIVATE framedag_core GTest::gtest_main)
target_compile_definitions(test_foundation_models PRIVATE
  FRAMEDAG_PLUGINS_DIR="${CMAKE_BINARY_DIR}/plugins"
)
add_test(NAME foundation_models COMMAND test_foundation_models)
set_tests_properties(foundation_models PROPERTIES TIMEOUT 300)
