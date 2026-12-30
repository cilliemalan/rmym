#include "flatten.hpp"

#include "erofs.hpp"
#include "tar.hpp"
#include "tree.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>

namespace mymcli::container {

namespace {

/// The most entries the layers of an image may have between them. Each
/// costs memory while its layer is applied.
constexpr std::uint64_t max_entries = 16u << 20;

std::filesystem::path host_path(const std::string& path) {
    return std::filesystem::path(std::u8string(path.begin(), path.end()));
}

class FileOutput final : public Output {
public:
    explicit FileOutput(const std::filesystem::path& path)
        : file_(path, std::ios::binary | std::ios::trunc) {
        if (!file_) {
            throw Failure("cannot write the root disk");
        }
    }

    void write(std::uint64_t offset, const std::uint8_t* bytes, std::size_t count) override {
        file_.seekp(static_cast<std::streamoff>(offset));
        file_.write(reinterpret_cast<const char*>(bytes), static_cast<std::streamsize>(count));
        if (!file_) {
            throw Failure("cannot write the root disk");
        }
    }

    void close() {
        file_.close();
        if (!file_) {
            throw Failure("cannot write the root disk");
        }
    }

private:
    std::ofstream file_;
};

/// A layer, decompressed, and checked against its digest as it is read.
std::unique_ptr<Source> open_layer(const Layout& layout, const std::string& hex) {
    return decompressed(verified(layout.open(blob_name(hex)), hex));
}

/// The identifier of the file system: the start of the manifest's digest,
/// so that it is the image's and nothing of the host's (IMP-CTR-003).
std::array<std::uint8_t, 16> identifier(const std::string& hex) {
    std::array<std::uint8_t, 16> out{};
    const auto digit = [](char c) {
        return static_cast<std::uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    };
    for (std::size_t index = 0; index < out.size(); ++index) {
        out[index] =
            static_cast<std::uint8_t>(digit(hex[2 * index]) << 4 | digit(hex[2 * index + 1]));
    }
    return out;
}

} // namespace

void flatten(const Layout& layout, const Image& image, const std::string& out_path,
             std::uint64_t max_size) {
    // Once through every layer for what it holds.
    Tree tree;
    std::uint64_t total = 0;
    for (std::size_t index = 0; index < image.layers.size(); ++index) {
        const std::unique_ptr<Source> source = open_layer(layout, image.layers[index]);
        TarReader tar(*source);
        std::vector<TarEntry> entries;
        TarEntry entry;
        while (tar.next(entry)) {
            if (++total > max_entries) {
                throw Failure("the image has more files than a root disk is made of");
            }
            entries.push_back(std::move(entry));
        }
        source->drain(); // to its end, where its digest is checked
        tree.apply(static_cast<std::uint32_t>(index), entries);
    }

    const std::filesystem::path final_path = host_path(out_path);
    std::filesystem::path partial = final_path;
    partial += ".partial";
    try {
        FileOutput out(partial);
        Plan plan = write_erofs(*tree.root(), identifier(image.manifest_digest), max_size, out);

        // And once more for the bytes of the files that are left, each to
        // its place.
        std::sort(plan.files.begin(), plan.files.end(), [](const Extent& a, const Extent& b) {
            return a.layer != b.layer ? a.layer < b.layer : a.entry < b.entry;
        });
        std::vector<std::uint8_t> buffer(std::size_t{1} << 20);
        std::size_t next = 0;
        for (std::size_t index = 0; index < image.layers.size() && next < plan.files.size();
             ++index) {
            if (plan.files[next].layer != index) {
                continue;
            }
            const std::unique_ptr<Source> source = open_layer(layout, image.layers[index]);
            TarReader tar(*source);
            TarEntry entry;
            for (std::uint64_t number = 0;
                 next < plan.files.size() && plan.files[next].layer == index && tar.next(entry);
                 ++number) {
                const Extent& extent = plan.files[next];
                if (extent.entry != number) {
                    continue;
                }
                if (entry.kind != TarEntry::Kind::file || entry.size != extent.size) {
                    throw Failure("a layer changed while it was being read");
                }
                std::uint64_t offset = extent.offset;
                while (const std::size_t got = tar.read(buffer.data(), buffer.size())) {
                    out.write(offset, buffer.data(), got);
                    offset += got;
                }
                ++next;
            }
        }
        if (next != plan.files.size()) {
            throw Failure("a layer changed while it was being read");
        }
        out.close();
        // The last block of the last file is whole, whatever the file was.
        std::filesystem::resize_file(partial, plan.size);
        std::filesystem::rename(partial, final_path);
    } catch (const std::filesystem::filesystem_error&) {
        std::error_code ignored;
        std::filesystem::remove(partial, ignored);
        throw Failure("cannot write the root disk");
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(partial, ignored);
        throw;
    }
}

} // namespace mymcli::container
