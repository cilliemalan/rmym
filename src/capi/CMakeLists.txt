# libmym: the shared library. A thin C interface over mymcore.
add_library(libmym SHARED
    capi.cpp
    "${PROJECT_SOURCE_DIR}/include/mym/mym.h")
add_library(mym::mym ALIAS libmym)

mym_configure_target(libmym)

target_include_directories(libmym PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_compile_definitions(libmym PRIVATE MYM_BUILDING_LIBRARY)
target_link_libraries(libmym PRIVATE mymcore)

# The target is already called "libmym", so drop the platform prefix. This gives
# libmym.so, libmym.dylib and libmym.dll (whose .lib and .pdb then don't clash
# with those of mym.exe).
set_target_properties(libmym PROPERTIES
    PREFIX ""
    IMPORT_PREFIX ""
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR})
