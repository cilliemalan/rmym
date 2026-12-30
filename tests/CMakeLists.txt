include(FetchContent)

set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)

# Uses an installed googletest when there is one, and downloads it otherwise.
FetchContent_Declare(googletest
    URL https://github.com/google/googletest/releases/download/v1.18.0/googletest-1.18.0.tar.gz
    URL_HASH SHA256=6e3191c1455468b3fc35a417fb565c1c5071aee1b7e7f85e30cf48a98d37d8b5
    SYSTEM
    FIND_PACKAGE_ARGS NAMES GTest)
FetchContent_MakeAvailable(googletest)

# The C API is compiled in rather than linked from libmym. Linking both libmym
# and mymcore would put two copies of the core in one process.
add_executable(mymtest
    capi_test.cpp
    container_fixture.hpp
    container_test.cpp
    decode_test.cpp
    device_tree.hpp
    devices_test.cpp
    elf_test.cpp
    extensions_test.cpp
    fdt_test.cpp
    fp_test.cpp
    guest_code.hpp
    harts_test.cpp
    header_c99_test.c
    interpreter_test.cpp
    jit_test.cpp
    machine_test.cpp
    privileged_test.cpp
    protocol_test.cpp
    random_program.hpp
    rvc_test.cpp
    sbi_test.cpp
    snapshot_test.cpp
    temp_file.hpp
    trace_test.cpp
    version_test.cpp
    virtio_test.cpp
    "${PROJECT_SOURCE_DIR}/src/capi/capi.cpp"
    # The control protocol is part of the command-line program, which uses
    # only mym.h. It is compiled in here against the C API above.
    "${PROJECT_SOURCE_DIR}/src/cli/host_stdio.cpp"
    "${PROJECT_SOURCE_DIR}/src/cli/serve.cpp"
    # And so is what a container run is made ready by.
    "${PROJECT_SOURCE_DIR}/src/cli/container_run.cpp"
    "${PROJECT_SOURCE_DIR}/src/cli/host_paths.cpp")

mym_configure_target(mymtest)

set_target_properties(mymtest PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF)
target_include_directories(mymtest PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/src/cli")
target_compile_definitions(mymtest PRIVATE
    MYM_STATIC
    MYM_EXPECTED_VERSION="${PROJECT_VERSION}")
find_package(Threads REQUIRED)
# What reads container images is a library of the command line's own.
target_link_libraries(mymtest PRIVATE mymcore mymcontainer GTest::gtest_main Threads::Threads)

# mymharness: runs guest test programs for the ISA suites and the differential
# tests. Like mymtest it links the core directly.
add_executable(mymharness tools/mymharness.cpp)
mym_configure_target(mymharness)
target_link_libraries(mymharness PRIVATE mymcore)
