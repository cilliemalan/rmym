#include "core/machine.hpp"

#include <gtest/gtest.h>

TEST(Machine, CanBeConstructed) {
    EXPECT_NO_THROW({ const mym::Machine machine; });
}
