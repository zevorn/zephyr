/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/arm64/vtimer.h>
#include <zephyr/ztest.h>

ZTEST(arm64_vtimer, test_latch_survives_until_guest_acknowledgment)
{
	struct arm64_vtimer_state state;
	uint64_t asserted = BIT(0) | BIT(2);

	arm64_vtimer_reset(&state);
	zassert_false(arm64_vtimer_latch_irq(&state, asserted, true));
	zassert_true(arm64_vtimer_latch_irq(&state, asserted, false));
	zassert_false(arm64_vtimer_latch_irq(&state, asserted, false));
	arm64_vtimer_set_pending(&state);
	zassert_true(arm64_vtimer_pending(&state));
	arm64_vtimer_clear_pending(&state);
	zassert_false(arm64_vtimer_pending(&state));
	zassert_true(arm64_vtimer_latch_irq(&state, asserted, false));
}

ZTEST(arm64_vtimer, test_sync_reports_assert_and_deassert)
{
	struct arm64_vtimer_state state;
	uint64_t asserted = BIT(0) | BIT(2);
	uint64_t masked = BIT(0) | BIT(1) | BIT(2);

	arm64_vtimer_reset(&state);
	/* An active interrupt hides the repeated level assertion. */
	zassert_equal(arm64_vtimer_sync(&state, asserted, true),
		      ARM64_VTIMER_LINE_UNCHANGED);
	zassert_false(arm64_vtimer_pending(&state));

	zassert_equal(arm64_vtimer_sync(&state, asserted, false),
		      ARM64_VTIMER_LINE_ASSERT);
	zassert_true(arm64_vtimer_pending(&state));
	zassert_equal(arm64_vtimer_sync(&state, asserted, false),
		      ARM64_VTIMER_LINE_UNCHANGED);

	/* Disabling the timer before the Guest acknowledges drops the line. */
	zassert_equal(arm64_vtimer_sync(&state, masked, false),
		      ARM64_VTIMER_LINE_DEASSERT);
	zassert_false(arm64_vtimer_pending(&state));
	zassert_equal(arm64_vtimer_sync(&state, masked, false),
		      ARM64_VTIMER_LINE_UNCHANGED);

	/* A wake timer event injected while the condition already dropped. */
	arm64_vtimer_set_pending(&state);
	zassert_equal(arm64_vtimer_sync(&state, asserted, true),
		      ARM64_VTIMER_LINE_UNCHANGED);
	zassert_true(arm64_vtimer_pending(&state));
	zassert_equal(arm64_vtimer_sync(&state, masked, true),
		      ARM64_VTIMER_LINE_DEASSERT);
	zassert_false(arm64_vtimer_pending(&state));
}

ZTEST(arm64_vtimer, test_masked_or_disabled_timer_does_not_assert)
{
	zassert_false(arm64_vtimer_irq_asserted(BIT(2)));
	zassert_false(arm64_vtimer_irq_asserted(BIT(0) | BIT(1) | BIT(2)));
	zassert_true(arm64_vtimer_irq_asserted(BIT(0) | BIT(2)));
}

ZTEST_SUITE(arm64_vtimer, NULL, NULL, NULL, NULL, NULL);
