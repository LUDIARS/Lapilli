cmake_minimum_required(VERSION 3.24)
project(LapilliEncryptedConfigConsumer LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
add_subdirectory(../.. lapilli)
if(LAPILLI_NATIVE_CRYPTO)
  add_executable(blob_consumer ../fixtures/encrypted_config_emit.cpp)
  target_link_libraries(blob_consumer PRIVATE Lapilli::encrypted_config)
  enable_testing()
  add_test(NAME blob_consumer COMMAND blob_consumer)
  set(LAPILLI_NODE_FOR_INTEROP "" CACHE FILEPATH "Node 22.18+ for encrypted-config interop tests")
  if(LAPILLI_NODE_FOR_INTEROP)
    add_test(NAME blob_consumer_node COMMAND "${LAPILLI_NODE_FOR_INTEROP}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../encrypted_config_node_test.mjs"
      "$<TARGET_FILE:blob_consumer>"
      "${CMAKE_CURRENT_SOURCE_DIR}/../../../packages/encrypted-config/src/crypto.ts"
      "${CMAKE_CURRENT_SOURCE_DIR}/../fixtures/encrypted_config_json_boundary.json")
  endif()
elseif(TARGET Lapilli::encrypted_config OR TARGET Lapilli::crypto)
  message(FATAL_ERROR "crypto targets are present in the OFF configuration")
endif()
