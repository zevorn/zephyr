/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/irq.h>
#include <zephyr/sys/barrier.h>

#include "intc_gicv3_virt_priv.h"

static uint64_t lr_read(size_t index)
{
	switch (index) {
	case 0U: return read_sysreg(ICH_LR0_EL2);
	case 1U: return read_sysreg(ICH_LR1_EL2);
	case 2U: return read_sysreg(ICH_LR2_EL2);
	case 3U: return read_sysreg(ICH_LR3_EL2);
	case 4U: return read_sysreg(ICH_LR4_EL2);
	case 5U: return read_sysreg(ICH_LR5_EL2);
	case 6U: return read_sysreg(ICH_LR6_EL2);
	case 7U: return read_sysreg(ICH_LR7_EL2);
	case 8U: return read_sysreg(ICH_LR8_EL2);
	case 9U: return read_sysreg(ICH_LR9_EL2);
	case 10U: return read_sysreg(ICH_LR10_EL2);
	case 11U: return read_sysreg(ICH_LR11_EL2);
	case 12U: return read_sysreg(ICH_LR12_EL2);
	case 13U: return read_sysreg(ICH_LR13_EL2);
	case 14U: return read_sysreg(ICH_LR14_EL2);
	case 15U: return read_sysreg(ICH_LR15_EL2);
	default: return 0ULL;
	}
}

static void lr_write(size_t index, uint64_t value)
{
	switch (index) {
	case 0U:
		write_sysreg(value, ICH_LR0_EL2);
		break;
	case 1U:
		write_sysreg(value, ICH_LR1_EL2);
		break;
	case 2U:
		write_sysreg(value, ICH_LR2_EL2);
		break;
	case 3U:
		write_sysreg(value, ICH_LR3_EL2);
		break;
	case 4U:
		write_sysreg(value, ICH_LR4_EL2);
		break;
	case 5U:
		write_sysreg(value, ICH_LR5_EL2);
		break;
	case 6U:
		write_sysreg(value, ICH_LR6_EL2);
		break;
	case 7U:
		write_sysreg(value, ICH_LR7_EL2);
		break;
	case 8U:
		write_sysreg(value, ICH_LR8_EL2);
		break;
	case 9U:
		write_sysreg(value, ICH_LR9_EL2);
		break;
	case 10U:
		write_sysreg(value, ICH_LR10_EL2);
		break;
	case 11U:
		write_sysreg(value, ICH_LR11_EL2);
		break;
	case 12U:
		write_sysreg(value, ICH_LR12_EL2);
		break;
	case 13U:
		write_sysreg(value, ICH_LR13_EL2);
		break;
	case 14U:
		write_sysreg(value, ICH_LR14_EL2);
		break;
	case 15U:
		write_sysreg(value, ICH_LR15_EL2);
		break;
	default:
		break;
	}
}

static uint64_t ap0r_read(size_t index)
{
	switch (index) {
	case 0U: return read_sysreg(ICH_AP0R0_EL2);
	case 1U: return read_sysreg(ICH_AP0R1_EL2);
	case 2U: return read_sysreg(ICH_AP0R2_EL2);
	case 3U: return read_sysreg(ICH_AP0R3_EL2);
	default: return 0ULL;
	}
}

static void ap0r_write(size_t index, uint64_t value)
{
	switch (index) {
	case 0U:
		write_sysreg(value, ICH_AP0R0_EL2);
		break;
	case 1U:
		write_sysreg(value, ICH_AP0R1_EL2);
		break;
	case 2U:
		write_sysreg(value, ICH_AP0R2_EL2);
		break;
	case 3U:
		write_sysreg(value, ICH_AP0R3_EL2);
		break;
	default:
		break;
	}
}

static uint64_t ap1r_read(size_t index)
{
	switch (index) {
	case 0U: return read_sysreg(ICH_AP1R0_EL2);
	case 1U: return read_sysreg(ICH_AP1R1_EL2);
	case 2U: return read_sysreg(ICH_AP1R2_EL2);
	case 3U: return read_sysreg(ICH_AP1R3_EL2);
	default: return 0ULL;
	}
}

