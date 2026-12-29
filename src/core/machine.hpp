#pragma once

namespace mym {

/// An emulated RISC-V machine. Stub: it has no state or behaviour yet.
class Machine {
public:
    Machine();

    Machine(const Machine&) = delete;
    Machine& operator=(const Machine&) = delete;
    Machine(Machine&&) = delete;
    Machine& operator=(Machine&&) = delete;
};

} // namespace mym
