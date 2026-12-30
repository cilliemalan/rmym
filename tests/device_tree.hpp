#pragma once

// A reader of flattened device trees, for the tests that check what mym
// writes into one.

#include "core/bits.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>

namespace mymtest::fdt {

using mym::u32;
using mym::u8;

inline u32 be32(const std::vector<u8>& blob, std::size_t offset) {
    return (u32{blob.at(offset)} << 24) | (u32{blob.at(offset + 1)} << 16) |
           (u32{blob.at(offset + 2)} << 8) | u32{blob.at(offset + 3)};
}

/// Every property of a flattened device tree, as "/path/to/node:property" to
/// its raw value. Fails the test if the blob is malformed.
inline std::map<std::string, std::string> parse(const std::vector<u8>& blob) {
    std::map<std::string, std::string> properties;
    EXPECT_EQ(be32(blob, 0), 0xd00dfeedu);
    EXPECT_EQ(be32(blob, 4), blob.size());
    EXPECT_EQ(be32(blob, 20), 17u);
    const std::size_t structure = be32(blob, 8);
    const std::size_t strings = be32(blob, 12);
    EXPECT_EQ(structure + be32(blob, 36), strings);
    EXPECT_EQ(strings + be32(blob, 32), blob.size());

    std::vector<std::string> path;
    std::size_t at = structure;
    for (;;) {
        const u32 token = be32(blob, at);
        at += 4;
        if (token == 1) { // begin node
            std::string name;
            while (blob.at(at) != 0) {
                name.push_back(static_cast<char>(blob.at(at++)));
            }
            at = (at + 4) & ~std::size_t{3};
            path.push_back(name);
        } else if (token == 2) { // end node
            EXPECT_FALSE(path.empty());
            path.pop_back();
        } else if (token == 3) { // property
            const std::size_t length = be32(blob, at);
            std::size_t name_at = strings + be32(blob, at + 4);
            at += 8;
            std::string name;
            while (blob.at(name_at) != 0) {
                name.push_back(static_cast<char>(blob.at(name_at++)));
            }
            std::string key;
            for (std::size_t index = 1; index < path.size(); ++index) {
                key += "/";
                key += path[index];
            }
            key += ":";
            key += name;
            properties[key] = std::string(blob.begin() + static_cast<std::ptrdiff_t>(at),
                                          blob.begin() + static_cast<std::ptrdiff_t>(at + length));
            at = (at + length + 3) & ~std::size_t{3};
        } else {
            EXPECT_EQ(token, 9u) << "unknown token";
            break;
        }
    }
    EXPECT_TRUE(path.empty()) << "unbalanced nodes";
    return properties;
}

inline std::string cells(std::initializer_list<u32> values) {
    std::string bytes;
    for (const u32 value : values) {
        for (int shift = 24; shift >= 0; shift -= 8) {
            bytes.push_back(static_cast<char>(static_cast<u8>(value >> shift)));
        }
    }
    return bytes;
}

inline std::string text(const char* string) {
    return std::string(string) + '\0';
}

} // namespace mymtest::fdt
