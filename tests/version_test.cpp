#include "core/version.hpp"

#include <gtest/gtest.h>

#include <string>

TEST(Version, MatchesProjectVersion) {
    EXPECT_STREQ(mym::version(), MYM_EXPECTED_VERSION);
}

// BEH-SBI-002 reports the version as a number.
TEST(Version, NumberMatchesTheString) {
    const mym::u32 number = mym::version_number();
    const std::string text = std::to_string(number >> 16) + "." +
                             std::to_string((number >> 8) & 0xff) + "." +
                             std::to_string(number & 0xff);
    EXPECT_EQ(text, mym::version());
}
