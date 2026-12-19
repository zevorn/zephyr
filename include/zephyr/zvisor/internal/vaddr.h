/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VADDR_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VADDR_H_

#include <errno.h>
#include <stdbool.h>

#include <zephyr/sys/util_macro.h>
#include <zephyr/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

struct zvisor_vdev_window;

#define ZVISOR_REGION_PERM_READ  BIT(0)
#define ZVISOR_REGION_PERM_WRITE BIT(1)
#define ZVISOR_REGION_PERM_EXEC  BIT(2)

enum zvisor_region_type {
	ZVISOR_REGION_RAM,
	ZVISOR_REGION_MMIO_EMULATED,
	ZVISOR_REGION_MMIO_PASSTHROUGH,
};

struct zvisor_addr_range {
	uint64_t base;
	uint64_t size;
	uint32_t perm;
};

struct zvisor_vaddr_region {
	const char *name;
	enum zvisor_region_type type;
	struct zvisor_addr_range guest;
	struct zvisor_addr_range host;
	const struct zvisor_vdev_window *vdev_window;
	bool shareable;
};

struct zvisor_vaddr_config {
	const struct zvisor_vaddr_region *regions;
	size_t region_count;
};

struct zvisor_vaddr {
	const struct zvisor_vaddr_config *config;
};

int zvisor_vaddr_region_hpa_get(const struct zvisor_vaddr_region *region, uint64_t *hpa);

static inline int zvisor_range_end(uint64_t start, uint64_t size, uint64_t *end)
{
	if (size == 0U) {
		return -EINVAL;
	}
	if (size - 1U > UINT64_MAX - start) {
		return -ERANGE;
	}

	*end = start + size - 1U;
	return 0;
}

static inline int zvisor_range_disjoint(uint64_t a_start, uint64_t a_size,
					uint64_t b_start, uint64_t b_size,
					bool *disjoint)
{
	uint64_t a_end;
	uint64_t b_end;
	int ret;

	ret = zvisor_range_end(a_start, a_size, &a_end);
	if (ret != 0) {
		return ret;
	}
	ret = zvisor_range_end(b_start, b_size, &b_end);
	if (ret != 0) {
		return ret;
	}

	*disjoint = (a_end < b_start) || (b_end < a_start);
	return 0;
}

static inline int zvisor_region_subrange_hpa(const struct zvisor_vaddr_region *region,
					     uint64_t offset, uint64_t size,
					     uint64_t *hpa_out)
{
	uint64_t hpa;
	uint64_t target;
	uint64_t end;
	int ret;

	if (size == 0U) {
		return -EINVAL;
	}
	ret = zvisor_vaddr_region_hpa_get(region, &hpa);
	if (ret != 0) {
		return ret;
	}
	if ((offset >= region->guest.size) || (size > (region->guest.size - offset)) ||
	    (offset >= region->host.size) || (size > (region->host.size - offset)) ||
	    (hpa > (UINT64_MAX - offset))) {
		return -ERANGE;
	}

	target = hpa + offset;
	ret = zvisor_range_end(target, size, &end);
	if (ret != 0) {
		return ret;
	}
	if (hpa_out != NULL) {
		*hpa_out = target;
	}

	return 0;
}

int zvisor_vaddr_lookup(const struct zvisor_vaddr *vaddr,
			uint64_t gpa,
			const struct zvisor_vaddr_region **region,
			uint64_t *offset);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VADDR_H_ */
