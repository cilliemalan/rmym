# mymcontainer: reading a container image and writing its root disk
# (INT-CTR, IMP-CTR-001). It is code of the command line, and depends on
# nothing of the core: `mym` links it, and so do the tests and a fuzzing
# target, which is why it is a library of its own.
#
# It reads gzip and zstd with zlib and zstd (IMP-GEN-004). Only their
# decompressors are built, from their release archives, by rules of ours:
# six files of one and a dozen of the other, with no build system of theirs
# to agree with on three hosts.
include(FetchContent)

FetchContent_Declare(mym_zlib
    URL https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz
    URL_HASH SHA256=9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
    # Not a directory of theirs: only the sources are wanted.
    SOURCE_SUBDIR not-built-by-their-rules)
FetchContent_Declare(mym_zstd
    URL https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz
    URL_HASH SHA256=eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3
    SOURCE_SUBDIR not-built-by-their-rules)
FetchContent_MakeAvailable(mym_zlib mym_zstd)

add_library(mym_inflate STATIC
    "${mym_zlib_SOURCE_DIR}/adler32.c"
    "${mym_zlib_SOURCE_DIR}/crc32.c"
    "${mym_zlib_SOURCE_DIR}/inffast.c"
    "${mym_zlib_SOURCE_DIR}/inflate.c"
    "${mym_zlib_SOURCE_DIR}/inftrees.c"
    "${mym_zlib_SOURCE_DIR}/zutil.c")
target_include_directories(mym_inflate SYSTEM PUBLIC "${mym_zlib_SOURCE_DIR}")

add_library(mym_unzstd STATIC
    "${mym_zstd_SOURCE_DIR}/lib/common/debug.c"
    "${mym_zstd_SOURCE_DIR}/lib/common/entropy_common.c"
    "${mym_zstd_SOURCE_DIR}/lib/common/error_private.c"
    "${mym_zstd_SOURCE_DIR}/lib/common/fse_decompress.c"
    "${mym_zstd_SOURCE_DIR}/lib/common/xxhash.c"
    "${mym_zstd_SOURCE_DIR}/lib/common/zstd_common.c"
    "${mym_zstd_SOURCE_DIR}/lib/decompress/huf_decompress.c"
    "${mym_zstd_SOURCE_DIR}/lib/decompress/zstd_ddict.c"
    "${mym_zstd_SOURCE_DIR}/lib/decompress/zstd_decompress.c"
    "${mym_zstd_SOURCE_DIR}/lib/decompress/zstd_decompress_block.c")
target_include_directories(mym_unzstd SYSTEM PUBLIC "${mym_zstd_SOURCE_DIR}/lib")
# No assembly, which is for one architecture and one assembler, and no
# threads, which a decompressor does not use.
target_compile_definitions(mym_unzstd PRIVATE ZSTD_DISABLE_ASM=1)

# Theirs, not ours: built quietly, and as part of a shared-library-friendly
# whole.
foreach(library mym_inflate mym_unzstd)
    set_target_properties(${library} PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        C_VISIBILITY_PRESET hidden)
    if(MSVC)
        target_compile_options(${library} PRIVATE /w)
    else()
        target_compile_options(${library} PRIVATE -w)
    endif()
endforeach()

add_library(mymcontainer STATIC
    common.hpp
    erofs.cpp
    erofs.hpp
    flatten.cpp
    flatten.hpp
    json.cpp
    json.hpp
    layout.cpp
    layout.hpp
    source.cpp
    source.hpp
    tar.cpp
    tar.hpp
    tree.cpp
    tree.hpp
    "${PROJECT_SOURCE_DIR}/src/common/sha256.cpp"
    "${PROJECT_SOURCE_DIR}/src/common/sha256.hpp")
mym_configure_target(mymcontainer)
target_compile_features(mymcontainer PUBLIC cxx_std_20)
# `common/` for the digest, and this directory's parent for whoever uses it.
target_include_directories(mymcontainer PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
    "${PROJECT_SOURCE_DIR}/src/cli")
target_link_libraries(mymcontainer PRIVATE mym_inflate mym_unzstd)