static void ap1r_write(size_t index, uint64_t value)
{
	switch (index) {
	case 0U:
		write_sysreg(value, ICH_AP1R0_EL2);
		break;
	case 1U:
		write_sysreg(value, ICH_AP1R1_EL2);
		break;
	case 2U:
		write_sysreg(value, ICH_AP1R2_EL2);
		break;
	case 3U:
		write_sysreg(value, ICH_AP1R3_EL2);
		break;
	default:
		break;
	}
}

static int cpuif_counts(uint8_t *lr_count, uint8_t *apr_count)
{
	uint64_t vtr;
	uint32_t listregs;
	uint32_t prebits;
	uint32_t apr_shift;
	uint32_t lr_clamped;
	uint32_t apr_clamped;

	if (GET_EL(read_currentel()) != (uint64_t)MODE_EL2) {
		return -ENOTSUP;
	}

	vtr = read_sysreg(ICH_VTR_EL2);
	listregs = (uint32_t)FIELD_GET(ICH_VTR_EL2_LISTREGS_MASK, vtr) + 1U;
	prebits = (uint32_t)FIELD_GET(ICH_VTR_EL2_PREBITS_MASK, vtr) + 1U;
	apr_shift = (prebits > 5U) ? (prebits - 5U) : 0U;

	lr_clamped = MIN(listregs, GICV3_VIRT_MAX_LRS);
	apr_clamped = MIN(1U << apr_shift, GICV3_VIRT_MAX_APRS);
	*lr_count = (uint8_t)lr_clamped;
	*apr_count = (uint8_t)apr_clamped;

	return ((*lr_count == 0U) || (*apr_count == 0U)) ? -ENODEV : 0;
}

/*
 * Encode the caller's host-state pointer as an opaque identity token so
 * save() can verify the matching load() frame without retaining
 * a dereferenceable pointer across residency.
 */
static inline uintptr_t
host_cookie_encode(const struct gicv3_virt_cpuif_host_state *host)
{
	return (uintptr_t)host;
}

static inline bool
host_cookie_matches(const struct gicv3_cpuif_state *state,
		    const struct gicv3_virt_cpuif_host_state *host)
{
	return state->host_cookie == host_cookie_encode(host);
}

int gicv3_cpuif_state_init(struct gicv3_cpuif_state *state,
			   uint32_t maintenance_irq)
{
	int ret;

	if ((state == NULL) || (maintenance_irq < 16U) || (maintenance_irq >= 32U)) {
		return -EINVAL;
	}

	(void)memset(state, 0, sizeof(*state));
	ret = cpuif_counts(&state->lr_count, &state->apr_count);
	if (ret != 0) {
		return ret;
	}

	state->icc_sre_el1 = GICV3_VIRT_ICC_SRE_DEFAULT;
	/*
	 * SGI registers trap through HCR_EL2.IMO/FMO, which the caller sets
	 * for the Guest (see gicv3_virt.h). Keep ICH_HCR_EL2.TC clear: it would
	 * also trap PMR, RPR and CTLR, which the virtual CPU interface must
	 * keep hardware-accelerated.
	 */
	state->ich_hcr_el2 = ICH_HCR_EL2_EN_BIT;
	state->ich_vmcr_el2 = (uint64_t)GICV3_VIRT_IDLE_PRIORITY <<
			      ICH_VMCR_EL2_VPMR_SHIFT;
	state->maintenance_irq = maintenance_irq;

	return 0;
}

