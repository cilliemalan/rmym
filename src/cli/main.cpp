#include <mym/mym.h>

#include <cstdio>
#include <string_view>

namespace {

constexpr int exit_ok = 0;
constexpr int exit_failure = 1;
constexpr int exit_usage = 2;

void print_usage(std::FILE* stream) {
    std::fputs("Usage: mym [--help | --version]\n"
               "\n"
               "  --help     Show this help\n"
               "  --version  Show the version\n",
               stream);
}

int run() {
    mym_machine* machine = nullptr;
    const mym_status status = mym_machine_create(&machine);
    if (status != MYM_OK) {
        std::fprintf(stderr, "mym: could not create a machine: %s\n", mym_status_string(status));
        return exit_failure;
    }
    mym_machine_destroy(machine);

    std::puts("mym: emulation is not implemented yet");
    return exit_ok;
}

} // namespace

int main(int argc, char** argv) {
    if (argc <= 1) {
        return run();
    }

    const std::string_view argument = argv[1];
    if (argc == 2 && argument == "--help") {
        print_usage(stdout);
        return exit_ok;
    }
    if (argc == 2 && argument == "--version") {
        std::printf("mym %s\n", mym_version());
        return exit_ok;
    }

    print_usage(stderr);
    return exit_usage;
}
