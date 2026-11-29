/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ARM64 CPU virtualization primitives.
 */

#ifndef ZEPHYR_INCLUDE_ARCH_ARM64_ZVISOR_H_
#define ZEPHYR_INCLUDE_ARCH_ARM64_ZVISOR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

#if defined(CONFIG_ARM64_STAGE2)

/** Number of entries in a 4 KiB Stage-2 translation table. */
#define ARM64_STAGE2_XLAT_ENTRIES \
	(CONFIG_MMU_PAGE_SIZE / sizeof(uint64_t))

/**
 * Static ARM64 Stage-2 translation context.
 *
 * The caller owns the table storage, which must remain in boot-mapped RAM
 * throughout the context lifetime.
 */
struct arm64_stage2 {
	uint16_t vmid;
	uint8_t vmid_bits;
	bool finished;
	size_t table_used;
	size_t table_cap;
	uint64_t (*tables)[ARM64_STAGE2_XLAT_ENTRIES];
};

/** Define page-table storage for a Stage-2 context. */
#define ARM64_STAGE2_TABLES_DEFINE(name, count) \
	static uint64_t name[count][ARM64_STAGE2_XLAT_ENTRIES] __aligned(CONFIG_MMU_PAGE_SIZE)

/** Define a Stage-2 context with its own page-table storage. */
#define ARM64_STAGE2_DEFINE(name, count)                       \
	ARM64_STAGE2_TABLES_DEFINE(name##_tables, count);      \
	static struct arm64_stage2 name = {                    \
		.tables = name##_tables,                       \
		.table_cap = (count),                     \
	}

#endif /* CONFIG_ARM64_STAGE2 */

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ARCH_ARM64_ZVISOR_H_ */
