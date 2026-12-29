#include "mym/mym.h"

#include "core/machine.hpp"
#include "core/version.hpp"

#include <new>

struct mym_machine {
    mym::Machine machine;
};

namespace {

/// Runs `body`, turning any exception into a status. Every function that can
/// throw must go through this: exceptions may not cross the C boundary.
template <typename Body>
mym_status guarded(Body&& body) noexcept {
    try {
        body();
        return MYM_OK;
    } catch (const std::bad_alloc&) {
        return MYM_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return MYM_ERROR_INTERNAL;
    }
}

} // namespace

const char* mym_version(void) {
    return mym::version();
}

const char* mym_status_string(mym_status status) {
    switch (status) {
    case MYM_OK:
        return "ok";
    case MYM_ERROR_INVALID_ARGUMENT:
        return "invalid argument";
    case MYM_ERROR_OUT_OF_MEMORY:
        return "out of memory";
    case MYM_ERROR_INTERNAL:
        return "internal error";
    case MYM_STATUS_MAX_ENUM:
        break;
    }
    return "unknown status";
}

mym_status mym_machine_create(mym_machine** out) {
    if (out == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    *out = nullptr;
    return guarded([&] { *out = new mym_machine; });
}

void mym_machine_destroy(mym_machine* machine) {
    delete machine;
}
