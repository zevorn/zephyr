/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/barrier.h>

#include "intc_gicv3_virt_priv.h"

#define GICD_SPI_ROUTE \
	((uint32_t)GIC_DIST_IROUTER + (GICV3_VIRT_SPI_BASE * (uint32_t)sizeof(uint64_t)))
#define GICD_LPI_BASE  0x0020U
#define GICD_LPI_END   ((uint32_t)GIC_DIST_IGROUPR)

static uint32_t spi_accessible_mask(const struct gicv3_state *gic, size_t word)
{
	return gic->spi_owned[word] | gic->vspi_mask[word];
}


/*
 * GICD register banks 0 cover INTIDs 0..31.  SPIs start in bank 1, so the
 * distributor view uses the same absolute offsets as the physical GIC while
 * the shadow arrays start at INTID 32.
 */
static bool gicd_spi_word(uint32_t offset, uint32_t base, size_t size,
			  size_t *word)
{
	uint32_t relative;

	if ((size != sizeof(uint32_t)) ||
	    (offset < (base + (uint32_t)sizeof(uint32_t)))) {
		return false;
	}
	relative = offset - base;
	if ((relative % (uint32_t)sizeof(uint32_t)) != 0U) {
		return false;
	}
	*word = ((size_t)relative / sizeof(uint32_t)) - (size_t)1U;
	return *word < (size_t)GICV3_VIRT_MAX_SPI_WORDS;
}

static bool gicd_private_bank_reg(uint32_t offset, size_t size)
{
	if (size != sizeof(uint32_t)) {
		return false;
	}
	return (offset == (uint32_t)GIC_DIST_IGROUPR) ||
	       (offset == (uint32_t)GIC_DIST_ISENABLER) ||
	       (offset == (uint32_t)GIC_DIST_ICENABLER) ||
	       (offset == (uint32_t)GIC_DIST_ISPENDR) ||
	       (offset == (uint32_t)GIC_DIST_ICPENDR) ||
	       (offset == (uint32_t)GIC_DIST_ISACTIVER) ||
	       (offset == (uint32_t)GIC_DIST_ICACTIVER) ||
	       (offset == (uint32_t)GIC_DIST_ICFGR) ||
	       (offset == ((uint32_t)GIC_DIST_ICFGR + (uint32_t)sizeof(uint32_t))) ||
	       (offset == (uint32_t)GIC_DIST_IGROUPMODR);
}

static bool gicd_spi_config_word(uint32_t offset, size_t size, size_t *word)
{
	uint32_t relative;

	if ((size != sizeof(uint32_t)) || (offset < (uint32_t)GIC_DIST_ICFGR)) {
		return false;
	}
	relative = offset - (uint32_t)GIC_DIST_ICFGR;
	if ((relative % (uint32_t)sizeof(uint32_t)) != 0U) {
		return false;
	}
	*word = (size_t)relative / sizeof(uint32_t);
	return (*word >= (size_t)2U) &&
	       (*word < ((size_t)GICV3_VIRT_MAX_INTID / (size_t)GIC_NUM_CFG_PER_REG));
}

