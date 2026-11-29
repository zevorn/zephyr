/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_INTERRUPT_CONTROLLER_INTC_GICV3_VIRT_PRIV_H_
#define ZEPHYR_DRIVERS_INTERRUPT_CONTROLLER_INTC_GICV3_VIRT_PRIV_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>
#include <zephyr/drivers/interrupt_controller/gicv3_virt.h>

#define GICV3_VIRT_PPI_COUNT          32U
#define GICV3_VIRT_DEFAULT_PRIORITY   0xa0U
#define GICV3_VIRT_IDLE_PRIORITY      0xffU
#define GICV3_VIRT_MAX_LRS            16U
#define GICV3_VIRT_MAX_APRS           4U

#define GICV3_VIRT_ICC_SRE_DEFAULT \
	(ICC_SRE_ELx_SRE_BIT | ICC_SRE_ELx_DIB_BIT | ICC_SRE_ELx_DFB_BIT)

struct gicv3_cpuif_state {
	uint64_t icc_sre_el1;
	uint64_t ich_hcr_el2;
	uint64_t ich_vmcr_el2;
	uint64_t ich_ap0r_el2[GICV3_VIRT_MAX_APRS];
	uint64_t ich_ap1r_el2[GICV3_VIRT_MAX_APRS];
	uint64_t ich_lr_el2[GICV3_VIRT_MAX_LRS];
	uint64_t loaded_lr_el2[GICV3_VIRT_MAX_LRS];
	uint32_t level_lrs;
	uint32_t maintenance_irq;
	uint8_t lr_count;
	uint8_t apr_count;
	bool resident;
	uint64_t resident_mpidr;
	uintptr_t host_cookie;
};

struct gicv3_host_state {
	uint64_t icc_sre_el1;
	uint64_t icc_sre_el2;
	uint64_t ich_hcr_el2;
	uint64_t ich_vmcr_el2;
	uint64_t ich_ap0r_el2[GICV3_VIRT_MAX_APRS];
	uint64_t ich_ap1r_el2[GICV3_VIRT_MAX_APRS];
	uint64_t ich_lr_el2[GICV3_VIRT_MAX_LRS];
	uint8_t lr_count;
	uint8_t apr_count;
};

struct gicv3_irq_bank {
	uint32_t enable;
	uint32_t pending;
	uint32_t level;
	uint32_t active;
	uint32_t config[2];
	uint8_t priority[32];
};

struct __may_alias gicv3_cpu_state {
	uint32_t gicr_ctlr;
	uint32_t gicr_waker;
	struct gicv3_irq_bank private;
	uint64_t affinity;
	struct gicv3_cpuif_state cpuif;
};

struct __may_alias gicv3_state {
	uint32_t gicd_ctlr;
	struct gicv3_irq_bank spi;
	uint64_t route[32];
	uint64_t deliverable_irqs;
	struct gicv3_virt_cpu_state *cpus;
	size_t cpu_count;
	int32_t sync_owner;
	struct k_spinlock lock;
};

static inline struct gicv3_state *
gicv3_data(struct gicv3_virt_state *gic)
{
	return (struct gicv3_state *)gic->opaque;
}

static inline struct gicv3_cpu_state *gicv3_cpu_data(const struct gicv3_state *gic,
						  uint32_t cpu)
{
	return (struct gicv3_cpu_state *)gic->cpus[cpu].opaque;
}

static inline struct gicv3_irq_bank *gicv3_irq_bank(struct gicv3_state *gic,
						 uint32_t cpu, uint32_t irq)
{
	return (irq < 32U) ? &gicv3_cpu_data(gic, cpu)->private : &gic->spi;
}

static inline struct gicv3_host_state *
gicv3_cpuif_host_data(struct gicv3_virt_cpuif_host_state *host)
{
	return (struct gicv3_host_state *)host->opaque;
}

static inline const struct gicv3_host_state *
gicv3_cpuif_host_data_const(
	const struct gicv3_virt_cpuif_host_state *host)
{
	return (const struct gicv3_host_state *)host->opaque;
}

static inline uint32_t gicv3_bit32(uint32_t bit)
{
	return UINT32_C(1) << bit;
}

static inline uint32_t gicv3_lr_vintid(uint64_t lr)
{
	uint64_t vintid = FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr);

	return (uint32_t)vintid;
}

static inline bool gicv3_lr_matches_irq(uint64_t lr, uint32_t irq)
{
	return ((lr & ICH_LR_EL2_STATE_MASK) != 0ULL) &&
	       (gicv3_lr_vintid(lr) == irq);
}

bool gicv3_irq_is_active_locked(
	const struct gicv3_state *gic, uint32_t cpu, uint32_t irq);
bool gicv3_any_resident(const struct gicv3_state *gic);
void gicv3_clear_pending_locked(struct gicv3_state *gic, uint32_t cpu, uint32_t irq);
void gicv3_clear_active_locked(struct gicv3_state *gic, uint32_t cpu, uint32_t irq);
int gicv3_cpuif_state_init(struct gicv3_cpuif_state *state,
			   uint32_t maintenance_irq);

#endif /* ZEPHYR_DRIVERS_INTERRUPT_CONTROLLER_INTC_GICV3_VIRT_PRIV_H_ */
