/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include "intc_gicv3_virt_priv.h"

BUILD_ASSERT(sizeof(struct gicv3_state) <= sizeof(((struct gicv3_virt_state *)0)->opaque));
BUILD_ASSERT(sizeof(struct gicv3_cpu_state) <=
	     sizeof(((struct gicv3_virt_cpu_state *)0)->opaque));
BUILD_ASSERT(sizeof(struct gicv3_host_state) <=
	     sizeof(((struct gicv3_virt_cpuif_host_state *)0)->opaque));

bool gicv3_any_resident(const struct gicv3_state *gic)
{
	for (uint32_t cpu = 0U; (size_t)cpu < gic->cpu_count; cpu++) {
		if (gicv3_cpu_data(gic, cpu)->cpuif.resident) {
			return true;
		}
	}
	return false;
}

static void bank_reset(struct gicv3_irq_bank *bank)
{
	(void)memset(bank, 0, sizeof(*bank));
	(void)memset(bank->priority, (int)GICV3_VIRT_DEFAULT_PRIORITY,
		     sizeof(bank->priority));
}

static int cpu_reset_locked(struct gicv3_state *gic, uint32_t index)
{
	struct gicv3_cpu_state *cpu = gicv3_cpu_data(gic, index);
	uint32_t maintenance_irq = cpu->cpuif.maintenance_irq;

	if (cpu->cpuif.resident) {
		return -EBUSY;
	}
	cpu->gicr_ctlr = 0U;
	cpu->gicr_waker = 0U;
	bank_reset(&cpu->private);
	cpu->private.config[0] = 0xaaaaaaaaU;
	return gicv3_cpuif_state_init(&cpu->cpuif, maintenance_irq);
}

int gicv3_virt_init(struct gicv3_virt_state *gic,
		    struct gicv3_virt_cpu_state *cpus, size_t cpu_count,
		    const uint64_t *affinities, uint32_t maintenance_irq,
		    uint64_t deliverable_irqs)
{
	struct gicv3_state *state;
	int ret;

	if ((gic == NULL) || (cpus == NULL) || (affinities == NULL) ||
	    (cpu_count == 0U) || (cpu_count > 64U) || (deliverable_irqs == 0ULL)) {
		return -EINVAL;
	}
	for (size_t i = 0U; i < cpu_count; i++) {
		if ((affinities[i] & ~(GENMASK64(39, 32) | GENMASK64(23, 0))) != 0ULL) {
			return -EINVAL;
		}
		/*
		 * GICD_TYPER does not advertise RSS, so SGI1R range selection
		 * only covers Aff0 0..15.
		 */
		if ((affinities[i] & GENMASK64(7, 4)) != 0ULL) {
			return -EINVAL;
		}
		for (size_t j = 0U; j < i; j++) {
			if (affinities[i] == affinities[j]) {
				return -EINVAL;
			}
		}
	}
	(void)memset(gic, 0, sizeof(*gic));
	(void)memset(cpus, 0, sizeof(*cpus) * cpu_count);
	state = gicv3_data(gic);
	state->cpus = cpus;
	state->cpu_count = cpu_count;
	state->deliverable_irqs = deliverable_irqs;
	state->sync_owner = -1;
	bank_reset(&state->spi);
	for (size_t i = 0U; i < cpu_count; i++) {
		struct gicv3_cpu_state *cpu = gicv3_cpu_data(state, (uint32_t)i);

		cpu->affinity = affinities[i];
		cpu->cpuif.maintenance_irq = maintenance_irq;
		ret = cpu_reset_locked(state, (uint32_t)i);
		if (ret != 0) {
			return ret;
		}
	}
	for (size_t i = 0U; i < ARRAY_SIZE(state->route); i++) {
		state->route[i] = affinities[0];
	}
	return 0;
}

int gicv3_virt_reset(struct gicv3_virt_state *gic)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret = 0;

	if ((gic == NULL) || (gicv3_data(gic)->cpus == NULL) ||
	    (gicv3_data(gic)->cpu_count == 0U)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (gicv3_any_resident(state)) {
		ret = -EBUSY;
		goto out;
	}
	state->gicd_ctlr = 0U;
	state->sync_owner = -1;
	bank_reset(&state->spi);
	for (size_t i = 0U; i < state->cpu_count; i++) {
		ret = cpu_reset_locked(state, (uint32_t)i);
		if (ret != 0) {
			goto out;
		}
	}
	for (size_t i = 0U; i < ARRAY_SIZE(state->route); i++) {
		state->route[i] = gicv3_cpu_data(state, 0U)->affinity;
	}
out:
	k_spin_unlock(&state->lock, key);
	return ret;
}

