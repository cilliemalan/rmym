#include "core/version.hpp"

#include <gtest/gtest.h>

TEST(Version, MatchesProjectVersion) {
    EXPECT_STREQ(mym::version(), MYM_EXPECTED_VERSION);
}
