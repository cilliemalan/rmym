#pragma once

#include "core/bits.hpp"

namespace mym {

/// The project version, e.g. "0.1.0". Set in the top-level CMakeLists.txt.
const char* version() noexcept;

/// The same version as one number: the major version in bits 16 and up, the
/// minor in bits 8 to 15 and the patch in bits 0 to 7.
u32 version_number() noexcept;

} // namespace mym