static bool gicd_route_access(uint32_t offset, size_t size,
			      uint32_t *shift, uint32_t *intid)
{
	size_t count = (size_t)GICV3_VIRT_MAX_INTID - (size_t)GICV3_VIRT_SPI_BASE;

	if ((offset < GICD_SPI_ROUTE) ||
	    ((size_t)offset >= ((size_t)GICD_SPI_ROUTE + (count * sizeof(uint64_t))))) {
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

	*intid = GICV3_VIRT_SPI_BASE +
		 ((offset - GICD_SPI_ROUTE) / (uint32_t)sizeof(uint64_t));
	return *intid < GICV3_VIRT_MAX_INTID;
}

static bool bank_read(struct gicv3_state *gic, uint32_t cpu,
		      uint32_t offset, size_t size, uint64_t *value);
static bool bank_write(struct gicv3_state *gic, uint32_t cpu,
		       uint32_t offset, size_t size, uint64_t value,
		       uint32_t *cleared_ppis);
static uint32_t active_spi_word(struct gicv3_state *gic, size_t word);
static uint32_t pending_spi_word(struct gicv3_state *gic, size_t word);

bool gicv3_virt_gicd_mmio_read(struct gicv3_virt_state *gic,
			       uint32_t offset, size_t size,
			       uint64_t *value)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	uint32_t shift;
	uint32_t intid;
	size_t index;
	bool handled = true;

	if (!gicv3_mmio_access_size_valid(size)) {
		return false;
	}

	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if ((offset == GIC_DIST_CTLR) &&
	    (size == sizeof(uint32_t))) {
		*value = (uint64_t)state->gicd_ctlr |
			 (uint64_t)GICV3_VIRT_DISTRIBUTOR_NS;
	} else if ((offset == GIC_DIST_TYPER) &&
		   (size == sizeof(uint32_t))) {
		*value = GICV3_VIRT_TYPER;
	} else if ((offset == GIC_DIST_IIDR) &&
		   (size == sizeof(uint32_t))) {
		*value = GICV3_VIRT_IIDR;
	} else if (((offset == GIC_DIST_TYPER2) ||
		    (offset == GIC_DIST_STATUSR)) &&
		   (size == sizeof(uint32_t))) {
		*value = 0ULL;
	} else if ((offset >= GICD_LPI_BASE) && (offset < GICD_LPI_END) &&
		   (size == sizeof(uint32_t))) {
		/* No LPI support: keep the entire LPI window RAZ/WI. */
		*value = 0ULL;
	} else if (gicd_private_bank_reg(offset, size)) {
		/* With ARE_NS enabled, distributor bank 0 (SGIs/PPIs) is RAZ/WI. */
		*value = 0ULL;
	} else if (gicd_spi_word(offset, (uint32_t)GIC_DIST_IGROUPR, size, &index)) {
		*value = spi_accessible_mask(state, index);
	} else if (gicd_spi_word(offset, (uint32_t)GIC_DIST_IGROUPMODR, size, &index)) {
		*value = 0ULL;
	} else if (gicd_spi_word(offset, (uint32_t)GIC_DIST_ISENABLER, size, &index) ||
		   gicd_spi_word(offset, (uint32_t)GIC_DIST_ICENABLER, size, &index)) {
		*value = state->spi_enable[index] & spi_accessible_mask(state, index);
	} else if (gicd_spi_word(offset, (uint32_t)GIC_DIST_ISPENDR, size, &index) ||
		   gicd_spi_word(offset, (uint32_t)GIC_DIST_ICPENDR, size, &index)) {
		/* Loaded pending interrupts are only visible after a save. */
		if (gicv3_any_resident(state)) {
			handled = false;
			goto out;
		}
		*value = pending_spi_word(state, index);
	} else if (gicd_spi_word(offset, (uint32_t)GIC_DIST_ISACTIVER, size, &index) ||
		   gicd_spi_word(offset, (uint32_t)GIC_DIST_ICACTIVER, size, &index)) {
		if (gicv3_any_resident(state)) {
			handled = false;
			goto out;
		}
		*value = active_spi_word(state, index);
	} else if (gicv3_priority_read(state->spi_priority,
				       GICV3_VIRT_MAX_INTID,
				       offset, size, value)) {
		/* Unowned fields read as zero. */
		for (size_t byte = 0U; byte < size; byte++) {
			uint32_t byte_intid = (offset - (uint32_t)GIC_DIST_IPRIORITYR) +
					      (uint32_t)byte;

			if (!gicv3_spi_accessible(state, byte_intid)) {
				*value &= ~(UINT64_C(0xff) << ((uint32_t)byte * 8U));
			}
		}
	} else if (gicd_spi_config_word(offset, size, &index)) {
		uint32_t config = 0U;

		for (uint32_t bit = 0U; bit < (uint32_t)GIC_NUM_CFG_PER_REG; bit++) {
			uint32_t cfg_intid = ((uint32_t)index * (uint32_t)GIC_NUM_CFG_PER_REG) +
					     bit;

			if ((cfg_intid < GICV3_VIRT_MAX_INTID) &&
			    gicv3_spi_accessible(state, cfg_intid)) {
				config |= ((uint32_t)state->spi_config[cfg_intid] &
					   (uint32_t)GICD_ICFGR_MASK) << (bit * 2U);
			}
		}
		*value = config;
	} else if (gicd_route_access(offset, size, &shift, &intid)) {
		uint64_t route = gicv3_affinity_to_irouter(
			state->spi_route[intid]);

		*value = gicv3_spi_accessible(state, intid) ?
			 ((route >> shift) & gicv3_access_mask(size)) : 0ULL;
	} else if ((size != sizeof(uint32_t)) ||
		   !gicv3_id_read(offset, GICV3_VIRT_PIDR0_DIST,
				  value)) {
		handled = false;
	} else {
		/* ID read succeeded. */
	}
out:
	k_spin_unlock(&state->lock, key);

	return handled;
}

/* Return only the bits that still need a software active latch. */
static uint32_t merge_active_lrs(struct gicv3_cpuif_state *state, uint32_t base,
				 uint32_t mask)
{
	for (size_t slot = 0U; slot < state->lr_count; slot++) {
		uint64_t *lr = &state->ich_lr_el2[slot];
		uint32_t bit = gicv3_lr_vintid(*lr) - base;

		if (((*lr & ICH_LR_EL2_STATE_MASK) == 0ULL) ||
		    (bit >= 32U) || ((mask & gicv3_bit32(bit)) == 0U)) {
			continue;
		}
		if ((*lr & ICH_LR_EL2_HW) == 0ULL) {
			*lr |= ICH_LR_EL2_STATE_ACTIVE;
		}
		mask &= ~gicv3_bit32(bit);
	}
	return mask;
}

