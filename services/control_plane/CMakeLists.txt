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
  PolicyEngine.cpp
  Gb28181SipServer.cpp
  EventNotifier.cpp
  ControlPlaneServer.cpp
)

target_include_directories(framedag_control_plane_lib
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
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