static void read_host(struct gicv3_host_state *host)
{
	host->icc_sre_el1 = read_sysreg(ICC_SRE_EL1);
	host->icc_sre_el2 = read_sysreg(ICC_SRE_EL2);
	host->ich_hcr_el2 = read_sysreg(ICH_HCR_EL2);
	host->ich_vmcr_el2 = read_sysreg(ICH_VMCR_EL2);
	for (size_t index = 0U; index < (size_t)host->apr_count; index++) {
		host->ich_ap0r_el2[index] = ap0r_read(index);
		host->ich_ap1r_el2[index] = ap1r_read(index);
	}
	for (size_t index = 0U; index < (size_t)host->lr_count; index++) {
		host->ich_lr_el2[index] = lr_read(index);
	}
}

static void write_guest(const struct gicv3_cpuif_state *state,
			uint64_t host_sre_el2)
{
	write_sysreg(0ULL, ICH_HCR_EL2);
	barrier_isync_fence_full();
	write_sysreg(state->icc_sre_el1, ICC_SRE_EL1);
	write_sysreg(host_sre_el2 | ICC_SRE_ELx_SRE_BIT |
		     ICC_SRE_ELx_EN_BIT, ICC_SRE_EL2);
	write_sysreg(state->ich_vmcr_el2, ICH_VMCR_EL2);
	for (size_t index = 0U; index < (size_t)state->apr_count; index++) {
		ap0r_write(index, state->ich_ap0r_el2[index]);
		ap1r_write(index, state->ich_ap1r_el2[index]);
	}
	for (size_t index = 0U; index < (size_t)state->lr_count; index++) {
		lr_write(index, state->ich_lr_el2[index]);
	}
	write_sysreg(state->ich_hcr_el2, ICH_HCR_EL2);
	barrier_isync_fence_full();
}

static void read_guest(struct gicv3_cpuif_state *state)
{
	(void)read_sysreg(ICH_MISR_EL2);
	write_sysreg(0ULL, ICH_HCR_EL2);
	barrier_isync_fence_full();
	state->icc_sre_el1 = read_sysreg(ICC_SRE_EL1);
	state->ich_vmcr_el2 = read_sysreg(ICH_VMCR_EL2);
	for (size_t index = 0U; index < (size_t)state->apr_count; index++) {
		state->ich_ap0r_el2[index] = ap0r_read(index);
		state->ich_ap1r_el2[index] = ap1r_read(index);
	}
	for (size_t index = 0U; index < (size_t)state->lr_count; index++) {
		state->ich_lr_el2[index] = lr_read(index);
	}
}

static void restore_host(
	const struct gicv3_host_state *host)
{
	write_sysreg(0ULL, ICH_HCR_EL2);
	barrier_isync_fence_full();
	for (size_t index = 0U; index < (size_t)host->lr_count; index++) {
		lr_write(index, host->ich_lr_el2[index]);
	}
	for (size_t index = 0U; index < (size_t)host->apr_count; index++) {
		ap0r_write(index, host->ich_ap0r_el2[index]);
		ap1r_write(index, host->ich_ap1r_el2[index]);
	}
	write_sysreg(host->ich_vmcr_el2, ICH_VMCR_EL2);
	write_sysreg(host->icc_sre_el2, ICC_SRE_EL2);
	write_sysreg(host->icc_sre_el1, ICC_SRE_EL1);
	write_sysreg(host->ich_hcr_el2, ICH_HCR_EL2);
	barrier_isync_fence_full();
}

static bool irq_loaded(const struct gicv3_cpuif_state *state,
		       uint32_t irq)
{
	for (size_t index = 0U; index < (size_t)state->lr_count; index++) {
		if (gicv3_lr_matches_irq(state->ich_lr_el2[index], irq)) {
			return true;
		}
	}
	return false;
}

