/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include "intc_gicv3_virt_priv.h"

#define GICD_SPI_ROUTE 0x6100U

static bool gicd_route_access(uint32_t offset, size_t size, uint32_t *shift)
{
	if ((offset < GICD_SPI_ROUTE) || (offset >= (GICD_SPI_ROUTE + (32U * 8U)))) {
		return false;
	}
	if (size == sizeof(uint64_t)) {
		if ((offset % 8U) != 0U) {
			return false;
		}
		*shift = 0U;
	} else if (size == sizeof(uint32_t)) {
		if ((offset % 4U) != 0U) {
			return false;
		}
		*shift = (offset % 8U) * 8U;
	} else {
		return false;
	}

	return true;
}

static bool bank_read(struct gicv3_state *gic, uint32_t cpu, uint32_t bank,
		      uint32_t offset, size_t size, uint64_t *value);
static bool bank_write(struct gicv3_state *gic, uint32_t cpu, uint32_t bank,
		       uint32_t offset, size_t size, uint64_t value,
		       uint32_t *cleared_ppis);

bool gicv3_virt_gicd_mmio_read(struct gicv3_virt_state *gic,
			       uint32_t offset, size_t size,
			       uint64_t *value)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	uint32_t shift;
	bool handled = true;

	if ((gic == NULL) || (value == NULL) ||
	    !gicv3_mmio_access_size_valid(size)) {
		return false;
	}

	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if ((offset == GICV3_VIRT_GICD_CTLR) &&
	    (size == sizeof(uint32_t))) {
		*value = (uint64_t)(state->gicd_ctlr | GICV3_VIRT_DISTRIBUTOR_NS);
	} else if ((offset == GICV3_VIRT_GICD_TYPER) &&
		   (size == sizeof(uint32_t))) {
		*value = GICV3_VIRT_TYPER;
	} else if ((offset == GICV3_VIRT_GICD_IIDR) &&
		   (size == sizeof(uint32_t))) {
		*value = GICV3_VIRT_IIDR;
	} else if (((offset == GICV3_VIRT_GICD_TYPER2) ||
		    (offset == GICV3_VIRT_GICD_STATUSR)) &&
		   (size == sizeof(uint32_t))) {
		*value = 0ULL;
	} else if (bank_read(state, 0U, 1U, offset, size, value)) {
		handled = true;
	} else if (gicd_route_access(offset, size, &shift)) {
		size_t route_index = (size_t)(offset - GICD_SPI_ROUTE) / 8U;

		*value = (state->route[route_index] >> shift) &
			 gicv3_access_mask(size);
	} else if ((size != sizeof(uint32_t)) ||
		   !gicv3_id_read(offset, GICV3_VIRT_PIDR0_DIST,
				  value)) {
		handled = false;
	} else {
		/* Handled by gicv3_id_read(). */
	}
	k_spin_unlock(&state->lock, key);

	return handled;
}

bool gicv3_virt_gicd_mmio_write(struct gicv3_virt_state *gic,
				uint32_t offset, size_t size,
				uint64_t value)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	uint32_t shift;
	bool handled;

	if ((gic == NULL) || !gicv3_mmio_access_size_valid(size)) {
		return false;
	}

	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if ((offset == GICV3_VIRT_GICD_CTLR) && (size == sizeof(uint32_t))) {
		state->gicd_ctlr = (uint32_t)value;
		handled = true;
	} else if (gicd_route_access(offset, size, &shift)) {
		size_t route_index = (size_t)(offset - GICD_SPI_ROUTE) / 8U;
		uint64_t route_mask = GENMASK64(23, 0) | GENMASK64(39, 32);
		uint64_t mask = gicv3_access_mask(size) << shift;

		/* No1N is advertised: IRM is RAZ/WI; retain the target affinity. */
		state->route[route_index] = (state->route[route_index] & ~mask) |
					    ((value << shift) & mask & route_mask);
		handled = true;
	} else {
		handled = bank_write(state, 0U, 1U, offset, size, value, NULL);
	}
	k_spin_unlock(&state->lock, key);

	return handled;
}

