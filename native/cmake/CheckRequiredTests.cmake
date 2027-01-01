cmake_minimum_required(VERSION 3.24)

if(NOT LAPILLI_TEST_PRESET MATCHES "^(verify|asan-ubsan)$")
  message(FATAL_ERROR "Select the verify or asan-ubsan test preset")
endif()

execute_process(
  COMMAND "${CMAKE_CTEST_COMMAND}" --preset "${LAPILLI_TEST_PRESET}" --show-only=json-v1
  WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/.."
  RESULT_VARIABLE status
  OUTPUT_VARIABLE manifest
)
if(NOT status STREQUAL "0")
  message(FATAL_ERROR "CTest discovery failed for ${LAPILLI_TEST_PRESET}")
endif()

set(required_tests
  lapilli.expected
  lapilli.encrypted_config
  lapilli.encrypted_config_read
  lapilli.encrypted_config_failure
)
string(JSON test_count LENGTH "${manifest}" tests)
set(index 0)
while(index LESS test_count)
  string(JSON name GET "${manifest}" tests "${index}" name)
  if(name IN_LIST required_tests)
    string(JSON property_count LENGTH "${manifest}" tests "${index}" properties)
    set(property 0)
    while(property LESS property_count)
      string(JSON key GET "${manifest}" tests "${index}" properties "${property}" name)
      if(key STREQUAL "DISABLED")
        string(JSON disabled GET "${manifest}" tests "${index}" properties "${property}" value)
        if(disabled)
          message(FATAL_ERROR "Required CTest test is disabled: ${name}")
        endif()
      elseif(key MATCHES "^SKIP_(REGULAR_EXPRESSION|RETURN_CODE)$")
        message(FATAL_ERROR "Required CTest test has a skip condition: ${name}")
      endif()
      math(EXPR property "${property} + 1")
    endwhile()
    list(REMOVE_ITEM required_tests "${name}")
  endif()
  math(EXPR index "${index} + 1")
endwhile()

if(required_tests)
  message(FATAL_ERROR "Required CTest tests are missing from ${LAPILLI_TEST_PRESET}: ${required_tests}")
endif()
