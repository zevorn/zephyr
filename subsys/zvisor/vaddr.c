/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/zvisor/internal/vaddr.h>

int zvisor_vaddr_region_hpa_get(const struct zvisor_vaddr_region *region, uint64_t *hpa)
{
	if (region->vdev_window != NULL) {
		return -ENOTSUP;
	}
	if (region->host.size == 0U) {
		return -EINVAL;
	}
	*hpa = region->host.base;
	return 0;
}

int zvisor_vaddr_lookup(const struct zvisor_vaddr *vaddr, uint64_t gpa,
			const struct zvisor_vaddr_region **region,
			uint64_t *offset)
{
	const struct zvisor_vaddr_config *config = vaddr->config;

	for (size_t i = 0U; i < config->region_count; i++) {
		uint64_t end;
		int ret = zvisor_range_end(config->regions[i].guest.base,
					   config->regions[i].guest.size, &end);

		if (ret != 0) {
			return ret;
		}
		if (gpa >= config->regions[i].guest.base && gpa <= end) {
			*region = &config->regions[i];
			*offset = gpa - config->regions[i].guest.base;
			return 0;
		}
	}

	return -ENOENT;
}
