# mymcore: all of the real functionality. Private to this project; anything
# outside it goes through the C API in libmym.
configure_file(version.cpp.in "${CMAKE_CURRENT_BINARY_DIR}/version.cpp" @ONLY)

add_library(mymcore STATIC
    machine.cpp
    machine.hpp
    version.hpp
    "${CMAKE_CURRENT_BINARY_DIR}/version.cpp")

mym_configure_target(mymcore)

target_include_directories(mymcore PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_compile_features(mymcore PUBLIC cxx_std_20)

# It gets linked into a shared library.
set_target_properties(mymcore PROPERTIES POSITION_INDEPENDENT_CODE ON)
