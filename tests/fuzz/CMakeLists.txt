# Coverage-guided fuzzing targets (VER-FUZZ-001), built with libFuzzer and the
# address and undefined-behaviour sanitizers. Clang only: use the `fuzz`
# preset.
#
#   ./build/fuzz/bin/fuzz_decode -max_total_time=60
#   python3 tests/fuzz/make_seeds.py corpus
#   ./build/fuzz/bin/fuzz_elf -max_total_time=60 corpus/fuzz_elf
#   ./build/fuzz/bin/fuzz_tiers -max_total_time=60
#
# A crash, a hang or a sanitizer report is a failure (BEH-SEC-001,
# BEH-SEC-002), and what caused it becomes a test before it is fixed
# (VER-FUZZ-002).
function(mym_fuzz_target name)
    add_executable(${name} ${ARGN})
    mym_configure_target(${name})
    target_link_libraries(${name} PRIVATE mymcore)
    target_link_options(${name} PRIVATE -fsanitize=fuzzer)
endfunction()

mym_fuzz_target(fuzz_decode fuzz_decode.cpp)
mym_fuzz_target(fuzz_elf fuzz_elf.cpp)
mym_fuzz_target(fuzz_guest fuzz_guest.cpp)
mym_fuzz_target(fuzz_snapshot fuzz_snapshot.cpp)
mym_fuzz_target(fuzz_tiers fuzz_tiers.cpp)
mym_fuzz_target(fuzz_virtio fuzz_virtio.cpp)

# The readers of container images are the command line's, and have no
# machine in them.
mym_fuzz_target(fuzz_container fuzz_container.cpp)
target_link_libraries(fuzz_container PRIVATE mymcontainer)

# The control protocol is part of the command-line program. As in mymtest it
# is compiled in with the C API, against the core.
mym_fuzz_target(fuzz_protocol
    fuzz_protocol.cpp
    "${PROJECT_SOURCE_DIR}/src/capi/capi.cpp"
    "${PROJECT_SOURCE_DIR}/src/cli/host_stdio.cpp"
    "${PROJECT_SOURCE_DIR}/src/cli/serve.cpp")
target_include_directories(fuzz_protocol PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/src/cli")
target_compile_definitions(fuzz_protocol PRIVATE MYM_STATIC)
find_package(Threads REQUIRED)
target_link_libraries(fuzz_protocol PRIVATE Threads::Threads)
