// SPDX-License-Identifier: BSD-3-Clause

#include <core/atomic.h>
#include <core/ktest.h>
#include <core/tunable.h>

static _Atomic(uint16_t) test_ranged = 10;
static _Atomic(int16_t) test_signed_ranged = 0;
static _Atomic(bool) test_hidden;
static _Atomic(uint32_t) test_boot;

TUNABLE("ktest_ranged", &test_ranged, 5, 100, nullptr);
TUNABLE("ktest_signed", &test_signed_ranged, -50, 50, nullptr);
TUNABLE_FLAGS("ktest_hidden", &test_hidden, 0, 1, nullptr, TUNABLE_HIDDEN);
TUNABLE_FLAGS("ktest_boot", &test_boot, 0, UINT32_MAX, nullptr, TUNABLE_BOOT);

KTEST(tunable, ranges) {
    const struct tunable* ranged = tunable_find("ktest_ranged");
    KTEST_ASSERT_NOT_NULL(ranged);
    KTEST_EXPECT_EQ(tunable_set(ranged, 4), EINVAL);
    KTEST_EXPECT_EQ(tunable_set(ranged, 101), EINVAL);
    KTEST_EXPECT_EQ(tunable_set(ranged, 100), 0);
    KTEST_EXPECT_EQ(tunable_get(ranged), (uint64_t)100);

    const struct tunable* signed_ranged = tunable_find("ktest_signed");
    KTEST_ASSERT_NOT_NULL(signed_ranged);
    KTEST_EXPECT_EQ(tunable_set(signed_ranged, (uint64_t)-51), EINVAL);
    KTEST_EXPECT_EQ(tunable_set(signed_ranged, (uint64_t)-50), 0);
    KTEST_EXPECT_EQ((int64_t)tunable_get(signed_ranged), (int64_t)-50);
}

KTEST(tunable, boot_cmdline) {
    KTEST_EXPECT_EQ(atomic_load(&test_boot, ATOMIC_RELAXED), 0x1234);
}

KTEST(tunable, set_string) {
    KTEST_EXPECT_EQ(tunable_set_string("ktest_ranged", "0x20"), 0);
    KTEST_EXPECT_EQ(atomic_load(&test_ranged, ATOMIC_RELAXED), 0x20);
    KTEST_EXPECT_EQ(tunable_set_string("ktest_ranged", "1'0"), 0);
    KTEST_EXPECT_EQ(atomic_load(&test_ranged, ATOMIC_RELAXED), 10);
    KTEST_EXPECT_EQ(tunable_set_string("ktest_ranged", "-7"), EINVAL);
    KTEST_EXPECT_EQ(tunable_set_string("ktest_ranged", "12abc"), EINVAL);
    KTEST_EXPECT_EQ(tunable_set_string("ktest_ranged", ""), EINVAL);
    KTEST_EXPECT_EQ(tunable_set_string("ktest_signed", "-0x10"), 0);
    KTEST_EXPECT_EQ(atomic_load(&test_signed_ranged, ATOMIC_RELAXED), -16);
    KTEST_EXPECT_EQ(tunable_set_string("ktest_hidden", "yes"), 0);
    KTEST_EXPECT_TRUE(atomic_load(&test_hidden, ATOMIC_RELAXED));
    KTEST_EXPECT_EQ(tunable_set_string("ktest_hidden", "maybe"), EINVAL);
    KTEST_EXPECT_EQ(tunable_set_string("ktest_missing", "1"), ENOENT);
}