static bool typer_read(uint64_t typer, uint32_t offset, size_t size,
		       uint64_t *value)
{
	uint32_t relative;

	if (!gicv3_mmio_access_size_valid(size) ||
	    (offset < GICV3_VIRT_GICR_TYPER)) {
		return false;
	}

	relative = offset - GICV3_VIRT_GICR_TYPER;
	if (((size_t)relative >= sizeof(uint64_t)) ||
	    (size > (sizeof(uint64_t) - (size_t)relative))) {
		return false;
	}

	*value = (typer >> (relative * 8U)) & gicv3_access_mask(size);
	return true;
}

static uint32_t active_word(const struct gicv3_state *gic, uint32_t cpu, uint32_t bank)
{
	uint32_t active = 0U;

	for (uint32_t irq = bank * 32U; irq < ((bank + 1U) * 32U); irq++) {
		if (gicv3_irq_is_active_locked(gic, cpu, irq)) {
			active |= gicv3_bit32(irq - (bank * 32U));
		}
	}

	return active;
}

static bool bank_read(struct gicv3_state *gic, uint32_t cpu, uint32_t bank,
		      uint32_t offset, size_t size, uint64_t *value)
{
	struct gicv3_irq_bank *irqs = gicv3_irq_bank(gic, cpu, bank * 32U);
	size_t index;

	if (gicv3_reg_word(offset, GICV3_VIRT_GICD_IGROUPR + (bank * 4U),
			   1U, size, &index)) {
		*value = UINT32_MAX;
	} else if (gicv3_reg_word(
			   offset, GICV3_VIRT_GICD_IGROUPMODR + (bank * 4U),
			   1U, size, &index)) {
		*value = 0ULL;
	} else if (gicv3_reg_word(
			   offset, GICV3_VIRT_GICD_ISENABLER + (bank * 4U),
			   1U, size, &index) ||
		   gicv3_reg_word(offset,
				  GICV3_VIRT_GICD_ICENABLER + (bank * 4U),
				  1U, size, &index)) {
		*value = irqs->enable;
	} else if (gicv3_reg_word(
			   offset, GICV3_VIRT_GICD_ISPENDR + (bank * 4U),
			   1U, size, &index) ||
		   gicv3_reg_word(offset,
				  GICV3_VIRT_GICD_ICPENDR + (bank * 4U),
				  1U, size, &index)) {
		/* Loaded pending interrupts are only visible after a save. */
		if (gicv3_any_resident(gic)) {
			return false;
		}
		*value = irqs->pending | irqs->level;
	} else if (gicv3_reg_word(
			   offset, GICV3_VIRT_GICD_ISACTIVER + (bank * 4U),
			   1U, size, &index) ||
		   gicv3_reg_word(offset,
				  GICV3_VIRT_GICD_ICACTIVER + (bank * 4U),
				  1U, size, &index)) {
		if (gicv3_any_resident(gic)) {
			return false;
		}
		*value = active_word(gic, cpu, bank);
	} else if (gicv3_priority_read(irqs->priority, ARRAY_SIZE(irqs->priority),
				       offset - (bank * 32U), size, value)) {
		return true;
	} else if (gicv3_reg_word(offset, GICV3_VIRT_GICD_ICFGR + (bank * 8U),
				  2U, size, &index)) {
		*value = irqs->config[index];
	} else {
		return false;
	}

	return true;
}

