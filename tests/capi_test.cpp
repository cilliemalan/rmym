#include <mym/mym.h>

#include <gtest/gtest.h>

// Defined in header_c99_test.c.
extern "C" mym_status create_and_destroy_from_c(void);

TEST(CApi, VersionMatchesProjectVersion) {
    EXPECT_STREQ(mym_version(), MYM_EXPECTED_VERSION);
}

TEST(CApi, DescribesStatuses) {
    EXPECT_STREQ(mym_status_string(MYM_OK), "ok");
    EXPECT_STREQ(mym_status_string(MYM_ERROR_INVALID_ARGUMENT), "invalid argument");
    EXPECT_STREQ(mym_status_string(MYM_ERROR_OUT_OF_MEMORY), "out of memory");
    EXPECT_STREQ(mym_status_string(MYM_ERROR_INTERNAL), "internal error");
}

TEST(CApi, DescribesUnknownStatus) {
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): deliberate.
    const auto unknown = static_cast<mym_status>(999);
    EXPECT_STREQ(mym_status_string(unknown), "unknown status");
}

TEST(CApi, CreatesAndDestroysMachine) {
    mym_machine* machine = nullptr;
    ASSERT_EQ(mym_machine_create(&machine), MYM_OK);
    EXPECT_NE(machine, nullptr);
    mym_machine_destroy(machine);
}

TEST(CApi, CreateRejectsNullOut) {
    EXPECT_EQ(mym_machine_create(nullptr), MYM_ERROR_INVALID_ARGUMENT);
}

TEST(CApi, DestroyAcceptsNull) {
    mym_machine_destroy(nullptr);
}

TEST(CApi, IsUsableFromC) {
    EXPECT_EQ(create_and_destroy_from_c(), MYM_OK);
}
