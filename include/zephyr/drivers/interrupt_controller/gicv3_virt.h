/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_GICV3_VIRT_H_
#define ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_GICV3_VIRT_H_

/**
 * @file
 * @brief Internal GICv3 virtualization interface
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

#define GICV3_VIRT_IRQ_COUNT      64U

/* The concrete layout remains private to the driver. */
#define GICV3_VIRT_STATE_STORAGE_WORDS      96U
#define GICV3_VIRT_CPU_STORAGE_WORDS        96U

struct gicv3_virt_state {
	uint64_t opaque[GICV3_VIRT_STATE_STORAGE_WORDS];
};

struct gicv3_virt_cpu_state {
	uint64_t opaque[GICV3_VIRT_CPU_STORAGE_WORDS];
};

/*
 * The caller runs the Guest with HCR_EL2.IMO and HCR_EL2.FMO set, so Guest
 * writes to ICC_SGI0R_EL1, ICC_SGI1R_EL1 and ICC_ASGI1R_EL1 trap to EL2
 * instead of reaching the physical GIC. The caller emulates or rejects
 * them; the virtual CPU interface keeps ICH_HCR_EL2.TC clear.
 *
 * Each affinity uses the MPIDR_EL1 field layout: Aff3 in bits [39:32] and
 * Aff2 to Aff0 in bits [23:0]. Other bits must be zero.
 */
int gicv3_virt_init(struct gicv3_virt_state *gic,
		       struct gicv3_virt_cpu_state *cpus, size_t cpu_count,
		       const uint64_t *affinities, uint32_t maintenance_irq,
		       uint64_t deliverable_irqs);
int gicv3_virt_reset(struct gicv3_virt_state *gic);
int gicv3_virt_cpu_reset(struct gicv3_virt_state *gic, uint32_t cpu);

/** Claim a quiescent MMIO view; retry -EAGAIN after notifying resident CPUs. */
int gicv3_virt_sync_begin(struct gicv3_virt_state *gic, uint32_t cpu);
void gicv3_virt_sync_end(struct gicv3_virt_state *gic, uint32_t cpu);
uint64_t gicv3_virt_send_sgi(struct gicv3_virt_state *gic, uint32_t source,
			       uint64_t value);

void gicv3_virt_set_ppi_pending(struct gicv3_virt_state *gic,
				    uint32_t cpu, uint32_t irq);
bool gicv3_virt_irq_is_active(struct gicv3_virt_state *gic,
				  uint32_t cpu, uint32_t irq);
int gicv3_virt_irq_set_level(struct gicv3_virt_state *gic,
			      uint32_t irq, bool asserted);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_GICV3_VIRT_H_ */
