# What turns a container image into a disk: a library of the command line's
# own, with no machine in it.
add_subdirectory(container)

# mym: the command-line program. Of the machine it uses only the public C API.
add_executable(mym
    container_run.cpp
    container_run.hpp
    host_paths.cpp
    host_paths.hpp
    host_stdio.cpp
    host_stdio.hpp
    image.cpp
    image.hpp
    main.cpp
    protocol.hpp
    serve.cpp
    serve.hpp)

mym_configure_target(mym)

find_package(Threads REQUIRED)
target_link_libraries(mym PRIVATE mym::mym mymcontainer Threads::Threads)
