find_package(Boost REQUIRED COMPONENTS system)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(nlohmann_json 3 REQUIRED)

pkg_check_modules(GRPC REQUIRED IMPORTED_TARGET grpc++ protobuf)
pkg_check_modules(SPDLOG REQUIRED IMPORTED_TARGET spdlog)

add_library(framedag_control_plane_lib STATIC
  ControlPlaneConfig.cpp
  MetadataStore.cpp
  store/MetadataStoreAuth.cpp
  store/MetadataStoreModelsAndPacks.cpp
  store/MetadataStoreTraining.cpp
  store/MetadataStorePipelines.cpp
  store/MetadataStoreEvents.cpp
  store/MetadataStoreStreams.cpp
  store/MetadataStoreMedia.cpp
  store/MetadataStoreDevices.cpp
  PolicyEngine.cpp
  Gb28181SipServer.cpp
  EventNotifier.cpp
  ControlPlaneServer.cpp
  server/ControlPlaneHelpers.cpp
  server/ControlPlaneDagRouting.cpp
  server/ControlPlanePackRuntime.cpp
  server/ControlPlaneFramedagBridge.cpp
  server/ControlPlaneGrpcAndWs.cpp
  server/RoutesAuthAndSettings.cpp
  server/RoutesPacksAndModels.cpp
  server/RoutesPipelinesAndDeployments.cpp
  server/RoutesDatasets.cpp
  server/RoutesTrainingAndEval.cpp
  server/RoutesEventsAndHardExamples.cpp
  server/RoutesStreamsAndPolicies.cpp
  server/RoutesMediaAssets.cpp
  server/RoutesDevices.cpp
)

target_include_directories(framedag_control_plane_lib
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/store"
    "${CMAKE_CURRENT_SOURCE_DIR}/server"
    ${Boost_INCLUDE_DIRS}
    ${SQLite3_INCLUDE_DIRS}
)

target_link_libraries(framedag_control_plane_lib
  PUBLIC
    framedag_auth
    framedag_core
    framedag_protos
    Boost::system
    OpenSSL::SSL
    OpenSSL::Crypto
    SQLite::SQLite3
    ZLIB::ZLIB
    nlohmann_json::nlohmann_json
    PkgConfig::GRPC
    PkgConfig::SPDLOG
    Threads::Threads
)

add_executable(framedag_control_plane main.cpp)
target_link_libraries(framedag_control_plane PRIVATE framedag_control_plane_lib)
