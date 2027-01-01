execute_process(COMMAND "${FAILURE_PROBE}" diagnostics RESULT_VARIABLE status
  OUTPUT_VARIABLE output ERROR_VARIABLE diagnostics)
string(REPLACE "\r\n" "\n" output "${output}")
set(expected "encrypted config allocation failed\nencrypted config allocation failed\nencrypted config decryption failed\nencrypted config decryption failed\nencrypted config decryption failed\n")
if(NOT status STREQUAL "0" OR NOT diagnostics STREQUAL "" OR NOT output STREQUAL expected)
  message(FATAL_ERROR "encrypted config failure probe did not return only the expected diagnostics")
endif()

foreach(mode IN ITEMS encrypt insert duplicate)
  execute_process(COMMAND "${FAILURE_PROBE}" "${mode}" "${JSON_FIXTURE}"
    RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE diagnostics)
  string(STRIP "${output}" output)
  if(NOT status STREQUAL "0" OR NOT diagnostics STREQUAL "" OR
      NOT output MATCHES "^${mode} [1-9][0-9]* [1-9][0-9]* 3$")
    message(FATAL_ERROR "encrypted config persistent OOM probe (${mode}) failed: ${status}")
  endif()
  message(STATUS "persistent OOM (operation, allocation sites, fixed errors, successful controls): ${output}")
endforeach()
