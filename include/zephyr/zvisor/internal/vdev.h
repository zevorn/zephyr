/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VDEV_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VDEV_H_

#include <stdbool.h>

#include <zephyr/sys/atomic.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/types.h>
#include <zephyr/zvisor/internal/vaddr.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

struct zvisor_vm;
struct zvisor_vcpu;
struct zvisor_vdev;

struct zvisor_vdev_window {
	const struct zvisor_vdev *vdev;
	uint32_t reg_index;
};

struct zvisor_vdev_api {
	const char *compatible;
	int (*create)(const struct zvisor_vm *vm, const struct zvisor_vdev *vdev, void **instance);
	void (*reset)(void *instance);
	void (*destroy)(void *instance);
	bool (*irq_pending)(void *instance);
	int (*read)(void *instance, const struct zvisor_vcpu *vcpu,
		    uint32_t reg_index, uint64_t offset, size_t width, uint64_t *value);
	int (*write)(void *instance, const struct zvisor_vcpu *vcpu,
		     uint32_t reg_index, uint64_t offset, size_t width, uint64_t value);
};

struct zvisor_vdev_backend {
	const char *compatible;
	const struct zvisor_vdev_api *api;
};

#define ZVISOR_VDEV_BACKEND_DEFINE(name, compat, backend_api)              \
	const STRUCT_SECTION_ITERABLE(zvisor_vdev_backend, name) = {       \
		.compatible = (compat),                                    \
		.api = (backend_api),                                      \
	}

int zvisor_vdev_registry_validate(void);

struct zvisor_vdev_config {
	uint32_t irq_type;
	uint32_t irq;
	uint8_t irq_priority;
	uint32_t irq_flags;
	bool has_irq;
};

struct zvisor_vdev_data {
	const struct zvisor_vdev_api *api;
	void *instance;
};

struct zvisor_vdev {
	const char *name;
	const char *compatible;
	const struct zvisor_vdev_config *config;
	struct zvisor_vdev_data *data;
};

static inline const struct zvisor_vdev_api *
zvisor_vdev_api(const struct zvisor_vdev *vdev)
{
	return (const struct zvisor_vdev_api *)(uintptr_t)atomic_ptr_get(
		(const atomic_ptr_t *)(uintptr_t)&vdev->data->api);
}

int zvisor_vdev_resolve_all(const struct zvisor_vm *vm);

struct zvisor_mmio_access {
	const struct zvisor_vcpu *vcpu;
	uint64_t gpa;
	size_t width;
	bool write;
	uint64_t value;
};

int zvisor_mmio_dispatch(const struct zvisor_vm *vm, struct zvisor_mmio_access *access);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VDEV_H_ */
