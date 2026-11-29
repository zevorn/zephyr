/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/sys/barrier.h>
#include <mmu.h>

#include "../mmu.h"
#include "stage2.h"

#define ARM64_STAGE2_BASE_XLAT_LEVEL \
	GET_BASE_XLAT_LEVEL(CONFIG_ARM64_PA_BITS)

#define ARM64_STAGE2_VTCR_SL0_SHIFT	6U

static inline uint64_t stage2_vtcr_sl0(uint32_t level)
{
	return (((uint64_t)2U - (uint64_t)level) << ARM64_STAGE2_VTCR_SL0_SHIFT);
}

/* Hardware Stage-2 descriptors encode table pointers as physical addresses. */
static inline uint64_t table_hpa(uint64_t *table)
{
	return (uint64_t)K_MEM_BOOT_VIRT_TO_PHYS(table);
}

static uint64_t *stage2_alloc_table(struct arm64_stage2 *stage2)
{
	uint64_t *table;

	if (stage2->tables == NULL || stage2->table_used >= stage2->table_cap) {
		return NULL;
	}

	table = stage2->tables[stage2->table_used++];
	(void)memset(table, 0, CONFIG_MMU_PAGE_SIZE);

	return table;
}

static void stage2_metadata_clear(struct arm64_stage2 *stage2)
{
	uint64_t (*tables)[ARM64_STAGE2_XLAT_ENTRIES] = stage2->tables;
	size_t capacity = stage2->table_cap;

	(void)memset(stage2, 0, sizeof(*stage2));
	stage2->tables = tables;
	stage2->table_cap = capacity;
}

static uint64_t stage2_vtcr(const struct arm64_stage2 *stage2)
{
	uint64_t vtcr = VTCR_EL2_RES1 | TCR_T0SZ(CONFIG_ARM64_PA_BITS) |
			stage2_vtcr_sl0(ARM64_STAGE2_BASE_XLAT_LEVEL) |
			TCR_IRGN_WBWA | TCR_ORGN_WBWA | TCR_SHARED_INNER |
			TCR_TG0_4K | (TCR_PS_BITS << TCR_EL2_PS_SHIFT);

	if (stage2->vmid_bits == 16U) {
		vtcr |= VTCR_EL2_VS;
	}

	return vtcr;
}

static uint64_t stage2_vttbr(const struct arm64_stage2 *stage2)
{
	return ((uint64_t)stage2->vmid << TTBR_ASID_SHIFT) |
	       table_hpa(stage2->tables[0]);
}

static int stage2_invalidate_all(const struct arm64_stage2 *stage2)
{
	uint64_t daif;
	uint64_t host_vtcr;
	uint64_t host_vttbr;

	if (GET_EL(read_currentel()) != (uint64_t)MODE_EL2) {
		return -ENOTSUP;
	}

	daif = read_daif();
	host_vtcr = read_vtcr_el2();
	host_vttbr = read_vttbr_el2();

	disable_debug_exceptions();
	disable_serror_exceptions();
	disable_irq();
	disable_fiq();

	write_vtcr_el2(stage2_vtcr(stage2));
	write_vttbr_el2(stage2_vttbr(stage2));
	barrier_isync_fence_full();
	__asm__ volatile("dsb ishst\n"
			 "tlbi vmalls12e1is\n"
			 "dsb ish\n"
			 "isb\n"
			 : : : "memory");
	write_vtcr_el2(host_vtcr);
	write_vttbr_el2(host_vttbr);
	barrier_isync_fence_full();
	write_daif(daif);

	return 0;
}

void arm64_stage2_clear(struct arm64_stage2 *stage2)
{
	if (stage2 == NULL) {
		return;
	}

	if (stage2->finished && GET_EL(read_currentel()) == (uint64_t)MODE_EL2) {
		(void)stage2_invalidate_all(stage2);
	}

	stage2_metadata_clear(stage2);
	barrier_dsync_fence_full();
}

uint8_t arm64_vmid_bits(void)
{
	uint64_t vmid_bits = (read_id_aa64mmfr1_el1() >>
				      ID_AA64MMFR1_VMIDBITS_SHIFT) &
			     ID_AA64MMFR1_VMIDBITS_MASK;

	return (vmid_bits == ID_AA64MMFR1_VMIDBITS_16) ? 16U : 8U;
}

int arm64_stage2_begin(
	struct arm64_stage2 *stage2, uint16_t vmid)
{
	uint8_t vmid_bits;

	if (stage2 == NULL || vmid == 0U || stage2->tables == NULL ||
	    stage2->table_cap == 0U) {
		return -EINVAL;
	}

	if (stage2->vmid != 0U) {
		return -EALREADY;
	}

	vmid_bits = arm64_vmid_bits();
	if (vmid_bits == 8U && vmid > UINT8_MAX) {
		return -ERANGE;
	}

	stage2_metadata_clear(stage2);
	stage2->vmid = vmid;
	stage2->vmid_bits = vmid_bits;

	if (stage2_alloc_table(stage2) == NULL) {
		arm64_stage2_clear(stage2);
		return -ENOSPC;
	}

	return 0;
}

static int stage2_cache_flush(void *address, size_t size)
{
	int ret = sys_cache_data_flush_range(address, size);

	/*
	 * An unavailable cache-maintenance API is accepted only for page-table
	 * memory declared hardware coherent. Every other error prevents
	 * finalization.
	 */
	if (ret == -ENOTSUP &&
	    IS_ENABLED(CONFIG_ARM64_STAGE2_COHERENT_MEMORY)) {
		return 0;
	}

	return ret;
}

int arm64_stage2_finish(struct arm64_stage2 *stage2)
{
	int ret;

	if (stage2 == NULL || stage2->vmid == 0U || stage2->table_used == 0U ||
	    stage2->finished) {
		return -EINVAL;
	}

	if (GET_EL(read_currentel()) != (uint64_t)MODE_EL2) {
		return -ENOTSUP;
	}

	for (size_t index = 0U; index < stage2->table_used; index++) {
		ret = stage2_cache_flush(stage2->tables[index],
					 CONFIG_MMU_PAGE_SIZE);
		if (ret != 0) {
			arm64_stage2_clear(stage2);
			return ret;
		}
	}

	barrier_dsync_fence_full();
	ret = stage2_invalidate_all(stage2);
	if (ret != 0) {
		arm64_stage2_clear(stage2);
		return ret;
	}

	stage2->finished = true;
	return 0;
}

int arm64_stage2_context_get(
	const struct arm64_stage2 *stage2,
	uint64_t *vtcr, uint64_t *vttbr)
{
	if (stage2 == NULL || vtcr == NULL || vttbr == NULL ||
	    !stage2->finished) {
		return -EINVAL;
	}

	*vtcr = stage2_vtcr(stage2);
	*vttbr = stage2_vttbr(stage2);

	return 0;
}
