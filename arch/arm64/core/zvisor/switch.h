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

struct gicv3_virt_state;

/** Virtual GIC CPU interface binding passed to Guest entry. */
struct arm64_guest_gic {
	struct gicv3_virt_state *state;
	uint32_t cpu;
};

/** Virtual GIC state changes reported on Guest exit. */
struct arm64_guest_gic_exit {
	uint32_t cleared_ppis;
	uint64_t released_spis;
};

/**
 * Initialize or reset an AArch64 Guest context.
 *
 * @param ctx Guest context to initialize.
 * @param stage2 Finalized Stage-2 translation context.
 * @param lcpu Logical Host CPU index assigned to run @p ctx.
 * @param vmpidr Virtual MPIDR_EL1 value exposed to the Guest.
 * @param entry_gpa Initial Guest physical entry address.
 *
 * @retval 0 Guest context initialized.
 * @retval -EINVAL A required argument or Stage-2 context is invalid.
 * @retval -ERANGE The assigned logical CPU is outside the valid range.
 */
int arm64_guest_ctx_init(struct arm64_guest_ctx *ctx,
			 const struct arm64_stage2 *stage2,
			 unsigned int lcpu, uint64_t vmpidr,
			 uint64_t entry_gpa);

/**
 * Enter one AArch64 EL1 Guest context until the first hardware exit.
 *
 * The caller must run in thread context on the assigned logical CPU.
 * On success, @p ctx contains the captured Guest register state.
 *
 * Passing NULL for @p gic or a binding with a NULL state enters the Guest
 * without a virtual GIC and traps EL1 ICC system register accesses. When
 * @p gic_exit is non-NULL, it is unconditionally zeroed on entry and populated
 * with cleared PPIs and released SPIs on exit.
 *
 * A trapped GIC system register is emulated before returning. The caller
 * must publish the released GIC CPU interface and then call this function
 * again to resume the Guest context.
 *
 * @param ctx Guest context to enter and update on exit.
 * @param gic Optional virtual GIC CPU interface binding, or NULL.
 * @param gic_exit Optional output for virtual GIC exit notifications, or NULL.
 *
 * @retval 0 A hardware exit was captured.
 * @retval 1 A trapped system register was emulated; re-enter the Guest.
 * @retval -EINVAL The Guest or Stage-2 context is invalid.
 * @retval -ERANGE The assigned logical CPU is outside the valid range, or
 *                 Guest PC cannot advance after an emulated system register.
 * @retval -ENOTSUP The caller is not executing at EL2, GICv3 CPU-interface
 *                  traps are unsupported, or an emulated GIC system register
 *                  has no bound virtual GIC.
 * @retval -EWOULDBLOCK The call was made from interrupt context.
 * @retval -EXDEV The caller is not on the assigned logical CPU.
 * @retval -EAGAIN Another guest holds the virtual GIC synchronization view.
 * @retval -EBUSY The virtual GIC CPU interface is already loaded on another CPU.
 */
int arm64_guest_enter(struct arm64_guest_ctx *ctx,
		      const struct arm64_guest_gic *gic,
		      struct arm64_guest_gic_exit *gic_exit);

/**
 * Emulate a trapped common GICv3 CPU-interface system register access.
 *
 * @param ctx Captured Guest context from the latest exit.
 * @param gic Optional virtual GIC CPU interface binding, or NULL.
 *
 * @retval 0 The exit was not a common GICv3 system register trap.
 * @retval 1 The trapped access was emulated and Guest PC was advanced.
 * @retval -ENOTSUP No virtual GIC is bound.
 * @retval -ERANGE Guest PC cannot advance without overflowing.
 */
int arm64_gic_sysreg_handle(struct arm64_guest_ctx *ctx,
			    const struct arm64_guest_gic *gic);

/** @endcond */

#endif /* CONFIG_ARM64_GUEST_CTX */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_ARCH_ARM64_CORE_ZVISOR_SWITCH_H_ */