static bool bank_write(struct gicv3_state *gic, uint32_t cpu, uint32_t bank,
		       uint32_t offset, size_t size, uint64_t value,
		       uint32_t *cleared_ppis)
{
	struct gicv3_irq_bank *irqs = gicv3_irq_bank(gic, cpu, bank * 32U);
	uint32_t mask = (uint32_t)value;
	size_t index;

	if (gicv3_reg_word(offset, GICV3_VIRT_GICD_IGROUPR + (bank * 4U),
			   1U, size, &index) ||
	    gicv3_reg_word(offset, GICV3_VIRT_GICD_IGROUPMODR + (bank * 4U),
			   1U, size, &index)) {
		return true;
	}
	if (gicv3_reg_word(offset, GICV3_VIRT_GICD_ISENABLER + (bank * 4U),
			   1U, size, &index)) {
		irqs->enable |= mask;
		return true;
	}
	if (gicv3_reg_word(offset, GICV3_VIRT_GICD_ICENABLER + (bank * 4U),
			   1U, size, &index)) {
		/*
		 * The hardware LR does not consult software enable, so loaded
		 * pending interrupts must be saved before the Guest disables them.
		 */
		if (gicv3_any_resident(gic)) {
			return false;
		}
		irqs->enable &= ~mask;
		return true;
	}
	if (gicv3_reg_word(offset, GICV3_VIRT_GICD_ISPENDR + (bank * 4U),
			   1U, size, &index)) {
		irqs->pending |= mask;
		return true;
	}
	if (gicv3_reg_word(offset, GICV3_VIRT_GICD_ICPENDR + (bank * 4U),
			   1U, size, &index)) {
		if (gicv3_any_resident(gic)) {
			return false;
		}
		for (uint32_t irq = bank * 32U; irq < ((bank + 1U) * 32U); irq++) {
			if ((mask & gicv3_bit32(irq % 32U)) != 0U) {
				gicv3_clear_pending_locked(gic, cpu, irq);
			}
		}
		if ((bank == 0U) && (cleared_ppis != NULL)) {
			*cleared_ppis |= mask;
		}
		return true;
	}
	if (gicv3_reg_word(offset, GICV3_VIRT_GICD_ISACTIVER + (bank * 4U),
			   1U, size, &index)) {
		irqs->active |= mask;
		return true;
	}
	if (gicv3_reg_word(offset, GICV3_VIRT_GICD_ICACTIVER + (bank * 4U),
			   1U, size, &index)) {
		if (gicv3_any_resident(gic)) {
			return false;
		}
		for (uint32_t irq = bank * 32U; irq < ((bank + 1U) * 32U); irq++) {
			if ((mask & gicv3_bit32(irq % 32U)) != 0U) {
				gicv3_clear_active_locked(gic, cpu, irq);
			}
		}
		return true;
	}
	if (gicv3_priority_write(irqs->priority, ARRAY_SIZE(irqs->priority),
				 offset - (bank * 32U), size, value)) {
		return true;
	}
	if (gicv3_reg_word(offset, GICV3_VIRT_GICD_ICFGR + (bank * 8U),
			   2U, size, &index)) {
		/*
		 * This controller models level-triggered SPIs. Keep the trigger
		 * configuration read-only at the reset value instead of accepting
		 * an edge setting whose latch is not implemented.
		 */
		return true;
	}

	return false;
}

