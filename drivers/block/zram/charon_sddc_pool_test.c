// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/errno.h>
#include "charon_sddc_pool.h"

static void pool_lifetime(struct kunit *test)
{
	struct charon_sddc_pool pool;
	struct charon_sddc_base *base, *old, *found[4];
	struct charon_sddc_slot_ref slot = {};
	u8 bytes[] = { 1, 2, 3 };
	unsigned int len;
	u32 crc;
	u64 gen;
	const u8 *p;

	charon_sddc_pool_init(&pool, 4096);
	KUNIT_ASSERT_EQ(test, charon_sddc_pool_insert(&pool, 5, 8, 42, bytes, 3, &base), 0);
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_candidates(&pool, 6, 8, found, 4), 0U);
	KUNIT_ASSERT_EQ(test, charon_sddc_pool_candidates(&pool, 5, 8, found, 4), 1U);
	KUNIT_EXPECT_PTR_EQ(test, found[0], base);
	charon_sddc_base_put(found[0]);
	KUNIT_EXPECT_EQ(test, charon_sddc_slot_replace(&slot, 0, 6, base, &old), -EXDEV);
	KUNIT_ASSERT_EQ(test, charon_sddc_slot_replace(&slot, 0, 5, base, &old), 0);
	KUNIT_EXPECT_PTR_EQ(test, old, NULL);
	KUNIT_EXPECT_EQ(test, charon_sddc_slot_replace(&slot, 0, 5, NULL, &old), -ESTALE);
	charon_sddc_base_put(base);
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_trim(&pool), 0U);
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_close(&pool), -EBUSY);
	p = charon_sddc_base_payload(slot.base, &len, &crc, &gen);
	KUNIT_EXPECT_EQ(test, len, 3U);
	KUNIT_EXPECT_EQ(test, crc, 42U);
	KUNIT_EXPECT_EQ(test, gen, 1ULL);
	KUNIT_EXPECT_EQ(test, p[2], (u8)3);
	KUNIT_ASSERT_EQ(test, charon_sddc_slot_replace(&slot, 1, 5, NULL, &old), 0);
	charon_sddc_base_put(old);
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_close(&pool), 0);
	KUNIT_EXPECT_EQ(test, pool.bytes, (size_t)0);
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_insert(&pool, 5, 8, 42, bytes, 3, &base), -ESHUTDOWN);
}

static void pool_limits(struct kunit *test)
{
	struct charon_sddc_pool pool;
	struct charon_sddc_base *base, *found[4];
	u8 b = 7;
	unsigned int i, n;

	charon_sddc_pool_init(&pool, 0);
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_insert(&pool, 1, 1, 1, &b, 1, &base), -ENOSPC);
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_close(&pool), 0);
	charon_sddc_pool_init(&pool, 1024 * 1024);
	for (i = 0; i < CHARON_SDDC_POOL_MAX; i++) {
		KUNIT_ASSERT_EQ(test, charon_sddc_pool_insert(&pool, 1, 1, 1, &b, 1, &base), 0);
		charon_sddc_base_put(base);
	}
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_insert(&pool, 1, 1, 1, &b, 1, &base), -ENOSPC);
	n = charon_sddc_pool_candidates(&pool, 1, 1, found, ARRAY_SIZE(found));
	KUNIT_ASSERT_EQ(test, n, CHARON_SDDC_CANDIDATES);
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_trim(&pool), CHARON_SDDC_POOL_MAX - n);
	for (i = 0; i < n; i++)
		charon_sddc_base_put(found[i]);
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_close(&pool), 0);
}

static void pool_ranked(struct kunit *test)
{
	struct charon_sddc_pool pool;
	struct charon_sddc_base *exact, *near, *other, *found[4];
	struct charon_sddc_signature a = {}, b = {};
	unsigned int n;
	u8 payload = 7;

	b.blocks[0] = 1;
	charon_sddc_pool_init(&pool, 65536);
	KUNIT_ASSERT_EQ(test, charon_sddc_pool_insert_signed(&pool, 1, 3, 0, &payload, 1, &a, &exact), 0);
	KUNIT_ASSERT_EQ(test, charon_sddc_pool_insert_signed(&pool, 1, 3, 0, &payload, 1, &b, &near), 0);
	KUNIT_ASSERT_EQ(test, charon_sddc_pool_insert_signed(&pool, 2, 3, 0, &payload, 1, &a, &other), 0);
	n = charon_sddc_pool_ranked(&pool, 1, 3, &a, found, 4);
	KUNIT_EXPECT_EQ(test, n, 2U);
	if (n == 2) {
		KUNIT_EXPECT_PTR_EQ(test, found[0], exact);
		KUNIT_EXPECT_PTR_EQ(test, found[1], near);
	}
	while (n)
		charon_sddc_base_put(found[--n]);
	charon_sddc_base_put(exact);
	charon_sddc_base_put(near);
	charon_sddc_base_put(other);
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_close(&pool), 0);
}

static struct kunit_case pool_cases[] = {
	KUNIT_CASE(pool_ranked),
	KUNIT_CASE(pool_lifetime),
	KUNIT_CASE(pool_limits),
	{}
};
static struct kunit_suite pool_suite = {
	.name = "charon-sddc-pool",
	.test_cases = pool_cases,
};
kunit_test_suite(pool_suite);
