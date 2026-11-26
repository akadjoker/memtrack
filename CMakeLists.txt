cmake_minimum_required(VERSION 3.16)
project(memtrack LANGUAGES CXX)

# memtrack: an allocation tracker that interposes malloc / operator new in the executables you choose and reports, per call site
# and per scope, live bytes, growth between two snapshots, totals and peaks.
#
# Use from another project:
#   set(MEMTRACK ON)                      # or -DMEMTRACK=ON
#   add_subdirectory(path/to/memtrack)
#   target_link_libraries(mylib PUBLIC memtrack::scopes)   # MEMTRACK_SCOPE("name") is live in mylib (a no-op when OFF)
#   memtrack_link(myexe)                                   # myexe gets the tracker (nothing happens when OFF)
#
# Linux, glibc and GCC only (it forwards to __libc_malloc). Cannot be combined with a sanitizer (they interpose malloc too).

option(MEMTRACK "Build with the allocation tracker" OFF)
option(MEMTRACK_BUILD_TESTS "Build memtrack's own tests and example" ${PROJECT_IS_TOP_LEVEL})

add_library(memtrack_scopes INTERFACE)
add_library(memtrack::scopes ALIAS memtrack_scopes)
target_include_directories(memtrack_scopes INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")

if(MEMTRACK)
    if(CMAKE_CXX_FLAGS MATCHES "fsanitize" OR CMAKE_C_FLAGS MATCHES "fsanitize")
        message(FATAL_ERROR "MEMTRACK interposes malloc and cannot be combined with a sanitizer (AddressSanitizer does the same)")
    endif()
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        message(FATAL_ERROR "MEMTRACK needs Linux, glibc and GCC (it forwards to __libc_malloc)")
    endif()
    find_package(Threads REQUIRED)
    # the scopes are live and the frames walkable in every target that links memtrack::scopes
    target_compile_definitions(memtrack_scopes INTERFACE MEMTRACK_ENABLED=1)
    target_compile_options(memtrack_scopes INTERFACE -fno-omit-frame-pointer)
    add_library(memtrack_obj OBJECT src/memtrack.cpp)
    target_include_directories(memtrack_obj PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_compile_options(memtrack_obj PRIVATE -O2 -fno-omit-frame-pointer -fno-optimize-sibling-calls)
    target_compile_features(memtrack_obj PRIVATE cxx_std_17)
    set_target_properties(memtrack_obj PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON)
    function(memtrack_link target)
        target_sources(${target} PRIVATE $<TARGET_OBJECTS:memtrack_obj>)
        target_link_libraries(${target} PRIVATE memtrack::scopes Threads::Threads ${CMAKE_DL_LIBS})
        target_link_options(${target} PRIVATE -rdynamic)
    endfunction()
else()
    function(memtrack_link target)
    endfunction()
endif()

if(MEMTRACK_BUILD_TESTS AND MEMTRACK)
    enable_testing()
    add_executable(memtrack_test tests/test_memtrack.cpp)
    target_compile_options(memtrack_test PRIVATE -fno-builtin)  # the test counts the calls it writes
    memtrack_link(memtrack_test)
    add_test(NAME memtrack_test COMMAND memtrack_test)
    add_executable(memtrack_example examples/grow.cpp)
    memtrack_link(memtrack_example)
endif()

if(MEMTRACK_BUILD_TESTS)
    find_package(Threads REQUIRED)
    add_executable(memtrack_bench_plain bench/bench.cpp)
    target_link_libraries(memtrack_bench_plain PRIVATE Threads::Threads)
    if(MEMTRACK)
        add_executable(memtrack_bench bench/bench.cpp)
        memtrack_link(memtrack_bench)
    endif()
endif()