static bool resident_lr_in_range(const struct gicv3_state *gic, uint32_t first, size_t count)
{
	for (uint32_t cpu = 0U; cpu < gic->cpu_count; cpu++) {
		const struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, cpu)->cpuif;

		if (!state->resident) {
			continue;
		}
		/* A Guest can change LR state but cannot introduce a new INTID. */
		for (size_t slot = 0U; slot < state->lr_count; slot++) {
			uint64_t lr = state->loaded_lr_el2[slot];
			uint32_t irq = gicv3_lr_vintid(lr);

			if ((lr & ICH_LR_EL2_STATE_MASK) != 0U && irq >= first &&
			    irq - first < count) {
				return true;
			}
		}
	}
	return false;
}

static bool gicd_write_without_sync(const struct gicv3_state *state, uint32_t offset,
				    size_t size)
{
	size_t index;

	if (state->sync_owner >= 0) {
		return false;
	}
	/* Setting enable bits cannot retract an interrupt already in a live LR. */
	if (gicd_private_bank_reg(offset, size) ||
	    gicd_spi_word(offset, GIC_DIST_IGROUPR, size, &index) ||
	    gicd_spi_word(offset, GIC_DIST_IGROUPMODR, size, &index) ||
	    gicd_spi_word(offset, GIC_DIST_ISENABLER, size, &index)) {
		return true;
	}
	if (gicd_spi_config_word(offset, size, &index)) {
		return !resident_lr_in_range(state, (uint32_t)index * GIC_NUM_CFG_PER_REG,
					     GIC_NUM_CFG_PER_REG);
	}
	if (offset >= GIC_DIST_IPRIORITYR + GICV3_VIRT_SPI_BASE &&
	    offset + size <= GIC_DIST_IPRIORITYR + GICV3_VIRT_MAX_INTID) {
		return !resident_lr_in_range(state, offset - GIC_DIST_IPRIORITYR, size);
	}
	return false;
}

