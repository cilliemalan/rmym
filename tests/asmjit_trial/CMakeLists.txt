# A trial, not part of mym: does a pinned asmjit build and run on every
# supported host under mym's own warning flags, configured the way the JIT
# would use it? It answers that question in CI and is then removed.
#
# asmjit is used as an assembler only: no executable-memory allocator, no
# Builder or Compiler, and no backend but the host's.
include(FetchContent)

set(ASMJIT_STATIC ON CACHE BOOL "" FORCE)
set(ASMJIT_NO_JIT ON CACHE BOOL "" FORCE)
set(ASMJIT_NO_BUILDER ON CACHE BOOL "" FORCE)
set(ASMJIT_NO_COMPILER ON CACHE BOOL "" FORCE)
set(ASMJIT_NO_UJIT ON CACHE BOOL "" FORCE)
set(ASMJIT_NO_FOREIGN ON CACHE BOOL "" FORCE)
set(ASMJIT_NO_INSTALL ON CACHE BOOL "" FORCE)

# asmjit has no releases; a commit is the only thing to pin.
FetchContent_Declare(asmjit
    URL https://github.com/asmjit/asmjit/archive/dffe1b42b876b15014b0c4b5fb54b125e331ebdb.tar.gz
    URL_HASH SHA256=6c98c6cebb60df85ab5d99c5b953e9eac6a734d5bb345f4d164d90cf369157fa
    SYSTEM)
FetchContent_MakeAvailable(asmjit)

add_executable(asmjittrial asmjit_trial.cpp)
mym_configure_target(asmjittrial)
target_link_libraries(asmjittrial PRIVATE asmjit::asmjit)
