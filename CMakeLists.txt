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
    add_executable(xitdb-test test.cpp)
    target_link_libraries(xitdb-test PRIVATE xitdb)
    add_test(NAME xitdb-test COMMAND xitdb-test)

    # examples/NAME.cpp. ctest runs them too, to catch breakage.
    foreach(example ledger)
        add_executable(${example} examples/${example}.cpp)
        target_link_libraries(${example} PRIVATE xitdb)
        add_test(NAME example-${example} COMMAND ${example})
    endforeach()
endif()
