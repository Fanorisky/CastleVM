add_subdirectory(../examples "${PROJECT_BINARY_DIR}/examples")
set(sample "${CMAKE_CURRENT_BINARY_DIR}/hello.rbc")
add_test(NAME assemble COMMAND castle_assemble "${sample}")
set_tests_properties(assemble PROPERTIES FIXTURES_SETUP bytecode)
add_test(NAME execute COMMAND castlevm "${sample}" --limit 100)
add_test(NAME embed_c COMMAND castle_host "${sample}")
set_tests_properties(execute embed_c PROPERTIES
    FIXTURES_REQUIRED bytecode PASS_REGULAR_EXPRESSION "Hello from CastleVM!")
add_test(NAME version COMMAND castlevm --version)
set_tests_properties(version PROPERTIES PASS_REGULAR_EXPRESSION "CastleVM ${PROJECT_VERSION} / RBC 7")
add_test(NAME profile COMMAND castlevm "${sample}" --profile)
set_tests_properties(profile PROPERTIES FIXTURES_REQUIRED bytecode
    PASS_REGULAR_EXPRESSION "Castle profile: 3 instructions")
add_executable(profile_assemble profile_assemble.cpp)
target_link_libraries(profile_assemble PRIVATE CastleVM::castle)
set(gc_sample "${CMAKE_CURRENT_BINARY_DIR}/gcprofile.rbc")
add_test(NAME profile_gc_assemble COMMAND profile_assemble "${gc_sample}")
set_tests_properties(profile_gc_assemble PROPERTIES FIXTURES_SETUP gc_profile)
add_test(NAME profile_gc_cli COMMAND castlevm "${gc_sample}" --profile)
set_tests_properties(profile_gc_cli PROPERTIES FIXTURES_REQUIRED gc_profile
    PASS_REGULAR_EXPRESSION "Castle GC event: heap_before=256 heap_after=1 reclaimed=255 pause_ms=[0-9][0-9.]*")
add_test(NAME profile_gc_quiet COMMAND castlevm "${gc_sample}")
set_tests_properties(profile_gc_quiet PROPERTIES FIXTURES_REQUIRED gc_profile
    FAIL_REGULAR_EXPRESSION "Castle GC event")
add_test(NAME cli_limit COMMAND castlevm "${sample}" --limit 2)
set_tests_properties(cli_limit PROPERTIES FIXTURES_REQUIRED bytecode WILL_FAIL TRUE)

add_executable(castle_tests runtime.cpp)
target_link_libraries(castle_tests PRIVATE CastleVM::castle)
foreach(test codec versions float32 host platform reload copy heap buffers frames gcprofile stdlib network listener handles)
    add_test(NAME runtime_${test} COMMAND castle_tests ${test})
endforeach()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CASTLEVM_SANITIZE)
    add_test(NAME sdk_distribution COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/distribution.sh"
        "${PROJECT_BINARY_DIR}")
    set_tests_properties(sdk_distribution PROPERTIES TIMEOUT 180)
endif()

add_library(plugin_probe MODULE plugin.c)
target_include_directories(plugin_probe PRIVATE ../include)
add_executable(plugin_tests plugins.cpp plugin.c plugin_layout.c)
target_compile_features(plugin_tests PRIVATE c_std_11)
target_link_libraries(plugin_tests PRIVATE CastleVM::castle)
target_compile_definitions(plugin_tests PRIVATE ROOK_PLUGIN_STATIC)
add_test(NAME native_plugins COMMAND plugin_tests $<TARGET_FILE:plugin_probe>
    "${CMAKE_CURRENT_BINARY_DIR}/plugin-host.rbc")
