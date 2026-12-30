# mymcore: all of the real functionality. Private to this project; anything
# outside it goes through the C API in libmym.
configure_file(version.cpp.in "${CMAKE_CURRENT_BINARY_DIR}/version.cpp" @ONLY)

# Host-specific code sits behind the interfaces in host/, one implementation
# per host (IMP-GEN-002).
if(WIN32)
    set(MYM_HOST_SOURCES host/memory_windows.cpp)
else()
    set(MYM_HOST_SOURCES host/memory_posix.cpp)
endif()

add_library(mymcore STATIC
    bits.hpp
    bus.cpp
    bus.hpp
    crypto.hpp
    decode.cpp
    decode.hpp
    digest.hpp
    devices/clint.cpp
    devices/clint.hpp
    devices/plic.cpp
    devices/plic.hpp
    devices/power.cpp
    devices/power.hpp
    devices/uart.cpp
    devices/uart.hpp
    elf.cpp
    elf.hpp
    encoding.hpp
    error.hpp
    fdt.cpp
    fdt.hpp
    fp.hpp
    hart.cpp
    hart.hpp
    host/atomic.hpp
    host/fma.hpp
    host/memory.cpp
    host/memory.hpp
    host/placement.hpp
    interpreter.cpp
    kernel.cpp
    kernel.hpp
    machine.cpp
    machine.hpp
    mmu.cpp
    platform.hpp
    rvc.cpp
    rvc.hpp
    sbi.cpp
    sbi.hpp
    version.hpp
    ${MYM_HOST_SOURCES}
    "${CMAKE_CURRENT_BINARY_DIR}/version.cpp")

mym_configure_target(mymcore)

target_include_directories(mymcore PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_compile_features(mymcore PUBLIC cxx_std_20)

# Guest floating point runs on the host FPU and reads the host's rounding mode
# and exception flags (ADR-0002), so the compiler must not assume the default
# floating-point environment, fuse operations, or move them across a change of
# rounding mode.
include(CheckCXXCompilerFlag)
if(MSVC)
    target_compile_options(mymcore PRIVATE /fp:strict)
else()
    target_compile_options(mymcore PRIVATE -fno-math-errno -ffp-contract=off)
    # -ffp-model=strict is Clang's; it warns on targets where it has no effect,
    # so it is only used where it is accepted quietly.
    check_cxx_compiler_flag("-Werror -ffp-model=strict" MYM_HAS_FP_MODEL_STRICT)
    if(MYM_HAS_FP_MODEL_STRICT)
        target_compile_options(mymcore PRIVATE -ffp-model=strict)
    else()
        target_compile_options(mymcore PRIVATE -frounding-math)
    endif()
endif()

# It gets linked into a shared library.
set_target_properties(mymcore PROPERTIES POSITION_INDEPENDENT_CODE ON)
