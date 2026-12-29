# mym: the command-line program. Uses only the public C API.
add_executable(mym main.cpp)

mym_configure_target(mym)

target_link_libraries(mym PRIVATE mym::mym)
