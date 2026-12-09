// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/errno.h>
#include "charon_sddc_record.h"
#include "charon_sddc_delta.h"

static void record_lifetime(struct kunit *test)
{
	struct charon_sddc_pool pool;
	struct charon_sddc_budget budget;
	struct charon_sddc_base *base;
	struct charon_sddc_record *record, *old, *reader;
	struct charon_sddc_slot slot = { .generation = 1, .domain = 9 };
	u8 payload = 1, frame[SDDC_HEADER_SIZE] = {};
	long charge;

	charon_sddc_pool_init(&pool, 4096);
	KUNIT_ASSERT_EQ(test, charon_sddc_budget_init(&budget, 4096), 0);
	KUNIT_ASSERT_EQ(test, charon_sddc_pool_insert(&pool, 9, 1, 0, &payload, 1, &base), 0);
	KUNIT_EXPECT_EQ(test, charon_sddc_record_new(&budget, base, 2, 9, 1, frame, sizeof(frame), &record), -ESTALE);
	KUNIT_ASSERT_EQ(test, charon_sddc_record_new(&budget, base, 1, 9, 1, frame, sizeof(frame), &record), 0);
	charge = atomic_long_read(&budget.bytes);
	KUNIT_EXPECT_GT(test, charge, 0L);
	KUNIT_ASSERT_EQ(test, charon_sddc_slot_publish(&slot, record, &old), 0);
	KUNIT_EXPECT_PTR_EQ(test, old, NULL);
	KUNIT_EXPECT_EQ(test, charon_sddc_slot_publish(&slot, record, &old), -ESTALE);
	reader = charon_sddc_slot_snapshot(&slot);
	KUNIT_EXPECT_PTR_EQ(test, reader, record);
	KUNIT_ASSERT_EQ(test, charon_sddc_slot_invalidate(&slot, 10, &old), 0);
	charon_sddc_record_put(old);
	charon_sddc_record_put(record);
	charon_sddc_base_put(base);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&budget.bytes), charge);
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_close(&pool), -EBUSY);
	charon_sddc_record_put(reader);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&budget.bytes), 0L);
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_close(&pool), 0);
}

static void record_budget(struct kunit *test)
{
	struct charon_sddc_pool pool;
	struct charon_sddc_budget budget;
	struct charon_sddc_base *base;
	struct charon_sddc_record *record;
	u8 p = 1, frame[SDDC_HEADER_SIZE] = {};

	charon_sddc_pool_init(&pool, 4096);
	KUNIT_ASSERT_EQ(test, charon_sddc_budget_init(&budget, 0), 0);
	KUNIT_ASSERT_EQ(test, charon_sddc_pool_insert(&pool, 1, 1, 0, &p, 1, &base), 0);
	KUNIT_EXPECT_EQ(test, charon_sddc_record_new(&budget, base, 1, 1, 1, frame, sizeof(frame), &record), -ENOSPC);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&budget.bytes), 0L);
	charon_sddc_base_put(base);
	KUNIT_EXPECT_EQ(test, charon_sddc_pool_close(&pool), 0);
}

static struct kunit_case record_cases[] = {
	KUNIT_CASE(record_lifetime),
	KUNIT_CASE(record_budget),
	{}
};
static struct kunit_suite record_suite = {
	.name = "charon-sddc-record",
	.test_cases = record_cases,
};
kunit_test_suite(record_suite);
