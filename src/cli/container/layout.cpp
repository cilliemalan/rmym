#include "layout.hpp"

#include "common/sha256.hpp"
#include "tar.hpp"

#include <algorithm>
#include <filesystem>

namespace mymcli::container {

namespace {

/// The most a manifest, an index or a configuration may be. They are a few
/// kilobytes.
constexpr std::uint64_t max_document = 16u << 20;
/// How deep an index may lead to another.
constexpr unsigned max_index_depth = 4;

std::filesystem::path host_path(const std::string& path) {
    return std::filesystem::path(std::u8string(path.begin(), path.end()));
}

std::string to_hex(const mym::Sha256::Value& value) {
    std::string text;
    for (const std::uint8_t byte : value) {
        text += "0123456789abcdef"[byte >> 4];
        text += "0123456789abcdef"[byte & 15];
    }
    return text;
}

class VerifiedSource final : public Source {
public:
    VerifiedSource(std::unique_ptr<Source> inner, std::string hex)
        : inner_(std::move(inner)), expected_(std::move(hex)) {}

    std::size_t read(std::uint8_t* out, std::size_t capacity) override {
        const std::size_t got = inner_->read(out, capacity);
        if (got != 0) {
            hash_.add(out, got);
        } else if (!checked_) {
            checked_ = true;
            if (to_hex(hash_.finish()) != expected_) {
                throw Failure("a blob of the image is not what its digest says");
            }
        }
        return got;
    }

private:
    std::unique_ptr<Source> inner_;
    std::string expected_;
    mym::Sha256 hash_;
    bool checked_ = false;
};

/// A name in an archive as a name in a layout: without `./` before it.
std::string member_name(std::string name) {
    while (name.rfind("./", 0) == 0) {
        name.erase(0, 2);
    }
    return name;
}

} // namespace

std::unique_ptr<Source> verified(std::unique_ptr<Source> raw, const std::string& hex) {
    return std::make_unique<VerifiedSource>(std::move(raw), hex);
}

std::string digest_hex(const std::string& digest) {
    constexpr std::string_view prefix = "sha256:";
    if (digest.size() != prefix.size() + 64 || digest.compare(0, prefix.size(), prefix) != 0) {
        throw Failure("the image names a blob by a digest that is not SHA-256");
    }
    std::string hex = digest.substr(prefix.size());
    for (const char digit : hex) {
        if (!((digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f'))) {
            throw Failure("the image names a blob by a digest that is not SHA-256");
        }
    }
    return hex;
}

std::string blob_name(const std::string& hex) {
    return "blobs/sha256/" + hex;
}

Layout::Layout(const std::string& path) : path_(path) {
    std::error_code error;
    if (std::filesystem::is_directory(host_path(path), error)) {
        return;
    }
    // An archive: find where each of its files is, once.
    archive_ = true;
    FileSource file(path, 0, file_size(path));
    TarReader tar(file);
    TarEntry entry;
    while (tar.next(entry)) {
        if (entry.kind == TarEntry::Kind::file) {
            members_[member_name(entry.name)] = Member{tar.data_offset(), entry.size};
        }
    }
}

bool Layout::has(const std::string& name) const {
    if (archive_) {
        return members_.contains(name);
    }
    std::error_code error;
    return std::filesystem::is_regular_file(host_path(path_ + "/" + name), error);
}

std::uint64_t Layout::size(const std::string& name) const {
    if (archive_) {
        const auto found = members_.find(name);
        if (found == members_.end()) {
            throw Failure("the image layout has no " + name);
        }
        return found->second.size;
    }
    if (!has(name)) {
        throw Failure("the image layout has no " + name);
    }
    return file_size(path_ + "/" + name);
}

std::unique_ptr<Source> Layout::open(const std::string& name) const {
    const std::uint64_t length = size(name);
    if (archive_) {
        return std::make_unique<FileSource>(path_, members_.at(name).offset, length);
    }
    return std::make_unique<FileSource>(path_ + "/" + name, 0, length);
}

Bytes Layout::read(const std::string& name, std::uint64_t limit) const {
    const std::uint64_t length = size(name);
    if (length > limit) {
        throw Failure(name + " of the image layout is too large");
    }
    Bytes bytes(static_cast<std::size_t>(length));
    open(name)->read_exact(bytes.data(), bytes.size());
    return bytes;
}

namespace {

/// Reads the JSON document a descriptor names, checking it against the
/// descriptor's digest.
Json read_document(const Layout& layout, const std::string& hex) {
    const Bytes bytes = layout.read(blob_name(hex), max_document);
    mym::Sha256 hash;
    hash.add(bytes.data(), bytes.size());
    if (to_hex(hash.finish()) != hex) {
        throw Failure("a blob of the image is not what its digest says");
    }
    return Json::parse({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

bool is_ours(const Json& platform) {
    return platform.text("os") == "linux" && platform.text("architecture") == "riscv64";
}

/// Looks for the image among what an index lists. False if it is not there.
bool search(const Layout& layout, const Json& index, unsigned depth, Image& image) {
    const Json* const manifests = index.find("manifests");
    if (manifests == nullptr || !manifests->is(Json::Kind::array)) {
        throw Failure("an index of the image layout lists no manifests");
    }
    for (const Json& descriptor : manifests->items) {
        // A manifest for another platform is passed over unread. One that
        // does not say is looked into: its configuration says.
        const Json* const platform = descriptor.find("platform");
        if (platform != nullptr && platform->is(Json::Kind::object) && !is_ours(*platform)) {
            continue;
        }
        const std::string hex = digest_hex(descriptor.text("digest"));
        if (!layout.has(blob_name(hex))) {
            continue; // listed, and not in the layout: an image for elsewhere
        }
        const Json document = read_document(layout, hex);
        if (document.find("manifests") != nullptr) {
            if (depth < max_index_depth && search(layout, document, depth + 1, image)) {
                return true;
            }
            continue;
        }
        const Json* const config = document.find("config");
        const Json* const layers = document.find("layers");
        if (config == nullptr || layers == nullptr || !layers->is(Json::Kind::array)) {
            continue; // not an image manifest: an artifact of some other kind
        }
        const std::string config_hex = digest_hex(config->text("digest"));
        if (!layout.has(blob_name(config_hex))) {
            continue;
        }
        Json configuration = read_document(layout, config_hex);
        if (!is_ours(configuration)) {
            continue;
        }
        image.manifest_digest = hex;
        image.config = std::move(configuration);
        for (const Json& layer : layers->items) {
            image.layers.push_back(digest_hex(layer.text("digest")));
        }
        return true;
    }
    return false;
}

} // namespace

Image find_image(const Layout& layout) {
    const Bytes bytes = layout.read("index.json", max_document);
    const Json index = Json::parse({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    Image image;
    if (!search(layout, index, 0, image)) {
        throw Failure("the image layout has no image for linux/riscv64");
    }
    return image;
}

} // namespace mymcli::container
