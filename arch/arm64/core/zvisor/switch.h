/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ARM64 EL1 Guest context world-switch primitives.
 */

#ifndef ZEPHYR_ARCH_ARM64_CORE_ZVISOR_SWITCH_H_
#define ZEPHYR_ARCH_ARM64_CORE_ZVISOR_SWITCH_H_

#include <stdint.h>

#include <zephyr/arch/arm64/zvisor.h>

#include "stage2.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(CONFIG_ARM64_GUEST_CTX)

/** @cond INTERNAL_HIDDEN */

int arm64_guest_ctx_init(struct arm64_guest_ctx *ctx,
			 const struct arm64_stage2 *stage2,
			 unsigned int lcpu, uint64_t vmpidr,
			 uint64_t entry_gpa);

int arm64_guest_enter(struct arm64_guest_ctx *ctx);

/** @endcond */

#endif /* CONFIG_ARM64_GUEST_CTX */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_ARCH_ARM64_CORE_ZVISOR_SWITCH_H_ */
