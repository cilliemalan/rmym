#include "image.hpp"

#include "container/flatten.hpp"
#include "container/layout.hpp"

#include <cstdio>
#include <string>
#include <string_view>

namespace mymcli {

namespace {

constexpr int exit_failure = 125;

int usage() {
    std::fputs("Usage: mym image flatten <layout> -o <file>\n"
               "\n"
               "Writes the root disk of a container image: its layers, applied in order,\n"
               "as one read-only EROFS file system. <layout> is an OCI image layout, a\n"
               "directory or a tar archive of one, holding an image for linux/riscv64.\n",
               stderr);
    return exit_failure;
}

} // namespace

int image_command(int argc, char** argv) {
    if (argc < 1 || std::string_view(argv[0]) != "flatten") {
        return usage();
    }
    std::string layout_path;
    std::string out_path;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument = argv[index];
        if (argument == "-o" && index + 1 < argc) {
            out_path = argv[++index];
        } else if (!argument.empty() && argument[0] != '-' && layout_path.empty()) {
            layout_path = argument;
        } else {
            return usage();
        }
    }
    if (layout_path.empty() || out_path.empty()) {
        return usage();
    }
    try {
        const container::Layout layout(layout_path);
        const container::Image image = container::find_image(layout);
        container::flatten(layout, image, out_path);
    } catch (const container::Failure& failure) {
        std::fprintf(stderr, "mym: %s: %s\n", layout_path.c_str(), failure.what());
        return exit_failure;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "mym: %s: %s\n", layout_path.c_str(), error.what());
        return exit_failure;
    }
    return 0;
}

} // namespace mymcli
