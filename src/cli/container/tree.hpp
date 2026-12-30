#pragma once

// The files of a container image as one tree: what its layers come to when
// each is applied over those below it (INT-CTR-003). It holds what a file
// is and where its bytes are to be found again, never the bytes.

#include "common.hpp"
#include "tar.hpp"

#include <map>
#include <memory>

namespace mymcli::container {

struct Node {
    enum class Kind { directory, file, symbolic_link, fifo };

    Kind kind = Kind::directory;
    std::uint32_t mode = 0755;
    std::uint32_t uid = 0;
    std::uint32_t gid = 0;
    std::int64_t mtime = 0;
    std::vector<std::pair<std::string, Bytes>> xattrs;
    /// Of a symbolic link: where it points.
    std::string target;
    /// Of a file: its size, and which entry of which layer holds its bytes.
    std::uint64_t size = 0;
    std::uint32_t layer = 0;
    std::uint64_t entry = 0;
    /// Of a directory: what is in it, by name, in the order of the names'
    /// bytes. A file that has several names is one node under each.
    std::map<std::string, std::shared_ptr<Node>> children;
};

/// Applies layers to a tree, from the lowest up.
class Tree {
public:
    Tree() : root_(std::make_shared<Node>()) {}

    /// Applies one layer: its whiteouts first, which take away what the
    /// layers below left, and then its entries in their order. `entries`
    /// are the layer's, in order; the place of each in that order is how
    /// its bytes are found again. Throws Failure for a name that leaves the
    /// image's root, or a hard link to what is not there (IMP-CTR-002).
    void apply(std::uint32_t layer, const std::vector<TarEntry>& entries);

    const std::shared_ptr<Node>& root() const noexcept { return root_; }

private:
    std::shared_ptr<Node> root_;
};

/// The parts of a name in a layer, as a path inside the image's root:
/// without `.` and empty parts. Throws Failure for `..`, and for a part
/// longer than a file's name can be.
std::vector<std::string> path_parts(const std::string& name);

} // namespace mymcli::container
