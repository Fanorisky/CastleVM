add_subdirectory(../examples "${PROJECT_BINARY_DIR}/examples")
set(sample "${CMAKE_CURRENT_BINARY_DIR}/hello.rbc")
add_test(NAME assemble COMMAND castle_assemble "${sample}")
set_tests_properties(assemble PROPERTIES FIXTURES_SETUP bytecode)
add_test(NAME execute COMMAND castlevm "${sample}" --limit 100)
add_test(NAME embed_c COMMAND castle_host "${sample}")
set_tests_properties(execute embed_c PROPERTIES
    FIXTURES_REQUIRED bytecode PASS_REGULAR_EXPRESSION "Hello from CastleVM!")
add_test(NAME version COMMAND castlevm --version)
set_tests_properties(version PROPERTIES PASS_REGULAR_EXPRESSION "CastleVM ${PROJECT_VERSION} / RBC 4")
add_test(NAME profile COMMAND castlevm "${sample}" --profile)
set_tests_properties(profile PROPERTIES FIXTURES_REQUIRED bytecode
    PASS_REGULAR_EXPRESSION "Castle profile: 3 instructions")
add_test(NAME cli_limit COMMAND castlevm "${sample}" --limit 2)
set_tests_properties(cli_limit PROPERTIES FIXTURES_REQUIRED bytecode WILL_FAIL TRUE)

add_executable(castle_tests runtime.cpp)
target_link_libraries(castle_tests PRIVATE CastleVM::castle)
foreach(test codec float32 host platform reload copy heap buffers frames)
    add_test(NAME runtime_${test} COMMAND castle_tests ${test})
endforeach()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CASTLEVM_SANITIZE)
    add_test(NAME sdk_distribution COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/distribution.sh"
        "${PROJECT_BINARY_DIR}")
    set_tests_properties(sdk_distribution PROPERTIES TIMEOUT 180)
endif()
