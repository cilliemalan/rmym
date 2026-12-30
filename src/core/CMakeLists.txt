# mymcore: all of the real functionality. Private to this project; anything
# outside it goes through the C API in libmym.
configure_file(version.cpp.in "${CMAKE_CURRENT_BINARY_DIR}/version.cpp" @ONLY)

# Host-specific code sits behind the interfaces in host/, one implementation
# per host (IMP-GEN-002).
if(WIN32)
    set(MYM_HOST_SOURCES
        host/executable_memory_windows.cpp host/file_windows.cpp host/memory_windows.cpp)
else()
    set(MYM_HOST_SOURCES
        host/executable_memory_posix.cpp host/file_posix.cpp host/memory_posix.cpp)
endif()

# The JIT has a backend for x86-64. On any other host the interpreter runs
# everything (IMP-JIT-012), the backend is the one that makes nothing, and
# the assembler library is not needed.
if(MSVC)
    set(mym_host_architecture "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
else()
    set(mym_host_architecture "${CMAKE_SYSTEM_PROCESSOR}")
endif()
if(MYM_JIT AND mym_host_architecture MATCHES "^(x86_64|AMD64|amd64|x64)$")
    set(MYM_JIT_BACKEND jit/backend_x86_64.cpp)
else()
    set(MYM_JIT_BACKEND jit/backend_none.cpp)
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
    devices/disk.cpp
    devices/disk.hpp
    devices/plic.cpp
    devices/plic.hpp
    devices/power.cpp
    devices/power.hpp
    devices/uart.cpp
    devices/uart.hpp
    devices/virtio.cpp
    devices/virtio.hpp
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
    host/executable_memory.hpp
    host/file.hpp
    host/fma.hpp
    host/memory.cpp
    host/memory.hpp
    host/placement.hpp
    interpreter.cpp
    jit/backend.hpp
    jit/frontend.cpp
    jit/ir.hpp
    jit/jit.cpp
    jit/jit.hpp
    jit/optimize.cpp
    ${MYM_JIT_BACKEND}
    kernel.cpp
    kernel.hpp
    machine.cpp
    machine.hpp
    mmu.cpp
    platform.hpp
    rvc.cpp
    rvc.hpp
    tier.cpp
    sbi.cpp
    sbi.hpp
    snapshot.cpp
    snapshot.hpp
    version.hpp
    ${MYM_HOST_SOURCES}
    "${PROJECT_SOURCE_DIR}/src/common/sha256.cpp"
    "${PROJECT_SOURCE_DIR}/src/common/sha256.hpp"
    "${CMAKE_CURRENT_BINARY_DIR}/version.cpp")

mym_configure_target(mymcore)

target_include_directories(mymcore PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_compile_features(mymcore PUBLIC cxx_std_20)

find_package(Threads REQUIRED)
target_link_libraries(mymcore PUBLIC Threads::Threads)

if(MYM_JIT_BACKEND STREQUAL "jit/backend_x86_64.cpp")
    # asmjit, as an assembler only (IMP-GEN-004, ADR-0007): no allocator of
    # executable memory, no Builder or Compiler, and no backend but the
    # host's. It has no releases, so the pin is a commit, fetched by its
    # archive.
    include(FetchContent)
    set(ASMJIT_STATIC ON CACHE BOOL "" FORCE)
    set(ASMJIT_NO_JIT ON CACHE BOOL "" FORCE)
    set(ASMJIT_NO_BUILDER ON CACHE BOOL "" FORCE)
    set(ASMJIT_NO_COMPILER ON CACHE BOOL "" FORCE)
    set(ASMJIT_NO_UJIT ON CACHE BOOL "" FORCE)
    set(ASMJIT_NO_FOREIGN ON CACHE BOOL "" FORCE)
    set(ASMJIT_NO_INSTALL ON CACHE BOOL "" FORCE)
    FetchContent_Declare(asmjit
        URL https://github.com/asmjit/asmjit/archive/dffe1b42b876b15014b0c4b5fb54b125e331ebdb.tar.gz
        URL_HASH SHA256=6c98c6cebb60df85ab5d99c5b953e9eac6a734d5bb345f4d164d90cf369157fa
        SYSTEM)
    FetchContent_MakeAvailable(asmjit)
    set_target_properties(asmjit PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_link_libraries(mymcore PRIVATE asmjit::asmjit)
    # Whoever uses the core can ask whether it has a JIT (has_jit).
    target_compile_definitions(mymcore PUBLIC MYM_JIT)
endif()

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
