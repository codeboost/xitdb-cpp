# snap: directory snapshots with cheap history and fast diffs.
#
# This is built along with xitdbcpp, but it's also a project of its own,
# set up the way yours would be:
#
#   cmake -S examples/snap -B build/snap && cmake --build build/snap
cmake_minimum_required(VERSION 3.16)
project(snap LANGUAGES CXX)

if(NOT TARGET xitdb)
    add_subdirectory(../.. xitdb)
endif()

# everything but main(), so that the tests can link against it.
# xitdb needs C++17. snap asks for C++20 for its calendar and file clock.
# files are hashed on several threads.
find_package(Threads REQUIRED)
add_library(snap-core STATIC src/tree.cpp src/store.cpp src/cli.cpp)
target_include_directories(snap-core PUBLIC src)
target_compile_features(snap-core PUBLIC cxx_std_20)
target_link_libraries(snap-core PUBLIC xitdb Threads::Threads)

add_executable(snap src/main.cpp)
target_link_libraries(snap PRIVATE snap-core)

enable_testing()
add_executable(snap-test test/snap_test.cpp)
target_link_libraries(snap-test PRIVATE snap-core)
add_test(NAME snap-test COMMAND snap-test)