static bool irq_loaded_any(const struct gicv3_state *gic, uint32_t cpu, uint32_t irq)
{
	uint32_t first = (irq < 32U) ? cpu : 0U;
	uint32_t end = (irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;

	for (uint32_t index = first; index < end; index++) {
		if (irq_loaded(&gicv3_cpu_data(gic, index)->cpuif, irq)) {
			return true;
		}
	}
	return false;
}

static void inject_pending(struct gicv3_state *gic, uint32_t index)
{
	struct gicv3_cpu_state *cpu = gicv3_cpu_data(gic, index);
	struct gicv3_cpuif_state *state = &cpu->cpuif;
	uint64_t pending;

	/* CPU interface masks are evaluated by hardware, without an EL2 trap. */
	pending = (uint64_t)((cpu->private.pending | cpu->private.level) & cpu->private.enable);
	pending |= (uint64_t)((gic->spi.pending | gic->spi.level) & gic->spi.enable) << 32U;
	pending &= gic->deliverable_irqs;
	if (((gic->gicd_ctlr & gicv3_bit32(1U)) == 0U) ||
	    ((cpu->gicr_waker & gicv3_bit32(1U)) != 0U)) {
		pending = 0ULL;
	}

	/*
	 * Move software active state into free LRs, so the Guest deactivates
	 * it through its CPU interface. A pending instance waits behind the
	 * active one in the same LR until the Guest deactivates it.
	 */
	for (uint32_t irq = 0U; irq < GICV3_VIRT_IRQ_COUNT; irq++) {
		struct gicv3_irq_bank *bank = gicv3_irq_bank(gic, index, irq);
		uint64_t lr;
		size_t slot;

		if ((bank->active & gicv3_bit32(irq % 32U)) == 0U) {
			continue;
		}
		if (irq_loaded_any(gic, index, irq)) {
			/* Saved LRs keep only active state, which already covers it. */
			bank->active &= ~gicv3_bit32(irq % 32U);
			continue;
		}
		if ((irq >= 32U) && (gic->route[irq - 32U] != cpu->affinity)) {
			/* Preserve active state for the routed CPU. */
			continue;
		}
		for (slot = 0U; slot < (size_t)state->lr_count; slot++) {
			if ((state->ich_lr_el2[slot] & ICH_LR_EL2_STATE_MASK) == 0ULL) {
				break;
			}
		}
		if (slot == (size_t)state->lr_count) {
			break;
		}
		lr = (uint64_t)irq |
		     ((uint64_t)bank->priority[irq % 32U] << ICH_LR_EL2_PRIORITY_SHIFT) |
		     ICH_LR_EL2_EOI | ICH_LR_EL2_GROUP1 | ICH_LR_EL2_STATE_ACTIVE;
		state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
		if ((pending & BIT64(irq)) != 0ULL) {
			lr |= ICH_LR_EL2_STATE_PENDING;
			if ((bank->pending & gicv3_bit32(irq % 32U)) == 0U) {
				state->level_lrs |= gicv3_bit32((uint32_t)slot);
			}
			bank->pending &= ~gicv3_bit32(irq % 32U);
			pending &= ~BIT64(irq);
		}
		state->ich_lr_el2[slot] = lr;
		bank->active &= ~gicv3_bit32(irq % 32U);
	}

	for (size_t slot = 0U; (slot < (size_t)state->lr_count) && (pending != 0ULL); slot++) {
		uint32_t selected = GICV3_VIRT_IRQ_COUNT;
		uint8_t selected_priority = GICV3_VIRT_IDLE_PRIORITY;

		if ((state->ich_lr_el2[slot] & ICH_LR_EL2_STATE_MASK) != 0ULL) {
			continue;
		}
		for (uint32_t irq = 0U; irq < GICV3_VIRT_IRQ_COUNT; irq++) {
			struct gicv3_irq_bank *bank = gicv3_irq_bank(gic, index, irq);
			uint8_t priority = bank->priority[irq % 32U];

			if (((pending & BIT64(irq)) == 0ULL) ||
			    ((bank->active & gicv3_bit32(irq % 32U)) != 0U) ||
			    irq_loaded_any(gic, index, irq) ||
			    (priority >= selected_priority) ||
			    ((irq >= 32U) && (gic->route[irq - 32U] != cpu->affinity))) {
				continue;
			}
			selected = irq;
			selected_priority = priority;
		}
		if (selected == GICV3_VIRT_IRQ_COUNT) {
			break;
		}

		struct gicv3_irq_bank *bank = gicv3_irq_bank(gic, index, selected);

		state->ich_lr_el2[slot] = (uint64_t)selected |
			((uint64_t)selected_priority << ICH_LR_EL2_PRIORITY_SHIFT) |
			ICH_LR_EL2_EOI | ICH_LR_EL2_GROUP1 | ICH_LR_EL2_STATE_PENDING;
		if ((bank->pending & gicv3_bit32(selected % 32U)) == 0U) {
			state->level_lrs |= gicv3_bit32((uint32_t)slot);
		} else {
			state->level_lrs &= ~gicv3_bit32((uint32_t)slot);
		}
		bank->pending &= ~gicv3_bit32(selected % 32U);
		pending &= ~BIT64(selected);
	}
}

int gicv3_virt_cpuif_load(
	struct gicv3_virt_state *gic, uint32_t cpu,
	struct gicv3_virt_cpuif_host_state *host)
{
	struct gicv3_host_state *host_state;
	struct gicv3_state *gic_state;
	struct gicv3_cpuif_state *state;
	k_spinlock_key_t key;
	uint8_t apr_count;
	uint8_t lr_count;
	int ret;

	if ((gic == NULL) || (host == NULL) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}

	gic_state = gicv3_data(gic);
	state = &gicv3_cpu_data(gic_state, cpu)->cpuif;
	host_state = gicv3_cpuif_host_data(host);
	key = k_spin_lock(&gic_state->lock);

	if (gic_state->sync_owner >= 0) {
		ret = -EAGAIN;
		goto out;
	}
	ret = cpuif_counts(&lr_count, &apr_count);
	if (ret != 0) {
		goto out;
	}
	if ((state->lr_count != lr_count) || (state->apr_count != apr_count)) {
		ret = -EXDEV;
		goto out;
	}
	if (state->resident) {
		ret = -EBUSY;
		goto out;
	}
	/*
	 * The ICH/ICC register set belongs to the physical PE, not to a
	 * virtual CPU interface. Another interface resident on this PE would
	 * otherwise be mistaken for Host state and overwrite its Guest context.
	 */
	for (uint32_t index = 0U; (size_t)index < gic_state->cpu_count; index++) {
		const struct gicv3_cpuif_state *other =
			&gicv3_cpu_data(gic_state, index)->cpuif;

		if ((index != cpu) && other->resident &&
		    (other->resident_mpidr == read_mpidr_el1())) {
			ret = -EBUSY;
			goto out;
		}
	}

	inject_pending(gic_state, cpu);
	(void)memset(host, 0, sizeof(*host));
	host_state->lr_count = lr_count;
	host_state->apr_count = apr_count;
	read_host(host_state);
	(void)memcpy(state->loaded_lr_el2, state->ich_lr_el2,
		     sizeof(state->loaded_lr_el2));
	irq_enable(state->maintenance_irq);
	write_guest(state, host_state->icc_sre_el2);
	state->resident_mpidr = read_mpidr_el1();
	state->host_cookie = host_cookie_encode(host);
	state->resident = true;
	ret = 0;

out:
	k_spin_unlock(&gic_state->lock, key);
	return ret;
}

int gicv3_virt_cpuif_save(
	struct gicv3_virt_state *gic, uint32_t cpu,
	const struct gicv3_virt_cpuif_host_state *host,
	uint32_t *cleared_ppis)
{
	const struct gicv3_host_state *host_state;
	struct gicv3_state *gic_state;
	struct gicv3_cpuif_state *state;
	k_spinlock_key_t key;
	uint32_t cleared = 0U;

	if ((gic == NULL) || (host == NULL) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}

	gic_state = gicv3_data(gic);
	state = &gicv3_cpu_data(gic_state, cpu)->cpuif;
	host_state = gicv3_cpuif_host_data_const(host);
	key = k_spin_lock(&gic_state->lock);
	if ((state->lr_count != host_state->lr_count) ||
	    (state->apr_count != host_state->apr_count) || !state->resident ||
	    (state->resident_mpidr != read_mpidr_el1()) ||
	    !host_cookie_matches(state, host)) {
		k_spin_unlock(&gic_state->lock, key);
		return -EINVAL;
	}

	read_guest(state);
	restore_host(host_state);
	for (size_t index = 0U; index < (size_t)state->lr_count; index++) {
		uint64_t loaded = state->loaded_lr_el2[index];
		uint64_t current = state->ich_lr_el2[index];
		uint32_t irq;
		bool same_irq;

		/* Let MMIO reads and configuration changes see unacknowledged work. */
		if ((current & ICH_LR_EL2_STATE_PENDING) != 0ULL) {
			irq = gicv3_lr_vintid(current);
			if ((state->level_lrs & gicv3_bit32((uint32_t)index)) == 0U) {
				gicv3_irq_bank(gic_state, cpu, irq)->pending |=
					gicv3_bit32(irq % 32U);
			}
			state->ich_lr_el2[index] &= ~ICH_LR_EL2_STATE_PENDING;
		}
		if ((state->ich_lr_el2[index] & ICH_LR_EL2_STATE_MASK) == 0ULL) {
			state->ich_lr_el2[index] = 0ULL;
		}
		if ((loaded & ICH_LR_EL2_STATE_PENDING) == 0ULL) {
			continue;
		}

		irq = gicv3_lr_vintid(loaded);
		same_irq = ((current & ICH_LR_EL2_STATE_MASK) != 0ULL) &&
			   (gicv3_lr_vintid(current) == irq);
		if ((irq < GICV3_VIRT_PPI_COUNT) && (!same_irq ||
		     ((current & ICH_LR_EL2_STATE_PENDING) == 0ULL)) &&
		    ((gicv3_cpu_data(gic_state, cpu)->private.pending &
		      gicv3_bit32(irq)) == 0U)) {
			cleared |= gicv3_bit32(irq);
		}
	}

	state->resident = false;
	state->resident_mpidr = 0ULL;
	state->host_cookie = 0U;
	k_spin_unlock(&gic_state->lock, key);

	if (cleared_ppis != NULL) {
		*cleared_ppis = cleared;
	}
	return 0;
}

bool gicv3_virt_cpu_has_pending(struct gicv3_virt_state *gic, uint32_t cpu)
{
	struct gicv3_cpu_state *cpu_state;
	struct gicv3_cpuif_state *state;
	struct gicv3_state *gic_state;
	k_spinlock_key_t key;
	uint64_t pending;
	bool has_pending = false;

	if ((gic == NULL) || ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return false;
	}

	gic_state = gicv3_data(gic);
	key = k_spin_lock(&gic_state->lock);
	cpu_state = gicv3_cpu_data(gic_state, cpu);
	if (((gic_state->gicd_ctlr & gicv3_bit32(1U)) == 0U) ||
	    ((cpu_state->gicr_waker & gicv3_bit32(1U)) != 0U)) {
		goto out;
	}

	state = &cpu_state->cpuif;
	for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
		if ((state->ich_lr_el2[slot] & ICH_LR_EL2_STATE_MASK) ==
		    ICH_LR_EL2_STATE_PENDING) {
			has_pending = true;
			goto out;
		}
	}

	pending = (uint64_t)((cpu_state->private.pending | cpu_state->private.level) &
			     cpu_state->private.enable);
	pending |= (uint64_t)((gic_state->spi.pending | gic_state->spi.level) &
			      gic_state->spi.enable) << 32U;
	pending &= gic_state->deliverable_irqs;
	for (uint32_t irq = 0U; irq < GICV3_VIRT_IRQ_COUNT; irq++) {
		if (((pending & BIT64(irq)) != 0ULL) &&
		    ((irq < 32U) || (gic_state->route[irq - 32U] == cpu_state->affinity))) {
			has_pending = true;
			break;
		}
	}

out:
	k_spin_unlock(&gic_state->lock, key);
	return has_pending;
}