static bool gicd_mmio_write(struct gicv3_virt_state *gic, uint32_t offset, size_t size,
			    uint64_t value, bool without_sync)
{
	struct gicv3_state *state;
	k_spinlock_key_t key;
	uint32_t shift;
	uint32_t intid;
	size_t index;
	bool handled = true;

	if (!gicv3_mmio_access_size_valid(size)) {
		return false;
	}

	state = gicv3_data(gic);
	key = k_spin_lock(&state->lock);
	if (without_sync && !gicd_write_without_sync(state, offset, size)) {
		handled = false;
		goto out;
	}
	if ((offset == GIC_DIST_CTLR) && (size == sizeof(uint32_t))) {
		/*
		 * A live LR on a resident vCPU cannot be retracted, so
		 * disabling the Group 1 view must wait until every vCPU has
		 * saved its interface.
		 */
		if (gicv3_any_resident(state)) {
			handled = false;
			goto out;
		}
		/*
		 * Single-security-state Host: the Guest sees ARE_NS set and DS
		 * clear.  Group 0 is not part of the contract, so only the
		 * Group 1 Non-secure enable is writable.
		 */
		state->gicd_ctlr = (uint32_t)value & GICV3_VIRT_DISTRIBUTOR_ENABLE;
		gicv3_spi_physical_sync_locked(state);
		if ((state->gicd_ctlr & GICV3_VIRT_DISTRIBUTOR_ENABLE) == 0U) {
			/*
			 * Disabling the Group 1 distributor view must retract
			 * every saved pending delivery so the Guest cannot
			 * receive it after an EOI.
			 */
			for (uint32_t cpu = 0U; (size_t)cpu < state->cpu_count; cpu++) {
				gicv3_unqueue_cpu_pending_locked(state, cpu);
			}
		}
	} else if ((offset == GIC_DIST_STATUSR) &&
		   (size == sizeof(uint32_t))) {
		/* No error status is recorded, so the register stays RAZ/WI. */
	} else if ((offset >= GICD_LPI_BASE) && (offset < GICD_LPI_END) &&
		   (size == sizeof(uint32_t))) {
		/* LPI registers are RAZ/WI. */
	} else if (gicd_private_bank_reg(offset, size)) {
		/* With ARE_NS enabled, distributor bank 0 (SGIs/PPIs) is RAZ/WI. */
	} else if (gicd_spi_word(offset, (uint32_t)GIC_DIST_IGROUPR, size, &index) ||
		   gicd_spi_word(offset, (uint32_t)GIC_DIST_IGROUPMODR, size, &index)) {
		/*
		 * Physical SPIs stay in Host Group 1.  With DS=0 the
		 * Non-secure view is read-only, so group writes are ignored.
		 */
	} else if (gicd_spi_word(offset, (uint32_t)GIC_DIST_ISENABLER, size, &index)) {
		state->spi_enable[index] |= (uint32_t)value &
					    spi_accessible_mask(state, index);
		gicv3_spi_physical_sync_locked(state);
	} else if (gicd_spi_word(offset, (uint32_t)GIC_DIST_ICENABLER, size, &index)) {
		uint32_t mask;
		uint32_t base_irq;

		/*
		 * The hardware LR does not consult software enable, so loaded
		 * pending interrupts must be saved before the Guest disables them.
		 */
		if (gicv3_any_resident(state)) {
			handled = false;
			goto out;
		}
		mask = (uint32_t)value & spi_accessible_mask(state, index);
		base_irq = GICV3_VIRT_SPI_BASE + ((uint32_t)index * 32U);

		state->spi_enable[index] &= ~mask;
		gicv3_unqueue_pending_word_locked(state, 0U, base_irq, mask);
		gicv3_spi_physical_sync_locked(state);
	} else if (gicd_spi_word(offset, (uint32_t)GIC_DIST_ISPENDR, size, &index)) {
		uint32_t mask = (uint32_t)value & spi_accessible_mask(state, index);
		uint32_t shadow;
		uint32_t promoted;
		uint32_t base_irq = GICV3_VIRT_SPI_BASE + ((uint32_t)index * 32U);

		/*
		 * A resident vCPU owns the live list registers; software
		 * pending writes must wait for a save so they cannot create a
		 * duplicate instance next to an in-flight delivery.
		 */
		if (gicv3_any_resident(state)) {
			handled = false;
			goto out;
		}
		/*
		 * A physically backed SPI pends in the physical distributor
		 * until the Host acknowledges it; only its virtual counterpart
		 * enters the software shadow state directly.
		 */
		shadow = state->physical ? (mask & ~state->spi_owned[index]) : mask;
		promoted = gicv3_promote_pending_word_locked(state, 0U,
							     base_irq, shadow);
		state->spi_pending[index] |= shadow & ~promoted;
		gicv3_spi_update_words(state, index);
		gicv3_spi_physical_set_pending_word_locked(state, index, mask);
	} else if (gicd_spi_word(offset, (uint32_t)GIC_DIST_ICPENDR, size, &index)) {
		uint32_t mask;
		uint32_t base_irq;

		if (gicv3_any_resident(state)) {
			handled = false;
			goto out;
		}
		mask = (uint32_t)value & spi_accessible_mask(state, index);
		base_irq = GICV3_VIRT_SPI_BASE + ((uint32_t)index * 32U);

		gicv3_spi_physical_clear_pending_word_locked(state, index, mask);
		/* Complete the physical clear before ICC_DIR can allow another ACK. */
		barrier_dsync_fence_full();
		gicv3_clear_pending_word_locked(state, 0U, base_irq, mask);
	} else if (gicd_spi_word(offset, (uint32_t)GIC_DIST_ISACTIVER, size, &index)) {
		uint32_t mask;
		uint32_t remaining;
		uint32_t base;

		if (gicv3_any_resident(state)) {
			handled = false;
			goto out;
		}
		mask = (uint32_t)value & spi_accessible_mask(state, index);
		remaining = mask;
		base = GICV3_VIRT_SPI_BASE + ((uint32_t)index * 32U);

		for (uint32_t cpu = 0U; (cpu < state->cpu_count) && (remaining != 0U); cpu++) {
			remaining = merge_active_lrs(&gicv3_cpu_data(state, cpu)->cpuif,
						     base, remaining);
		}
		state->spi_active[index] |= remaining;
		gicv3_spi_update_words(state, index);
		if (state->physical) {
			state->spi_phys_active[index] |= mask & state->spi_owned[index];
		}
		gicv3_spi_physical_set_active_word_locked(state, index, mask);
	} else if (gicd_spi_word(offset, (uint32_t)GIC_DIST_ICACTIVER, size, &index)) {
		uint32_t mask;
		uint32_t base_irq;

		if (gicv3_any_resident(state)) {
			handled = false;
			goto out;
		}
		mask = (uint32_t)value & spi_accessible_mask(state, index);
		base_irq = GICV3_VIRT_SPI_BASE + ((uint32_t)index * 32U);

		gicv3_clear_active_word_locked(state, 0U, base_irq, mask);
	} else if (gicv3_priority_write(state->spi_priority,
					GICV3_VIRT_MAX_INTID,
					offset, size, value, state->prio_mask)) {
		/*
		 * Guest priority writes only update virtual shadow state and
		 * LR injection; physical GICD_IPRIORITYR stays at the Host
		 * spi_init_priority so a Guest cannot preempt Host ISRs.
		 */
	} else if (gicd_spi_config_word(offset, size, &index)) {
		if (!without_sync && gicv3_any_resident(state)) {
			handled = false;
			goto out;
		}
		for (uint32_t bit = 0U; bit < (uint32_t)GIC_NUM_CFG_PER_REG; bit++) {
			uint32_t cfg_intid = ((uint32_t)index * (uint32_t)GIC_NUM_CFG_PER_REG) +
					     bit;
			uint8_t new_cfg;

			if ((cfg_intid >= GICV3_VIRT_MAX_INTID) ||
			    !gicv3_spi_accessible(state, cfg_intid)) {
				continue;
			}
			/*
			 * An owned SPI keeps the validated physical trigger
			 * mode, so Guest writes cannot turn a level passthrough
			 * into an edge interrupt.
			 */
			if (gicv3_spi_owned(state, cfg_intid)) {
				continue;
			}
			new_cfg = (uint8_t)(((uint32_t)value >> (bit * 2U)) &
					    (uint32_t)GICD_ICFGR_MASK);
			if (new_cfg != state->spi_config[cfg_intid]) {
				gicv3_unqueue_pending_lr_locked(state, 0U,
								cfg_intid);
				state->spi_config[cfg_intid] = new_cfg;
			}
		}
	} else if (gicd_route_access(offset, size, &shift, &intid)) {
		const uint64_t route_mask = GENMASK64(39, 32) |
					    GENMASK64(23, 0);
		uint64_t mask = gicv3_access_mask(size) << shift;
		uint64_t raw = value << shift;
		uint64_t arch = gicv3_affinity_to_irouter(
			state->spi_route[intid]);
		uint64_t route;
		int32_t vcpu;

		arch = (arch & ~mask) | (raw & mask & route_mask);
		if ((raw & BIT64(31)) != 0ULL) {
			/* IRM selects the VM boot vCPU. */
			route = gicv3_cpu_data(state, state->boot_cpu)->affinity;
		} else {
			route = gicv3_irouter_to_affinity(arch);
		}
		vcpu = gicv3_affinity_to_vcpu_locked(state, route);
		if (gicv3_spi_accessible(state, intid) && (vcpu >= 0)) {
			state->spi_route[intid] = route;
			if (gicv3_spi_owned(state, intid)) {
				gicv3_spi_physical_configure_locked(state, intid);
				if (state->route_cb != NULL) {
					state->route_cb(intid, (uint32_t)vcpu,
							state->route_user_data);
				}
			}
		}
	} else {
		handled = false;
	}
out:
	k_spin_unlock(&state->lock, key);

	return handled;
}

