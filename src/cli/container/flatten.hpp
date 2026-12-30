#pragma once

// Turning a container image into a root disk (INT-CTR-003, ADR-0012): the
// image's layers applied in order, as one read-only file system.

#include "common.hpp"
#include "layout.hpp"

namespace mymcli::container {

/// The largest root disk that is made, unless told otherwise: an image that
/// would come to more is refused, so that one cannot fill the host's disk
/// by what it claims to hold.
inline constexpr std::uint64_t default_max_size = std::uint64_t{64} << 30;

/// Writes the root disk of an image to a file of the host, whose path is
/// UTF-8. Nothing else is written anywhere (INT-CTR-004): the layers are
/// read twice, once for what they hold and once for the bytes of the files
/// that are left, which go straight to their places in the disk. The file
/// appears under its name only once it is whole. Throws Failure, and leaves
/// no file, if the image is malformed or the host fails.
void flatten(const Layout& layout, const Image& image, const std::string& out_path,
             std::uint64_t max_size = default_max_size);

} // namespace mymcli::container
