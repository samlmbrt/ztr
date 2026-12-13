cmake_minimum_required(VERSION 3.20)
project(ztr LANGUAGES C)

# Tests, -Werror and the developer build types are for working on ztr itself. A
# project that pulls ztr in with add_subdirectory() or FetchContent gets the
# library target and nothing else unless it asks.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(ZTR_IS_TOP_LEVEL ON)
else()
    set(ZTR_IS_TOP_LEVEL OFF)
endif()

option(ZTR_BUILD_TESTS "Build ztr test suite" ${ZTR_IS_TOP_LEVEL})
option(ZTR_BUILD_BENCHMARKS "Build ztr benchmarks" OFF)
option(ZTR_BUILD_FUZZ "Build fuzz harnesses (needs clang)" OFF)
option(ZTR_WERROR "Treat compiler warnings as errors" ${ZTR_IS_TOP_LEVEL})

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(ZTR_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    # No build type means no optimization and live debug asserts: a poor default
    # for a string library.
    message(STATUS "ztr: no CMAKE_BUILD_TYPE given, using Release")
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# --- Sanitizer flags (Sanitize build type) ---
# Must come before add_library(): add_compile_options() only affects targets
# created after it, so the library itself would otherwise be built without
# instrumentation.

if(ZTR_IS_TOP_LEVEL AND CMAKE_BUILD_TYPE STREQUAL "Sanitize")
    add_compile_options(-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
                        -fno-sanitize-recover=undefined)
    add_link_options(-fsanitize=address,undefined)
endif()

# --- Warnings ---

if(MSVC)
    set(ZTR_WARNING_FLAGS /W4)
    if(ZTR_WERROR)
        list(APPEND ZTR_WARNING_FLAGS /WX)
    endif()
else()
    set(ZTR_WARNING_FLAGS -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
    if(ZTR_WERROR)
        list(APPEND ZTR_WARNING_FLAGS -Werror)
    endif()
endif()

# --- Library target ---
# Optimization comes from the build type (or the consumer's flags). Nothing
# machine-specific such as -march=native is added here: the library must run on
# whatever machine the consumer ships to.

add_library(ztr STATIC src/ztr.c)
target_include_directories(ztr PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:include>
)
target_compile_options(ztr PRIVATE ${ZTR_WARNING_FLAGS})

# --- Tests ---

if(ZTR_BUILD_TESTS)
    enable_testing()

    set(ZTR_TEST_SOURCES
        tests/test_main.c
        tests/test_lifecycle.c
        tests/test_accessors.c
        tests/test_comparison.c
        tests/test_search.c
        tests/test_mutation.c
        tests/test_transform.c
        tests/test_split_join.c
        tests/test_utf8.c
        tests/test_interop.c
        tests/test_edge_cases.c
        tests/test_view.c
        tests/test_gaps.c
        tests/test_hardening.c
        tests/test_fastpaths.c
    )

    add_executable(ztr_tests ${ZTR_TEST_SOURCES})
    target_include_directories(ztr_tests PRIVATE tests)
    target_link_libraries(ztr_tests PRIVATE ztr)
    target_compile_options(ztr_tests PRIVATE ${ZTR_WARNING_FLAGS})
    add_test(NAME ztr_tests COMMAND ztr_tests)

    # The same suite against a second build of the library that takes the code
    # paths a normal build on this machine rarely or never does: the search
    # budget is zero, so every multi-byte search falls through to the Two-Way
    # fallback at its first false candidate, and the inline byte probe is off,
    # which is the configuration of big-endian and non-GNU targets.
    add_library(ztr_portable_paths STATIC src/ztr.c)
    target_include_directories(ztr_portable_paths PUBLIC src)
    target_compile_options(ztr_portable_paths PRIVATE ${ZTR_WARNING_FLAGS})
    target_compile_definitions(ztr_portable_paths PRIVATE
        ZTR_P_SEARCH_SLACK=0u ZTR_P_SEARCH_CAP=0u ZTR_P_PROBE_BYTES=0)

    add_executable(ztr_tests_portable_paths ${ZTR_TEST_SOURCES})
    target_include_directories(ztr_tests_portable_paths PRIVATE tests)
    target_link_libraries(ztr_tests_portable_paths PRIVATE ztr_portable_paths)
    target_compile_options(ztr_tests_portable_paths PRIVATE ${ZTR_WARNING_FLAGS})
    add_test(NAME ztr_tests_portable_paths COMMAND ztr_tests_portable_paths)

    # Allocation-failure injection: compiles src/ztr.c into the test's own
    # translation unit with a failing allocator, so it does not link libztr.
    add_executable(ztr_oom_tests tests/test_oom.c)
    target_include_directories(ztr_oom_tests PRIVATE tests src)
    target_compile_options(ztr_oom_tests PRIVATE ${ZTR_WARNING_FLAGS})
    add_test(NAME ztr_oom_tests COMMAND ztr_oom_tests)

    # Debug-assert contract checks, each run in a forked child.
    if(UNIX)
        add_executable(ztr_contract_tests tests/test_contract.c)
        target_link_libraries(ztr_contract_tests PRIVATE ztr)
        target_compile_options(ztr_contract_tests PRIVATE ${ZTR_WARNING_FLAGS})
        add_test(NAME ztr_contract_tests COMMAND ztr_contract_tests)
    endif()
endif()

# --- Benchmarks ---
# The benchmark compiles the library into its own executable, tuned for the
# machine it runs on. The ztr target above is not affected.

if(ZTR_BUILD_BENCHMARKS)
    add_executable(ztr_bench benchmarks/bench_main.c src/ztr.c)
    target_include_directories(ztr_bench PRIVATE src)
    target_compile_definitions(ztr_bench PRIVATE NDEBUG)
    target_compile_options(ztr_bench PRIVATE -O2 -march=native -flto)
    target_link_options(ztr_bench PRIVATE -flto)
endif()

# --- Fuzz ---

if(ZTR_BUILD_FUZZ)
    # Instrument the library as well: without this libFuzzer only sees coverage
    # from the harness file and cannot explore branches inside ztr.c.
    target_compile_options(ztr PRIVATE -fsanitize=fuzzer-no-link)
    add_executable(ztr_fuzz fuzz/fuzz_parse.c)
    target_link_libraries(ztr_fuzz PRIVATE ztr)
    target_compile_options(ztr_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_options(ztr_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)

    # Model-based harness. It links its own build of the library, compiled with
    # the harness allocator (fault injection, leak accounting) and with the
    # integer sanitizer on top: unsigned wrap-around in length arithmetic is
    # reported as an error.
    add_library(ztr_fuzz_ops_lib STATIC src/ztr.c)
    target_include_directories(ztr_fuzz_ops_lib PUBLIC src)
    target_compile_options(ztr_fuzz_ops_lib PRIVATE
        -include ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/fuzz_alloc.h
        -fsanitize=fuzzer-no-link,integer -fno-sanitize-recover=integer)
    add_executable(ztr_fuzz_ops fuzz/fuzz_ops.c)
    target_link_libraries(ztr_fuzz_ops PRIVATE ztr_fuzz_ops_lib)
    target_compile_options(ztr_fuzz_ops PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_options(ztr_fuzz_ops PRIVATE -fsanitize=fuzzer,address,undefined)
endif()