int gicv3_virt_cpu_reset(struct gicv3_virt_state *gic, uint32_t cpu)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret;

	if ((gic == NULL) || ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	ret = cpu_reset_locked(state, cpu);
	k_spin_unlock(&state->lock, key);
	return ret;
}

int gicv3_virt_sync_begin(struct gicv3_virt_state *gic, uint32_t cpu)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	int ret = -EAGAIN;

	if ((gic == NULL) || ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if ((state->sync_owner != -1) && (state->sync_owner != (int32_t)cpu)) {
		ret = -EBUSY;
	} else {
		state->sync_owner = (int32_t)cpu;
		if (!gicv3_any_resident(state)) {
			ret = 0;
		}
	}
	k_spin_unlock(&state->lock, key);
	return ret;
}

void gicv3_virt_sync_end(struct gicv3_virt_state *gic, uint32_t cpu)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;

	if (gic == NULL) {
		return;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);

	if (state->sync_owner == (int32_t)cpu) {
		state->sync_owner = -1;
	}
	k_spin_unlock(&state->lock, key);
}

void gicv3_virt_set_ppi_pending(struct gicv3_virt_state *gic,
				uint32_t cpu, uint32_t irq)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;

	if ((gic == NULL) || (irq >= GICV3_VIRT_PPI_COUNT) ||
	    ((size_t)cpu >= gicv3_data(gic)->cpu_count)) {
		return;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	gicv3_cpu_data(state, cpu)->private.pending |= gicv3_bit32(irq);
	k_spin_unlock(&state->lock, key);
}

uint64_t gicv3_virt_send_sgi(struct gicv3_virt_state *gic, uint32_t source,
			     uint64_t value)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	uint64_t targets = 0ULL;
	uint32_t irq = (uint32_t)((value >> 24U) & 0xfULL);
	uint64_t affinity = (((value >> 16U) & 0xffULL) << 8U) |
			    (((value >> 32U) & 0xffULL) << 16U) |
			    (((value >> 48U) & 0xffULL) << 32U);
	uint32_t range = (uint32_t)((value >> 44U) & 0xfULL);

	if (gic == NULL) {
		return 0ULL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	for (uint32_t index = 0U; (size_t)index < state->cpu_count; index++) {
		struct gicv3_cpu_state *cpu = gicv3_cpu_data(state, index);
		uint32_t aff0 = (uint32_t)(cpu->affinity & 0xffULL);
		bool selected;

		if ((value & BIT64(40)) != 0ULL) {
			selected = (index != source);
		} else {
			selected = ((cpu->affinity & ~0xffULL) == affinity) &&
				   ((aff0 / 16U) == range) &&
				   ((value & BIT64(aff0 % 16U)) != 0ULL);
		}
		if (selected) {
			cpu->private.pending |= gicv3_bit32(irq);
			targets |= BIT64(index);
		}
	}
	k_spin_unlock(&state->lock, key);
	return targets;
}

int gicv3_virt_irq_set_level(struct gicv3_virt_state *gic,
			     uint32_t irq, bool asserted)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;

	if ((gic == NULL) || (irq < GICV3_VIRT_PPI_COUNT) ||
	    (irq >= GICV3_VIRT_IRQ_COUNT)) {
		return -EINVAL;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (asserted) {
		state->spi.level |= gicv3_bit32(irq - GICV3_VIRT_PPI_COUNT);
	} else {
		state->spi.level &= ~gicv3_bit32(irq - GICV3_VIRT_PPI_COUNT);
	}
	k_spin_unlock(&state->lock, key);
	return 0;
}

bool gicv3_irq_is_active_locked(const struct gicv3_state *gic,
				uint32_t cpu, uint32_t irq)
{
	uint32_t first = (irq < 32U) ? cpu : 0U;
	uint32_t end = (irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;
	uint32_t active_word = (irq < 32U) ? gicv3_cpu_data(gic, cpu)->private.active :
					     gic->spi.active;

	if ((active_word & gicv3_bit32(irq % 32U)) != 0U) {
		return true;
	}
	for (uint32_t index = first; index < end; index++) {
		const struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, index)->cpuif;

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t lr = state->ich_lr_el2[slot];

			if (gicv3_lr_matches_irq(lr, irq) &&
			    ((lr & ICH_LR_EL2_STATE_ACTIVE) != 0ULL)) {
				return true;
			}
		}
	}
	return false;
}

bool gicv3_virt_irq_is_active(struct gicv3_virt_state *gic,
			      uint32_t cpu, uint32_t irq)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	bool active;

	if ((gic == NULL) || ((size_t)cpu >= gicv3_data(gic)->cpu_count) ||
	    (irq >= GICV3_VIRT_IRQ_COUNT)) {
		return false;
	}
	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	active = gicv3_irq_is_active_locked(state, cpu, irq);
	k_spin_unlock(&state->lock, key);
	return active;
}

