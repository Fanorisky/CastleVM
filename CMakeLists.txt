cmake_minimum_required(VERSION 3.20)
project(CastleVM VERSION 0.6.0 LANGUAGES C CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    include(CTest)
    option(CASTLEVM_SANITIZE "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
    if(CASTLEVM_SANITIZE)
        add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address,undefined)
    endif()
endif()

set(CMAKE_CXX_EXTENSIONS OFF)
if(CYGWIN)
    # Strict C++ mode hides POSIX declarations in newlib.
    add_compile_definitions(_GNU_SOURCE)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic -ffp-contract=off)
endif()

if(WIN32)
    set(castle_process src/runtime/process_windows.cpp)
else()
    set(castle_process src/runtime/process_posix.cpp)
endif()
add_library(castle_runtime STATIC
    src/runtime/runtime.cpp src/runtime/heap.cpp src/runtime/application.cpp src/runtime/library.cpp src/runtime/json.cpp src/runtime/regex.cpp src/runtime/plugin.cpp
    ${castle_process} src/runtime/socket.cpp src/runtime/tls.cpp src/runtime/http.cpp src/runtime/network.cpp
    src/runtime/transport.cpp src/runtime/websocket.cpp src/runtime/stream.cpp src/runtime/threads.cpp)
if(EMSCRIPTEN)
    target_sources(castle_runtime PRIVATE src/runtime/browser.cpp)
endif()
include(cmake/Network.cmake)
add_library(CastleVM::castle_runtime ALIAS castle_runtime)
target_compile_features(castle_runtime PUBLIC cxx_std_20)
if(WIN32)
    target_link_libraries(castle_runtime PUBLIC ws2_32 bcrypt crypt32)
elseif(CMAKE_DL_LIBS AND NOT EMSCRIPTEN AND NOT ANDROID)
    target_link_libraries(castle_runtime PUBLIC ${CMAKE_DL_LIBS})
endif()
if(NOT EMSCRIPTEN)
    find_package(Threads REQUIRED)
    target_link_libraries(castle_runtime PUBLIC Threads::Threads)
endif()
target_include_directories(castle_runtime PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

# An embedding project can supply the default platform for its VM and AOT host.
# Standalone builds retain the same bytecode IDs without linking any window system.
if(CASTLEVM_PLATFORM_TARGET)
    if(NOT TARGET "${CASTLEVM_PLATFORM_TARGET}" OR NOT CASTLEVM_PLATFORM_PACKAGE)
        message(FATAL_ERROR "Provide a platform target and its installed CMake package name")
    endif()
    target_link_libraries(castle_runtime PUBLIC "${CASTLEVM_PLATFORM_TARGET}")
else()
    target_sources(castle_runtime PRIVATE src/runtime/no_platform.cpp)
endif()

add_library(castle STATIC
    src/vm/embed.cpp src/vm/program.cpp src/vm/bytecode.cpp src/vm/verify.cpp src/vm/debugger.cpp src/vm/vm.cpp
    src/native/analysis.cpp src/native/arrays.cpp src/native/ranges.cpp
    src/jit/build.cpp src/jit/optimize.cpp src/jit/allocate.cpp src/jit/x64.cpp src/jit/arm64.cpp
    src/jit/engine.cpp src/jit/memory.cpp src/jit/wasm.cpp)
add_library(CastleVM::castle ALIAS castle)
target_link_libraries(castle PUBLIC castle_runtime)
if(EMSCRIPTEN)
    # Compiled programs run as a module of their own, which the table refers to.
    target_link_options(castle PUBLIC -sALLOW_TABLE_GROWTH=1)
endif()
add_executable(castlevm src/cli/castlevm.cpp)
target_compile_definitions(castlevm PRIVATE CASTLEVM_VERSION="${PROJECT_VERSION}")
target_link_libraries(castlevm PRIVATE castle)

set(config_dir "${CMAKE_INSTALL_LIBDIR}/cmake/CastleVM")
configure_package_config_file(cmake/CastleVMConfig.cmake.in CastleVMConfig.cmake
    INSTALL_DESTINATION "${config_dir}")
write_basic_package_version_file(CastleVMConfigVersion.cmake COMPATIBILITY SameMajorVersion)
install(TARGETS castlevm)
install(TARGETS castle castle_runtime EXPORT CastleVMTargets)
install(EXPORT CastleVMTargets NAMESPACE CastleVM:: DESTINATION "${config_dir}")
install(FILES "${PROJECT_BINARY_DIR}/CastleVMConfig.cmake"
              "${PROJECT_BINARY_DIR}/CastleVMConfigVersion.cmake" DESTINATION "${config_dir}")
install(DIRECTORY include/rook DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND BUILD_TESTING)
    add_subdirectory(tests)
endif()

install(FILES cmake/RookPluginConfig.cmake DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/RookPlugin")
install(FILES docs/plugins.md DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/RookPlugin")
