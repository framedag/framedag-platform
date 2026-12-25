find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(Protobuf REQUIRED)

pkg_check_modules(GRPC REQUIRED IMPORTED_TARGET grpc++ protobuf)
find_program(GRPC_CPP_PLUGIN grpc_cpp_plugin REQUIRED)
find_program(PROTOC protoc REQUIRED)

set(PROTO_DIR "${FRAMEDAG_CONTRACTS_ROOT}/proto")
set(PROTO_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}")

set(PROTO_FILES
  framedag_common.proto
  framedag_worker.proto
)

set(GEN_SRCS "")
set(GEN_HDRS "")

foreach(PF ${PROTO_FILES})
  get_filename_component(BASE "${PF}" NAME_WE)
  set(PB_CC "${PROTO_GEN_DIR}/${BASE}.pb.cc")
  set(PB_H "${PROTO_GEN_DIR}/${BASE}.pb.h")
  set(GRPC_CC "${PROTO_GEN_DIR}/${BASE}.grpc.pb.cc")
  set(GRPC_H "${PROTO_GEN_DIR}/${BASE}.grpc.pb.h")

  add_custom_command(
    OUTPUT "${PB_CC}" "${PB_H}" "${GRPC_CC}" "${GRPC_H}"
    COMMAND "${PROTOC}"
      -I "${PROTO_DIR}"
      --cpp_out="${PROTO_GEN_DIR}"
      --grpc_out="${PROTO_GEN_DIR}"
      --plugin=protoc-gen-grpc="${GRPC_CPP_PLUGIN}"
      "${PROTO_DIR}/${PF}"
    DEPENDS "${PROTO_DIR}/${PF}"
    COMMENT "Generating protobuf/gRPC stubs for ${PF}"
  )
  list(APPEND GEN_SRCS "${PB_CC}" "${GRPC_CC}")
  list(APPEND GEN_HDRS "${PB_H}" "${GRPC_H}")
endforeach()

add_library(framedag_protos STATIC ${GEN_SRCS} ${GEN_HDRS})
target_include_directories(framedag_protos PUBLIC "${PROTO_GEN_DIR}")
target_link_libraries(framedag_protos PUBLIC PkgConfig::GRPC Threads::Threads)