bool gicv3_virt_gicd_mmio_write(struct gicv3_virt_state *gic, uint32_t offset, size_t size,
				uint64_t value)
{
	return gicd_mmio_write(gic, offset, size, value, false);
}

bool gicv3_virt_gicd_mmio_try_write(struct gicv3_virt_state *gic, uint32_t offset, size_t size,
				    uint64_t value)
{
	return gicd_mmio_write(gic, offset, size, value, true);
}

static bool typer_read(uint64_t typer, uint32_t offset, size_t size,
		       uint64_t *value)
{
	uint32_t relative;

	if (!gicv3_mmio_access_size_valid(size) ||
	    (offset < (uint32_t)GICR_TYPER)) {
		return false;
	}

	relative = offset - (uint32_t)GICR_TYPER;
	if (((size_t)relative >= sizeof(uint64_t)) ||
	    (size > (sizeof(uint64_t) - (size_t)relative))) {
		return false;
	}

	*value = (typer >> (relative * 8U)) & gicv3_access_mask(size);
	return true;
}

static uint32_t pending_spi_word(struct gicv3_state *gic, size_t word)
{
	uint32_t pending = gic->spi_pending[word];
	uint32_t base_irq = GICV3_VIRT_SPI_BASE + ((uint32_t)word * 32U);
	uint32_t level_bits = gic->spi_level[word];

	if (gic->physical) {
		/*
		 * A Guest-asserted physical SPI waits in the distributor until
		 * the Host acknowledges it, so mirror the hardware pending
		 * state instead of only the software shadow bits.
		 */
		pending |= gicv3_spi_physical_pending_word_locked(gic, word);
	}

	while (level_bits != 0U) {
		uint32_t bit = (uint32_t)find_lsb_set(level_bits) - 1U;
		uint32_t intid = base_irq + bit;

		level_bits &= level_bits - 1U;
		/*
		 * An edge-triggered SPI is pending only while its latched
		 * software bit is set: holding the line high must not make it
		 * pending again after completion or an explicit ICPENDR.
		 */
		if ((intid < GICV3_VIRT_MAX_INTID) && !gicv3_spi_is_edge(gic, intid)) {
			pending |= gicv3_bit32(bit);
		}
	}

	for (uint32_t cpu = 0U; (size_t)cpu < gic->cpu_count; cpu++) {
		const struct gicv3_cpuif_state *state =
			&gicv3_cpu_data(gic, cpu)->cpuif;

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t lr = state->ich_lr_el2[slot];
			uint32_t intid;

			if ((lr & ICH_LR_EL2_STATE_PENDING) == 0ULL) {
				continue;
			}
			intid = gicv3_lr_vintid(lr);
			if ((intid >= base_irq) && (intid < (base_irq + 32U))) {
				pending |= gicv3_bit32(intid - base_irq);
			}
		}
	}
	return pending & spi_accessible_mask(gic, word);
}