bool gicv3_virt_gicr_mmio_read(struct gicv3_virt_state *gic,
			       uint32_t offset, size_t size,
			       uint64_t *value)
{
	struct gicv3_state *state;
	struct gicv3_cpu_state *cpu;
	uint32_t index = offset / GICV3_VIRT_GICR_FRAME_SIZE;
	k_spinlock_key_t key;
	uint64_t typer;
	bool handled = true;

	if ((gic == NULL) || (value == NULL) ||
	    !gicv3_mmio_access_size_valid(size) ||
	    ((size_t)index >= gicv3_data(gic)->cpu_count)) {
		return false;
	}

	state = gicv3_data(gic);
	cpu = gicv3_cpu_data(state, index);
	offset %= GICV3_VIRT_GICR_FRAME_SIZE;
	typer = ((cpu->affinity & GENMASK64(23, 0)) |
		 ((cpu->affinity >> 8U) & GENMASK64(31, 24))) <<
		GICV3_VIRT_REDIST_TYPER_AFFINITY_SHIFT;
	typer |= (uint64_t)index << 8U;
	if ((size_t)(index + 1U) == state->cpu_count) {
		typer |= GICV3_VIRT_REDIST_TYPER_LAST;
	}
	key = k_spin_lock(&state->lock);
	if ((offset == GICV3_VIRT_GICR_CTLR) &&
	    (size == sizeof(uint32_t))) {
		*value = cpu->gicr_ctlr;
	} else if ((offset == GICV3_VIRT_GICR_IIDR) &&
		   (size == sizeof(uint32_t))) {
		*value = GICV3_VIRT_IIDR;
	} else if (typer_read(typer, offset, size, value)) {
		handled = true;
	} else if (((offset == GICV3_VIRT_GICR_STATUSR) ||
		    (offset == GICV3_VIRT_GICR_PWRR)) &&
		   (size == sizeof(uint32_t))) {
		*value = 0ULL;
	} else if ((size == sizeof(uint32_t)) &&
		   gicv3_id_read(offset, GICV3_VIRT_PIDR0_REDIST,
				 value)) {
		handled = true;
	} else if ((offset == GICV3_VIRT_GICR_WAKER) &&
		   (size == sizeof(uint32_t))) {
		*value = cpu->gicr_waker;
	} else if (((offset == GICV3_VIRT_GICR_PROPBASER) ||
		    (offset == GICV3_VIRT_GICR_PENDBASER)) &&
		   (size == sizeof(uint64_t))) {
		*value = 0ULL;
	} else if ((offset < GICV3_VIRT_GICR_SGI_BASE) ||
		   !bank_read(state, index, 0U, offset - GICV3_VIRT_GICR_SGI_BASE,
			      size, value)) {
		handled = false;
	} else {
		/* Handled by bank_read(). */
	}
	k_spin_unlock(&state->lock, key);

	return handled;
}

bool gicv3_virt_gicr_mmio_write(struct gicv3_virt_state *gic,
				uint32_t offset, size_t size,
				uint64_t value,
				uint32_t *cleared_ppis)
{
	struct gicv3_state *state;
	struct gicv3_cpu_state *cpu;
	uint32_t index = offset / GICV3_VIRT_GICR_FRAME_SIZE;
	k_spinlock_key_t key;
	uint32_t cleared = 0U;
	bool handled = true;

	if ((gic == NULL) || !gicv3_mmio_access_size_valid(size) ||
	    ((size_t)index >= gicv3_data(gic)->cpu_count)) {
		return false;
	}

	state = gicv3_data(gic);
	cpu = gicv3_cpu_data(state, index);
	offset %= GICV3_VIRT_GICR_FRAME_SIZE;
	key = k_spin_lock(&state->lock);
	if ((offset == GICV3_VIRT_GICR_CTLR) &&
	    (size == sizeof(uint32_t))) {
		cpu->gicr_ctlr = (uint32_t)value;
	} else if ((offset == GICV3_VIRT_GICR_WAKER) &&
		   (size == sizeof(uint32_t))) {
		/*
		 * ChildrenAsleep follows ProcessorSleep because the virtual
		 * redistributor has no asynchronous children to quiesce.
		 */
		cpu->gicr_waker = (((uint32_t)value & gicv3_bit32(1U)) != 0U) ?
				  (gicv3_bit32(1U) | gicv3_bit32(2U)) : 0U;
	} else if ((offset == GICV3_VIRT_GICR_PWRR) &&
		   (size == sizeof(uint32_t))) {
		handled = true;
	} else if (((offset == GICV3_VIRT_GICR_PROPBASER) ||
		    (offset == GICV3_VIRT_GICR_PENDBASER)) &&
		   (size == sizeof(uint64_t))) {
		handled = true;
	} else if ((offset < GICV3_VIRT_GICR_SGI_BASE) ||
		   !bank_write(state, index, 0U, offset - GICV3_VIRT_GICR_SGI_BASE,
			       size, value, &cleared)) {
		handled = false;
	} else {
		/* Handled by bank_write(). */
	}
	k_spin_unlock(&state->lock, key);

	if (cleared_ppis != NULL) {
		*cleared_ppis = cleared;
	}
	return handled;
}
