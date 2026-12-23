find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
find_package(Boost REQUIRED COMPONENTS system)

add_library(framedag_auth STATIC
  Crypto.cpp
  CredentialVault.cpp
  Jwt.cpp
  JwksClient.cpp
)

target_include_directories(framedag_auth
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(framedag_auth
  PUBLIC
    OpenSSL::SSL
    OpenSSL::Crypto
    nlohmann_json::nlohmann_json
    Boost::system
    Boost::headers
    Threads::Threads
)