static uint32_t active_spi_word(struct gicv3_state *gic, size_t word)
{
	uint32_t active = gic->spi_active[word];
	uint32_t base_irq = GICV3_VIRT_SPI_BASE + ((uint32_t)word * 32U);

	for (uint32_t cpu = 0U; (size_t)cpu < gic->cpu_count; cpu++) {
		const struct gicv3_cpuif_state *state =
			&gicv3_cpu_data(gic, cpu)->cpuif;

		for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
			uint64_t lr = state->ich_lr_el2[slot];
			uint32_t intid;

			if ((lr & ICH_LR_EL2_STATE_ACTIVE) == 0ULL) {
				continue;
			}
			intid = gicv3_lr_vintid(lr);
			if ((intid >= base_irq) && (intid < (base_irq + 32U))) {
				active |= gicv3_bit32(intid - base_irq);
			}
		}
	}

	return active & spi_accessible_mask(gic, word);
}

static uint32_t pending_bank_word(const struct gicv3_state *gic,
				  uint32_t cpu)
{
	const struct gicv3_irq_bank *irqs = &gicv3_cpu_data(gic, cpu)->private;
	const struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, cpu)->cpuif;
	uint32_t pending = irqs->pending | irqs->level;

	for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
		uint64_t lr = state->ich_lr_el2[slot];
		uint32_t irq = gicv3_lr_vintid(lr);

		if (((lr & ICH_LR_EL2_STATE_PENDING) != 0ULL) && (irq < 32U)) {
			pending |= gicv3_bit32(irq);
		}
	}
	return pending & gicv3_deliverable_bank_mask(gic);
}

static uint32_t active_bank_word(const struct gicv3_state *gic,
				 uint32_t cpu)
{
	const struct gicv3_irq_bank *irqs = &gicv3_cpu_data(gic, cpu)->private;
	const struct gicv3_cpuif_state *state = &gicv3_cpu_data(gic, cpu)->cpuif;
	uint32_t active = irqs->active;

	for (size_t slot = 0U; slot < (size_t)state->lr_count; slot++) {
		uint64_t lr = state->ich_lr_el2[slot];
		uint32_t irq = gicv3_lr_vintid(lr);

		if (((lr & ICH_LR_EL2_STATE_ACTIVE) != 0ULL) && (irq < 32U)) {
			active |= gicv3_bit32(irq);
		}
	}

	return active & gicv3_deliverable_bank_mask(gic);
}

static bool bank_priority_write(const struct gicv3_state *gic,
				struct gicv3_irq_bank *irqs,
				uint32_t offset, size_t size, uint64_t value)
{
	uint32_t relative;

	if (!gicv3_mmio_access_size_valid(size) ||
	    (offset < (uint32_t)GIC_DIST_IPRIORITYR)) {
		return false;
	}
	relative = offset - (uint32_t)GIC_DIST_IPRIORITYR;
	if ((relative >= 32U) || (size > ((size_t)32U - (size_t)relative))) {
		return false;
	}
	for (size_t index = 0U; index < size; index++) {
		uint32_t irq = relative + (uint32_t)index;

		if (!gicv3_irq_is_deliverable(gic, irq)) {
			continue;
		}
		irqs->priority[irq] =
			(uint8_t)(value >> ((uint32_t)index * 8U)) & gic->prio_mask;
	}
	return true;
}

