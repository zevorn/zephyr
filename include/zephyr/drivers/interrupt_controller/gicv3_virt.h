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

#define GICV3_VIRT_GICR_FRAME_SIZE 0x00020000U
#define GICV3_VIRT_GICR_SGI_BASE  0x00010000U
#define GICV3_VIRT_IRQ_COUNT      64U

/* The concrete layout remains private to the driver. */
#define GICV3_VIRT_STATE_STORAGE_WORDS      96U
#define GICV3_VIRT_CPU_STORAGE_WORDS        96U
#define GICV3_VIRT_CPUIF_HOST_STORAGE_WORDS 32U

struct gicv3_virt_state {
	uint64_t opaque[GICV3_VIRT_STATE_STORAGE_WORDS];
};

struct gicv3_virt_cpu_state {
	uint64_t opaque[GICV3_VIRT_CPU_STORAGE_WORDS];
};

struct gicv3_virt_cpuif_host_state {
	uint64_t opaque[GICV3_VIRT_CPUIF_HOST_STORAGE_WORDS];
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

int gicv3_virt_cpuif_load(
	struct gicv3_virt_state *gic, uint32_t cpu,
	struct gicv3_virt_cpuif_host_state *host);
int gicv3_virt_cpuif_save(
	struct gicv3_virt_state *gic, uint32_t cpu,
	const struct gicv3_virt_cpuif_host_state *host,
	uint32_t *cleared_ppis);

/**
 * @brief Check whether a vCPU has a virtual interrupt waiting for delivery.
 *
 * The caller uses this before parking a vCPU in a Guest idle state: an
 * interrupt that is already pending in a list register or in the virtual
 * distributor must not be missed while the vCPU sleeps.
 *
 * @note This inspects the software shadow state. A vCPU that is currently
 * resident may have hardware list registers that are newer than the shadow;
 * call gicv3_virt_cpuif_save() before querying such a vCPU.
 *
 * @param gic Virtual GIC instance to inspect.
 * @param cpu vCPU index whose interface and private state are checked.
 *
 * @retval true A deliverable interrupt is pending for @p cpu.
 * @retval false No interrupt is pending, or the vCPU cannot receive one.
 */
bool gicv3_virt_cpu_has_pending(struct gicv3_virt_state *gic, uint32_t cpu);

void gicv3_virt_set_ppi_pending(struct gicv3_virt_state *gic,
				    uint32_t cpu, uint32_t irq);
bool gicv3_virt_irq_is_active(struct gicv3_virt_state *gic,
				  uint32_t cpu, uint32_t irq);
int gicv3_virt_irq_set_level(struct gicv3_virt_state *gic,
			      uint32_t irq, bool asserted);

bool gicv3_virt_gicd_mmio_read(struct gicv3_virt_state *gic,
				  uint32_t offset, size_t size,
				  uint64_t *value);
bool gicv3_virt_gicd_mmio_write(struct gicv3_virt_state *gic,
				   uint32_t offset, size_t size,
				   uint64_t value);
bool gicv3_virt_gicr_mmio_read(struct gicv3_virt_state *gic,
				  uint32_t offset, size_t size,
				  uint64_t *value);
bool gicv3_virt_gicr_mmio_write(struct gicv3_virt_state *gic,
				   uint32_t offset, size_t size,
				   uint64_t value,
				   uint32_t *cleared_ppis);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_GICV3_VIRT_H_ */
