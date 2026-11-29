/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ARM64 Stage-2 translation primitives.
 */

#ifndef ZEPHYR_ARCH_ARM64_CORE_ZVISOR_STAGE2_H_
#define ZEPHYR_ARCH_ARM64_CORE_ZVISOR_STAGE2_H_

#include <stdint.h>

#include <zephyr/arch/arm64/zvisor.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(CONFIG_ARM64_STAGE2)

/** @cond INTERNAL_HIDDEN */

/**
 * Begin construction of a static Stage-2 context.
 *
 * @retval 0 Context initialized.
 * @retval -EINVAL Invalid argument or VMID zero.
 * @retval -EALREADY Context has not been cleared.
 * @retval -ERANGE VMID exceeds implemented width.
 * @retval -ENOSPC Static table storage is unavailable.
 */
int arm64_stage2_begin(struct arm64_stage2 *stage2, uint16_t vmid);

/**
 * Finish a Stage-2 context and make its table contents visible to EL2.
 *
 * @retval 0 Context finalized.
 * @retval -EINVAL Context is not ready to finish.
 * @retval -ENOTSUP Caller is not executing at EL2.
 */
int arm64_stage2_finish(struct arm64_stage2 *stage2);

/**
 * Clear a Stage-2 context and invalidate its finished translation state.
 */
void arm64_stage2_clear(struct arm64_stage2 *stage2);

/** Return the VMID width implemented by the current PE. */
uint8_t arm64_vmid_bits(void);

/**
 * Return the finalized translation-control register values for a context.
 *
 * The ARM64 guest entry primitive consumes these values. The query does not
 * activate Stage-2 translation or enter a Guest OS.
 */
int arm64_stage2_context_get(const struct arm64_stage2 *stage2,
			     uint64_t *vtcr, uint64_t *vttbr);

/** @endcond */

#endif /* CONFIG_ARM64_STAGE2 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_ARCH_ARM64_CORE_ZVISOR_STAGE2_H_ */