static bool bank_read(struct gicv3_state *gic, uint32_t cpu,
		      uint32_t offset, size_t size, uint64_t *value)
{
	struct gicv3_irq_bank *irqs = &gicv3_cpu_data(gic, cpu)->private;
	size_t index;

	if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_IGROUPR,
			   1U, size, &index)) {
		*value = UINT32_MAX;
	} else if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_IGROUPMODR,
				  1U, size, &index)) {
		*value = 0ULL;
	} else if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_ISENABLER,
				  1U, size, &index) ||
		   gicv3_reg_word(offset, (uint32_t)GIC_DIST_ICENABLER,
				  1U, size, &index)) {
		*value = irqs->enable & gicv3_deliverable_bank_mask(gic);
	} else if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_ISPENDR,
				  1U, size, &index) ||
		   gicv3_reg_word(offset, (uint32_t)GIC_DIST_ICPENDR,
				  1U, size, &index)) {
		/* Loaded pending interrupts are only visible after a save. */
		if (gicv3_any_resident(gic)) {
			return false;
		}
		*value = pending_bank_word(gic, cpu);
	} else if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_ISACTIVER,
				  1U, size, &index) ||
		   gicv3_reg_word(offset, (uint32_t)GIC_DIST_ICACTIVER,
				  1U, size, &index)) {
		if (gicv3_any_resident(gic)) {
			return false;
		}
		*value = active_bank_word(gic, cpu);
	} else if (gicv3_priority_read(irqs->priority, 32U,
				       offset, size, value)) {
		/* Undeliverable private interrupts read as zero. */
		for (size_t byte = 0U; byte < size; byte++) {
			uint32_t irq = (offset - (uint32_t)GIC_DIST_IPRIORITYR) +
				       (uint32_t)byte;

			if (!gicv3_irq_is_deliverable(gic, irq)) {
				*value &= ~(UINT64_C(0xff) << ((uint32_t)byte * 8U));
			}
		}
	} else if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_ICFGR,
				  2U, size, &index)) {
		*value = irqs->config[index] &
			 gicv3_deliverable_icfgr_mask(gic, index);
	} else {
		return false;
	}

	return true;
}

static bool bank_write(struct gicv3_state *gic, uint32_t cpu,
		       uint32_t offset, size_t size, uint64_t value,
		       uint32_t *cleared_ppis)
{
	struct gicv3_irq_bank *irqs = &gicv3_cpu_data(gic, cpu)->private;
	uint32_t mask = (uint32_t)value & gicv3_deliverable_bank_mask(gic);
	size_t index;

	if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_IGROUPR,
			   1U, size, &index) ||
	    gicv3_reg_word(offset, (uint32_t)GIC_DIST_IGROUPMODR,
			   1U, size, &index)) {
		return true;
	}
	if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_ISENABLER,
			   1U, size, &index)) {
		irqs->enable |= mask;
		return true;
	}
	if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_ICENABLER,
			   1U, size, &index)) {
		/*
		 * The hardware LR does not consult software enable, so loaded
		 * pending interrupts must be saved before the Guest disables them.
		 */
		if (gicv3_any_resident(gic)) {
			return false;
		}
		irqs->enable &= ~mask;
		gicv3_unqueue_pending_word_locked(gic, cpu, 0U, mask);
		return true;
	}
	if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_ISPENDR,
			   1U, size, &index)) {
		uint32_t promoted;

		if (gicv3_any_resident(gic)) {
			return false;
		}
		/*
		 * A saved pending LR already owns the delivery.  Promote it
		 * instead of queueing a duplicate software pending bit.
		 */
		promoted = gicv3_promote_pending_word_locked(gic, cpu, 0U, mask);
		irqs->pending |= mask & ~promoted;
		return true;
	}
	if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_ICPENDR,
			   1U, size, &index)) {
		if (gicv3_any_resident(gic)) {
			return false;
		}
		gicv3_clear_pending_word_locked(gic, cpu, 0U, mask);
		if (cleared_ppis != NULL) {
			*cleared_ppis |= mask;
		}
		return true;
	}
	if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_ISACTIVER,
			   1U, size, &index)) {
		if (gicv3_any_resident(gic)) {
			return false;
		}
		irqs->active |= merge_active_lrs(&gicv3_cpu_data(gic, cpu)->cpuif, 0U, mask);
		return true;
	}
	if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_ICACTIVER,
			   1U, size, &index)) {
		if (gicv3_any_resident(gic)) {
			return false;
		}
		gicv3_clear_active_word_locked(gic, cpu, 0U, mask);
		return true;
	}
	if (bank_priority_write(gic, irqs, offset, size, value)) {
		return true;
	}
	if (gicv3_reg_word(offset, (uint32_t)GIC_DIST_ICFGR,
			   2U, size, &index)) {
		/*
		 * This controller models level-triggered PPIs. Keep the trigger
		 * configuration read-only at the reset value.
		 */
		return true;
	}

	return false;
}

