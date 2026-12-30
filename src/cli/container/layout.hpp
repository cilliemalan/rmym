#pragma once

// An OCI image layout on the host, a directory or a tar archive of one, and
// the container image for this machine in it (INT-CTR-002).

#include "common.hpp"
#include "json.hpp"
#include "source.hpp"

#include <map>
#include <memory>

namespace mymcli::container {

/// The files of an image layout, by their names in it, such as `index.json`
/// and `blobs/sha256/<digest>`. Nothing is fetched from anywhere: what is
/// not in the layout is not there.
class Layout {
public:
    /// Opens a layout at a path, which is UTF-8. Throws Failure if it is
    /// neither a directory nor a tar archive that can be read.
    explicit Layout(const std::string& path);

    bool has(const std::string& name) const;
    /// Throws Failure if there is no such file.
    std::uint64_t size(const std::string& name) const;
    std::unique_ptr<Source> open(const std::string& name) const;
    /// The whole of a small file, such as a manifest. Throws Failure for
    /// one of more than `limit` bytes.
    Bytes read(const std::string& name, std::uint64_t limit) const;

private:
    struct Member {
        std::uint64_t offset = 0;
        std::uint64_t size = 0;
    };

    std::string path_;
    bool archive_ = false;
    /// Of an archive: where each file's bytes are in it.
    std::map<std::string, Member> members_;
};

/// A digest as an image names its parts by: `sha256:` and 64 hexadecimal
/// digits. Returns the digits, or throws Failure for anything else, before
/// any of it is made into the name of a file (IMP-CTR-002).
std::string digest_hex(const std::string& digest);

/// The name in a layout of the blob with that digest.
std::string blob_name(const std::string& hex);

/// A container image: its manifest's digest, which names it, its layers
/// from the lowest up, and its configuration.
struct Image {
    std::string manifest_digest;
    /// The digests of the layers' blobs.
    std::vector<std::string> layers;
    Json config;
};

/// The image for `linux/riscv64` in a layout, found through its index
/// (INT-CTR-002). Every blob read on the way is checked against the digest
/// it was named by. Throws Failure if there is none, or the layout is
/// malformed.
Image find_image(const Layout& layout);

/// A source that checks, when it has been read to its end, that what it
/// gave has the SHA-256 digest it was to have, and throws Failure if not.
std::unique_ptr<Source> verified(std::unique_ptr<Source> raw, const std::string& hex);

} // namespace mymcli::container
