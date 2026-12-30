# Guest test programs: the upstream riscv-tests ISA suite and mym's own
# programs, run on mym and compared with Spike (pillars 2 and 3 of
# docs/spec/verification.md). Opt-in with -DMYM_GUEST_TESTS=ON, because it
# needs a RISC-V cross compiler and, to write reference logs, Spike.
#
#   mym-guests        builds the guest programs into <build>/guests, and the
#                     benchmark programs into <build>/guests/bench
#   mym-guest-tests   runs them and compares each with its reference log
#   mym-benchmarks    runs the benchmark programs (VER-PERF-001)
#
# Reference logs are written to MYM_GUEST_LOGS by Spike when MYM_SPIKE is set.
# Without Spike they must already be there: that is how hosts that cannot
# build the guests check against identical reference output (VER-CI-002), by
# also pointing MYM_GUESTS at ready-made programs. The state digests that
# hosts are compared by (VER-DET-001) are kept with the logs, and written when
# the logs are.

include(FetchContent)

# VER-SUITE-004: the suite is pinned to a commit. Updating a pin is its own
# change. MYM_SPIKE must be built from the Spike commit in spike.pin.
set(MYM_RISCV_TESTS_COMMIT d11abcf43810c3f3abcb3e033d4b7de165cd07e7)

set(MYM_GUEST_CC "clang" CACHE STRING "Clang used to cross-compile guest programs (with LLD)")
set(MYM_SPIKE "" CACHE FILEPATH "Spike executable; when set, reference logs are written")
set(MYM_GUESTS "${PROJECT_BINARY_DIR}/guests" CACHE PATH "Directory of guest programs")
set(MYM_GUEST_LOGS "${PROJECT_BINARY_DIR}/guest-logs" CACHE PATH "Directory of Spike commit logs")

find_package(Python3 REQUIRED COMPONENTS Interpreter)

if(MYM_GUESTS STREQUAL "${PROJECT_BINARY_DIR}/guests")
    FetchContent_Declare(riscv_tests
        GIT_REPOSITORY https://github.com/riscv-software-src/riscv-tests.git
        GIT_TAG ${MYM_RISCV_TESTS_COMMIT}
        GIT_SUBMODULES env)
    # Sources only: the suite has no CMakeLists.txt, and its own build system
    # is not used.
    FetchContent_MakeAvailable(riscv_tests)

    add_custom_target(mym-guests
        COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/build_riscv_tests.py"
                --riscv-tests "${riscv_tests_SOURCE_DIR}"
                --out "${MYM_GUESTS}"
                --cc "${MYM_GUEST_CC}"
        COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/bench/build_benchmarks.py"
                --out "${MYM_GUESTS}/bench"
                --cc "${MYM_GUEST_CC}"
        COMMENT "Building guest test programs"
        VERBATIM)
else()
    add_custom_target(mym-guests COMMENT "Using guest test programs in ${MYM_GUESTS}")
endif()

set(spike_argument "")
if(MYM_SPIKE)
    set(spike_argument --spike "${MYM_SPIKE}" --write-digests)
endif()

add_custom_target(mym-guest-tests
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/run_guest_tests.py"
            --harness "$<TARGET_FILE:mymharness>"
            --guests "${MYM_GUESTS}"
            --logs "${MYM_GUEST_LOGS}"
            --digests "${MYM_GUEST_LOGS}/digests.txt"
            ${spike_argument}
    DEPENDS mymharness mym-guests
    COMMENT "Running guest test programs"
    USES_TERMINAL
    VERBATIM)

# Meaningful in a release build only. The Linux boot is added by running the
# script by hand with --linux.
add_custom_target(mym-benchmarks
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/bench/run_benchmarks.py"
            --harness "$<TARGET_FILE:mymharness>"
            --programs "${MYM_GUESTS}/bench"
    DEPENDS mymharness mym-guests
    COMMENT "Running the benchmarks"
    USES_TERMINAL
    VERBATIM)
