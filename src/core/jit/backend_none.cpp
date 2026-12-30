// The backend of a host the JIT has none for: it makes nothing, and no
// machine asks it to (IMP-JIT-012). It is here so that the rest of the JIT,
// which is the same for every host, is built and tested on every host.
#include "core/jit/backend.hpp"

namespace mym::jit {

Features backend_features() {
    return Features{};
}

unsigned backend_host_registers() {
    return 0;
}

bool emit_stubs(Stubs& /*stubs*/) {
    return false;
}

bool emit_region(const Region& /*region*/, u64 /*entry_pc*/, u64 /*page_addend*/,
                 const Runtime& /*runtime*/, Compiled& /*compiled*/) {
    return false;
}

} // namespace mym::jit
