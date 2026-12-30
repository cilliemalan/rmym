#include "tree.hpp"

namespace mymcli::container {

namespace {

constexpr std::string_view whiteout = ".wh.";
constexpr std::string_view opaque = ".wh..wh..opq";
constexpr std::size_t max_name = 255;

/// The directory a path's parts lead to, or null if they lead to none.
Node* find_directory(Node& root, const std::vector<std::string>& parts, std::size_t count) {
    Node* node = &root;
    for (std::size_t index = 0; index < count; ++index) {
        const auto found = node->children.find(parts[index]);
        if (found == node->children.end() || found->second->kind != Node::Kind::directory) {
            return nullptr;
        }
        node = found->second.get();
    }
    return node;
}

/// The same, making each directory that is not there, and putting one in
/// the place of anything else that is in the way, as a layer's own
/// directory would be.
Node& make_directory(Node& root, const std::vector<std::string>& parts, std::size_t count) {
    Node* node = &root;
    for (std::size_t index = 0; index < count; ++index) {
        std::shared_ptr<Node>& child = node->children[parts[index]];
        if (child == nullptr || child->kind != Node::Kind::directory) {
            child = std::make_shared<Node>();
        }
        node = child.get();
    }
    return *node;
}

} // namespace

std::vector<std::string> path_parts(const std::string& name) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= name.size()) {
        const std::size_t end = std::min(name.find('/', start), name.size());
        const std::string_view part(name.data() + start, end - start);
        if (part == "..") {
            throw Failure("a name in a layer leaves the image's root: " + name);
        }
        if (part.size() > max_name) {
            throw Failure("a name in a layer is longer than a file's name can be");
        }
        if (!part.empty() && part != ".") {
            parts.emplace_back(part);
        }
        start = end + 1;
    }
    return parts;
}

void Tree::apply(std::uint32_t layer, const std::vector<TarEntry>& entries) {
    // The whiteouts first: they speak of the layers below, wherever in
    // this layer they stand, and never of what this layer itself adds.
    for (const TarEntry& entry : entries) {
        const std::vector<std::string> parts = path_parts(entry.name);
        if (parts.empty() || parts.back().compare(0, whiteout.size(), whiteout) != 0) {
            continue;
        }
        Node* const parent = find_directory(*root_, parts, parts.size() - 1);
        if (parent == nullptr) {
            continue;
        }
        if (parts.back() == opaque) {
            parent->children.clear();
        } else {
            parent->children.erase(parts.back().substr(whiteout.size()));
        }
    }

    for (std::size_t index = 0; index < entries.size(); ++index) {
        const TarEntry& entry = entries[index];
        const std::vector<std::string> parts = path_parts(entry.name);
        const auto describe = [&](Node& node) {
            node.mode = entry.mode;
            node.uid = entry.uid;
            node.gid = entry.gid;
            node.mtime = entry.mtime;
            node.xattrs = entry.xattrs;
        };
        if (parts.empty()) {
            // The root itself.
            if (entry.kind == TarEntry::Kind::directory) {
                describe(*root_);
            }
            continue;
        }
        if (parts.back().compare(0, whiteout.size(), whiteout) == 0) {
            continue;
        }
        Node& parent = make_directory(*root_, parts, parts.size() - 1);
        std::shared_ptr<Node>& place = parent.children[parts.back()];
        switch (entry.kind) {
        case TarEntry::Kind::directory:
            // A directory over a directory keeps what is in it.
            if (place == nullptr || place->kind != Node::Kind::directory) {
                place = std::make_shared<Node>();
            }
            describe(*place);
            break;
        case TarEntry::Kind::file:
            place = std::make_shared<Node>();
            place->kind = Node::Kind::file;
            describe(*place);
            place->size = entry.size;
            place->layer = layer;
            place->entry = index;
            break;
        case TarEntry::Kind::symbolic_link:
            place = std::make_shared<Node>();
            place->kind = Node::Kind::symbolic_link;
            describe(*place);
            place->target = entry.link;
            break;
        case TarEntry::Kind::fifo:
            place = std::make_shared<Node>();
            place->kind = Node::Kind::fifo;
            describe(*place);
            break;
        case TarEntry::Kind::hard_link: {
            // Another name for a file that is already there.
            const std::vector<std::string> target = path_parts(entry.link);
            Node* const directory =
                target.empty() ? nullptr : find_directory(*root_, target, target.size() - 1);
            const auto found = directory == nullptr
                                   ? std::map<std::string, std::shared_ptr<Node>>::iterator()
                                   : directory->children.find(target.back());
            if (directory == nullptr || found == directory->children.end() ||
                found->second == nullptr || found->second->kind == Node::Kind::directory) {
                parent.children.erase(parts.back());
                throw Failure("a hard link in a layer is to no file: " + entry.name);
            }
            // Not through `place`: the two may be the same name.
            const std::shared_ptr<Node> same = found->second;
            parent.children[parts.back()] = same;
            break;
        }
        case TarEntry::Kind::character_device:
        case TarEntry::Kind::block_device:
            // INT-CTR-003: left out. Whatever had the name is gone, as the
            // layer meant it to be.
            parent.children.erase(parts.back());
            break;
        }
    }
}

} // namespace mymcli::container
