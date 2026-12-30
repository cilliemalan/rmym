// Fuzzes the readers of container images (VER-FUZZ-001, IMP-CTR-002,
// INT-CTR-004): the input is read as JSON, and as a layer, plain or
// compressed, which is applied to a tree and written out as a file system.
// Whatever it is, it is refused with a failure or makes a root disk, and
// nothing else happens.
#include "container/erofs.hpp"
#include "container/json.hpp"
#include "container/source.hpp"
#include "container/tar.hpp"
#include "container/tree.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace {

using namespace mymcli::container;

/// A root disk that is written nowhere: only that every write is inside it.
class NullOutput final : public Output {
public:
    void write(std::uint64_t offset, const std::uint8_t* /*bytes*/, std::size_t count) override {
        if (offset > limit || count > limit - offset) {
            __builtin_trap();
        }
    }
    static constexpr std::uint64_t limit = std::uint64_t{1} << 30;
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    try {
        Json::parse({reinterpret_cast<const char*>(data), size});
    } catch (const Failure&) { // NOLINT(bugprone-empty-catch): refusing is an answer
    }
    try {
        // The same bytes as two layers, the second over the first, so that
        // its whiteouts and its links have something to speak of.
        Tree tree;
        for (std::uint32_t layer = 0; layer < 2; ++layer) {
            const std::unique_ptr<Source> source =
                decompressed(std::make_unique<MemorySource>(std::span(data, size)));
            TarReader tar(*source);
            std::vector<TarEntry> entries;
            TarEntry entry;
            while (tar.next(entry) && entries.size() < 10'000) {
                // A file's size is the archive's word for it; no file here
                // is read, so one of a petabyte is only a number.
                entries.push_back(entry);
            }
            tree.apply(layer, entries);
        }
        NullOutput out;
        write_erofs(*tree.root(), std::array<std::uint8_t, 16>{}, NullOutput::limit, out);
    } catch (const Failure&) { // NOLINT(bugprone-empty-catch): refusing is an answer
    }
    return 0;
}