bool gicv3_virt_gicr_mmio_read(struct gicv3_virt_state *gic,
			       uint32_t offset, size_t size,
			       uint64_t *value)
{
	struct gicv3_state *state = gicv3_data(gic);
	struct gicv3_cpu_state *cpu;
	uint32_t index = offset / GICV3_VIRT_GICR_FRAME_SIZE;
	k_spinlock_key_t key;
	uint64_t typer;
	bool handled = true;

	if (!gicv3_mmio_access_size_valid(size) || ((size_t)index >= state->cpu_count)) {
		return false;
	}

	cpu = gicv3_cpu_data(state, index);
	offset %= GICV3_VIRT_GICR_FRAME_SIZE;
	typer = ((cpu->affinity & GENMASK64(23, 0)) |
		 ((cpu->affinity >> 8U) & GENMASK64(31, 24))) <<
		GICV3_VIRT_REDIST_TYPER_AFFINITY_SHIFT;
	typer |= (uint64_t)index << (uint32_t)GICR_TYPER_PROCESSOR_NUMBER_SHIFT;
	if (((size_t)index + 1U) == state->cpu_count) {
		typer |= GICV3_VIRT_REDIST_TYPER_LAST;
	}
	key = k_spin_lock(&state->lock);
	if ((offset == (uint32_t)GICR_CTLR) &&
	    (size == sizeof(uint32_t))) {
		*value = cpu->gicr_ctlr;
	} else if ((offset == (uint32_t)GICR_IIDR) &&
		   (size == sizeof(uint32_t))) {
		*value = GICV3_VIRT_IIDR;
	} else if (typer_read(typer, offset, size, value)) {
		handled = true;
	} else if (((offset == (uint32_t)GICR_STATUSR) ||
		    (offset == (uint32_t)GICR_PWRR)) &&
		   (size == sizeof(uint32_t))) {
		*value = 0ULL;
	} else if ((size == sizeof(uint32_t)) &&
		   gicv3_id_read(offset, GICV3_VIRT_PIDR0_REDIST,
				 value)) {
		handled = true;
	} else if ((offset == (uint32_t)GICR_WAKER) &&
		   (size == sizeof(uint32_t))) {
		*value = cpu->gicr_waker;
	} else if (((offset == (uint32_t)GICR_PROPBASER) ||
		    (offset == (uint32_t)GICR_PENDBASER)) &&
		   ((size == sizeof(uint32_t)) || (size == sizeof(uint64_t)))) {
		*value = 0ULL;
	} else if ((offset < GICV3_VIRT_GICR_SGI_BASE) ||
		   !bank_read(state, index, offset - GICV3_VIRT_GICR_SGI_BASE,
			      size, value)) {
		handled = false;
	} else {
		/* Bank read succeeded. */
	}
	k_spin_unlock(&state->lock, key);

	return handled;
}

bool gicv3_virt_gicr_mmio_write(struct gicv3_virt_state *gic,
				uint32_t offset, size_t size,
				uint64_t value,
				uint32_t *cleared_ppis)
{
	struct gicv3_state *state = gicv3_data(gic);
	struct gicv3_cpu_state *cpu;
	uint32_t index = offset / GICV3_VIRT_GICR_FRAME_SIZE;
	k_spinlock_key_t key;
	uint32_t cleared = 0U;
	bool handled = true;

	if (!gicv3_mmio_access_size_valid(size) || ((size_t)index >= state->cpu_count)) {
		return false;
	}

	cpu = gicv3_cpu_data(state, index);
	offset %= GICV3_VIRT_GICR_FRAME_SIZE;
	key = k_spin_lock(&state->lock);
	if ((offset == (uint32_t)GICR_CTLR) &&
	    (size == sizeof(uint32_t))) {
		/*
		 * LPIs and direct LPI/DPG delivery are not modelled, and the
		 * remaining control bits are read-only status or RAZ/WI.  In
		 * particular RWP and UWP must never read back as set, or a
		 * Guest polling for write completion would spin forever.
		 */
		cpu->gicr_ctlr = 0U;
	} else if ((offset == (uint32_t)GICR_WAKER) &&
		   (size == sizeof(uint32_t))) {
		/*
		 * ChildrenAsleep follows ProcessorSleep because the virtual
		 * redistributor has no asynchronous children to quiesce.
		 */
		cpu->gicr_waker = (((uint32_t)value & (uint32_t)BIT(GICR_WAKER_PS)) != 0U) ?
				  GICV3_VIRT_WAKER_SLEEP_MASK : 0U;
	} else if (((offset == (uint32_t)GICR_STATUSR) ||
		    (offset == (uint32_t)GICR_PWRR)) &&
		   (size == sizeof(uint32_t))) {
		/* No error status is recorded, so the register stays RAZ/WI. */
		handled = true;
	} else if (((offset == (uint32_t)GICR_PROPBASER) ||
		    (offset == (uint32_t)GICR_PENDBASER)) &&
		   ((size == sizeof(uint32_t)) || (size == sizeof(uint64_t)))) {
		handled = true;
	} else if ((offset < GICV3_VIRT_GICR_SGI_BASE) ||
		   !bank_write(state, index, offset - GICV3_VIRT_GICR_SGI_BASE,
			       size, value, &cleared)) {
		handled = false;
	} else {
		/* Bank write succeeded. */
	}
	k_spin_unlock(&state->lock, key);

	if (cleared_ppis != NULL) {
		*cleared_ppis = cleared;
	}
	return handled;
}
