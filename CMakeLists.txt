cmake_minimum_required(VERSION 3.25)

project(mym
    VERSION 0.1.0
    DESCRIPTION "RISC-V machine emulator"
    LANGUAGES C CXX)

option(MYM_BUILD_TESTS "Build the mymtest executable" ${PROJECT_IS_TOP_LEVEL})
option(MYM_WARNINGS_AS_ERRORS "Treat warnings in mym's own code as errors" OFF)
option(MYM_SANITIZE "Build with address and undefined-behaviour sanitizers (GCC/Clang)" OFF)
option(MYM_SANITIZE_THREAD "Build with the thread sanitizer (GCC/Clang)" OFF)
option(MYM_ASMJIT_TRIAL "Build the trial of the assembler library (temporary)" OFF)
option(MYM_FUZZ "Build the fuzzing targets (Clang, with MYM_SANITIZE)" OFF)
option(MYM_GUEST_TESTS "Add targets that build and run the guest test programs (Linux)" OFF)

if(PROJECT_IS_TOP_LEVEL)
    # Put the executables and the DLL side by side: Windows has no rpath.
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
endif()

if(MYM_SANITIZE)
    if(MSVC)
        message(FATAL_ERROR "MYM_SANITIZE supports GCC and Clang only")
    endif()
    # Directory-wide, so that googletest is instrumented too.
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

if(MYM_SANITIZE_THREAD)
    if(MSVC OR MYM_SANITIZE)
        message(FATAL_ERROR "MYM_SANITIZE_THREAD supports GCC and Clang only, without MYM_SANITIZE")
    endif()
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endif()

if(MYM_FUZZ)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR NOT MYM_SANITIZE)
        message(FATAL_ERROR "MYM_FUZZ needs Clang and MYM_SANITIZE")
    endif()
    # Everything is instrumented for coverage; only the fuzzing targets link
    # the fuzzer itself.
    add_compile_options(-fsanitize=fuzzer-no-link)
endif()

include(cmake/MymTarget.cmake)

add_subdirectory(src/core)
add_subdirectory(src/capi)
add_subdirectory(src/cli)

if(MYM_BUILD_TESTS)
    add_subdirectory(tests)
    if(MYM_ASMJIT_TRIAL)
        add_subdirectory(tests/asmjit_trial)
    endif()
    if(MYM_FUZZ)
        add_subdirectory(tests/fuzz)
    endif()
    if(MYM_GUEST_TESTS)
        add_subdirectory(tests/guest)
    endif()
endif()
