# Builds xitdb with zig, and everything else with your C++ compiler.
#
#   cmake -B build && cmake --build build && ./build/xitdb-example
#
# To use xitdb from another CMake project, add_subdirectory() this
# directory and link against the `xitdb` target.
cmake_minimum_required(VERSION 3.16)
project(xitdbcpp LANGUAGES CXX)

find_program(ZIG zig REQUIRED)

set(XITDB_ZIG_ARGS)
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    list(APPEND XITDB_ZIG_ARGS -Doptimize=Debug)
else()
    list(APPEND XITDB_ZIG_ARGS -Doptimize=ReleaseFast)
endif()

if(APPLE)
    # zig targets the exact OS version of the host unless told otherwise,
    # and Apple's linker warns about objects newer than what it's linking
    if(CMAKE_OSX_DEPLOYMENT_TARGET)
        set(XITDB_MACOS_VERSION ${CMAKE_OSX_DEPLOYMENT_TARGET})
    else()
        set(XITDB_MACOS_VERSION 13.0)
    endif()
    if(CMAKE_OSX_ARCHITECTURES)
        list(LENGTH CMAKE_OSX_ARCHITECTURES XITDB_ARCH_COUNT)
        if(NOT XITDB_ARCH_COUNT EQUAL 1)
            message(FATAL_ERROR "xitdb: universal builds aren't supported. Set CMAKE_OSX_ARCHITECTURES to a single architecture.")
        endif()
        set(XITDB_ARCH ${CMAKE_OSX_ARCHITECTURES})
    else()
        set(XITDB_ARCH ${CMAKE_SYSTEM_PROCESSOR})
    endif()
    if(XITDB_ARCH STREQUAL "arm64")
        set(XITDB_ARCH aarch64)
    endif()
    list(APPEND XITDB_ZIG_ARGS -Dtarget=${XITDB_ARCH}-macos.${XITDB_MACOS_VERSION})
endif()

# zig emits a single object file, which is archived here with the same tools
# as the rest of the project (some linkers, such as Apple's, reject the
# archives that zig creates). zig has its own build cache, so running this
# on every build is cheap.
set(XITDB_PREFIX ${CMAKE_CURRENT_BINARY_DIR}/zig-out)
set(XITDB_OBJECT ${XITDB_PREFIX}/lib/xitdb.o)
add_custom_target(xitdb_zig
    COMMAND ${ZIG} build install-obj ${XITDB_ZIG_ARGS} --prefix ${XITDB_PREFIX}
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    BYPRODUCTS ${XITDB_OBJECT}
    COMMENT "Building xitdb with zig"
    VERBATIM)
set_source_files_properties(${XITDB_OBJECT} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)

add_library(xitdb STATIC ${XITDB_OBJECT})
set_target_properties(xitdb PROPERTIES LINKER_LANGUAGE CXX)
target_include_directories(xitdb PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(xitdb PUBLIC cxx_std_17)
add_dependencies(xitdb xitdb_zig)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    add_executable(xitdb-example main.cpp)
    target_link_libraries(xitdb-example PRIVATE xitdb)

    enable_testing()
    # test.cpp covers the low-level bindings, test-api.cpp the high-level API,
    # and test-readme.cpp the examples in README.md and README-LOWLEVEL.md
    find_package(Threads REQUIRED) # test-api.cpp has a test with threads
    foreach(test test test-api test-readme)
        add_executable(xitdb-${test} ${test}.cpp)
        target_link_libraries(xitdb-${test} PRIVATE xitdb Threads::Threads)
        add_test(NAME xitdb-${test} COMMAND xitdb-${test})
    endforeach()

    # runs a program and compares what it prints with a file
    set(XITDB_CHECK_OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/check-output.cmake)
    file(WRITE ${XITDB_CHECK_OUTPUT} [=[
# EMULATOR is the target's CROSSCOMPILING_EMULATOR, if any, joined with "|"
string(REPLACE "|" ";" emulator "${EMULATOR}")
execute_process(COMMAND ${emulator} ${PROGRAM} OUTPUT_VARIABLE actual RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "${PROGRAM} exited with ${result}")
endif()
file(READ ${EXPECTED} expected)
if(NOT actual STREQUAL expected)
    message(FATAL_ERROR "${PROGRAM} printed:\n${actual}\nbut ${EXPECTED} has:\n${expected}")
endif()
]=])

    # examples/NAME.cpp. ctest runs them too, to catch breakage. ledger.cpp
    # (the low-level API) and ledger-api.cpp (the high-level one) are the
    # same program, so both must print examples/ledger.expected.txt.
    foreach(example ledger ledger-api)
        add_executable(${example} examples/${example}.cpp)
        target_link_libraries(${example} PRIVATE xitdb)
        if(example MATCHES "^ledger")
            # a script launches the program, so it is given the emulator
            # that ctest would otherwise have run it with
            set(XITDB_EMULATOR "")
            if(CMAKE_CROSSCOMPILING)
                set(XITDB_EMULATOR "$<JOIN:$<TARGET_PROPERTY:${example},CROSSCOMPILING_EMULATOR>,|>")
            endif()
            add_test(NAME example-${example}
                COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:${example}> "-DEMULATOR=${XITDB_EMULATOR}"
                    -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/examples/ledger.expected.txt -P ${XITDB_CHECK_OUTPUT})
        else()
            add_test(NAME example-${example} COMMAND ${example})
        endif()
    endforeach()
endif()
