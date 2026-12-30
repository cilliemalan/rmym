# mym: the command-line program. Uses only the public C API.
add_executable(mym
    host_stdio.cpp
    host_stdio.hpp
    main.cpp
    protocol.hpp
    serve.cpp
    serve.hpp)

mym_configure_target(mym)

find_package(Threads REQUIRED)
target_link_libraries(mym PRIVATE mym::mym Threads::Threads)