static void clear_lr_state(struct gicv3_state *gic, uint32_t cpu,
			   uint32_t irq, uint64_t mask)
{
	uint32_t first = (irq < 32U) ? cpu : 0U;
	uint32_t end = (irq < 32U) ? (cpu + 1U) : (uint32_t)gic->cpu_count;

	for (uint32_t index = first; index < end; index++) {
		struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, index)->cpuif;

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t *lr = &state->ich_lr_el2[slot];

			if (gicv3_lr_matches_irq(*lr, irq)) {
				*lr &= ~mask;
				if ((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) {
					*lr = 0ULL;
				}
			}
		}
	}
}

void gicv3_clear_pending_locked(struct gicv3_state *gic, uint32_t cpu, uint32_t irq)
{
	gicv3_irq_bank(gic, cpu, irq)->pending &= ~gicv3_bit32(irq % 32U);
	clear_lr_state(gic, cpu, irq, ICH_LR_EL2_STATE_PENDING);
}

void gicv3_clear_active_locked(struct gicv3_state *gic, uint32_t cpu, uint32_t irq)
{
	gicv3_irq_bank(gic, cpu, irq)->active &= ~gicv3_bit32(irq % 32U);
	clear_lr_state(gic, cpu, irq, ICH_LR_EL2_STATE_ACTIVE);
}

uint64_t gicv3_access_mask(size_t size)
{
	return (size == sizeof(uint64_t)) ? UINT64_MAX :
	       (BIT64(size * 8U) - 1ULL);
}

bool gicv3_mmio_access_size_valid(size_t size)
{
	return (size == sizeof(uint8_t)) || (size == sizeof(uint16_t)) ||
	       (size == sizeof(uint32_t)) || (size == sizeof(uint64_t));
}

bool gicv3_reg_word(uint32_t offset, uint32_t base, size_t count,
		    size_t size, size_t *index)
{
	uint32_t relative;

	if ((size != sizeof(uint32_t)) || (offset < base)) {
		return false;
	}

	relative = offset - base;
	if ((relative % (uint32_t)sizeof(uint32_t)) != 0U) {
		return false;
	}

	*index = (size_t)(relative / (uint32_t)sizeof(uint32_t));
	return *index < count;
}

bool gicv3_priority_read(const uint8_t *priority, size_t count,
			 uint32_t offset, size_t size, uint64_t *value)
{
	uint32_t relative;
	uint64_t data = 0ULL;

	if (!gicv3_mmio_access_size_valid(size) ||
	    (offset < GICV3_VIRT_GICD_IPRIORITYR)) {
		return false;
	}

	relative = offset - GICV3_VIRT_GICD_IPRIORITYR;
	if (((size_t)relative >= count) || (size > (count - (size_t)relative))) {
		return false;
	}

	for (size_t index = 0U; index < size; index++) {
		data |= (uint64_t)priority[(size_t)relative + index] << (index * 8U);
	}
	*value = data;

	return true;
}

bool gicv3_priority_write(uint8_t *priority, size_t count,
			  uint32_t offset, size_t size, uint64_t value)
{
	uint32_t relative;

	if (!gicv3_mmio_access_size_valid(size) ||
	    (offset < GICV3_VIRT_GICD_IPRIORITYR)) {
		return false;
	}

	relative = offset - GICV3_VIRT_GICD_IPRIORITYR;
	if (((size_t)relative >= count) || (size > (count - (size_t)relative))) {
		return false;
	}

	for (size_t index = 0U; index < size; index++) {
		priority[(size_t)relative + index] = (uint8_t)(value >> (index * 8U));
	}

	return true;
}

bool gicv3_id_read(uint32_t offset, uint8_t pidr0, uint64_t *value)
{
	static const uint8_t ids[] = {
		0x44U, 0x00U, 0x00U, 0x00U,
		0x92U, 0xb4U, 0x0bU, 0x00U,
		0x0dU, 0xf0U, 0x05U, 0xb1U,
	};
	size_t index;

	if ((offset < GICV3_VIRT_ID_BASE) ||
	    (offset > GICV3_VIRT_ID_LAST) || ((offset & 0x3U) != 0U)) {
		return false;
	}

	index = (size_t)(offset - GICV3_VIRT_ID_BASE) / sizeof(uint32_t);
	*value = ids[index];
	if (index == GICV3_VIRT_ID_PIDR0_INDEX) {
		*value = pidr0;
	} else if (index == GICV3_VIRT_ID_PIDR2_INDEX) {
		*value |= (uint64_t)GICV3_VIRT_ARCH_REVISION << 4U;
	} else {
		/* Fixed ID register byte from ids[]. */
	}

	return true;
}
