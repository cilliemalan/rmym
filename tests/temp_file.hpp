#pragma once

// A file of the host for a test to use as a disk file, removed again when
// the test is done.

#include "core/bits.hpp"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

namespace mymtest {

class TempFile {
public:
    explicit TempFile(const std::vector<mym::u8>& contents) {
        static std::atomic<unsigned> count{0};
        // Other processes may be running the same tests.
        std::random_device random;
        path_ = std::filesystem::temp_directory_path() /
                ("mymtest-" + std::to_string(random()) + "-" + std::to_string(count++) + ".disk");
        std::ofstream out(path_, std::ios::binary);
        out.write(reinterpret_cast<const char*>(contents.data()),
                  static_cast<std::streamsize>(contents.size()));
    }
    ~TempFile() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }

    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    TempFile(TempFile&&) = delete;
    TempFile& operator=(TempFile&&) = delete;

    /// The path as UTF-8, which is how a machine is given it.
    std::string path() const {
        const std::u8string utf8 = path_.u8string();
        return {utf8.begin(), utf8.end()};
    }
    const std::filesystem::path& native() const noexcept { return path_; }

    /// What the file holds now.
    std::vector<mym::u8> contents() const {
        std::ifstream in(path_, std::ios::binary);
        const std::vector<char> bytes{std::istreambuf_iterator<char>(in),
                                      std::istreambuf_iterator<char>()};
        return {bytes.begin(), bytes.end()};
    }

private:
    std::filesystem::path path_;
};

} // namespace mymtest
