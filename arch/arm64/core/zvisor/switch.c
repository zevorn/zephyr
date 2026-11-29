/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/sys/barrier.h>

#include "switch.h"

int arm64_guest_ctx_init(struct arm64_guest_ctx *ctx,
			 const struct arm64_stage2 *stage2,
			 unsigned int lcpu, uint64_t vmpidr,
			 uint64_t entry_gpa)
{
	if (ctx == NULL || stage2 == NULL || !stage2->finished) {
		return -EINVAL;
	}

	if (lcpu >= CONFIG_MP_MAX_NUM_CPUS) {
		return -ERANGE;
	}

	(void)memset(ctx, 0, sizeof(*ctx));
	ctx->stage2 = stage2;
	ctx->vmpidr = vmpidr;
	ctx->lcpu = lcpu;
	ctx->pc = entry_gpa;
	ctx->pstate = SPSR_DAIF_MASK | SPSR_MODE_EL1H;
	ctx->vtimer.cntv_cval = UINT64_MAX;
	ctx->el1.sctlr_el1 = SCTLR_EL1_RES1;

	return 0;
}
