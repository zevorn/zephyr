/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/internal/vdev.h>
#include <zephyr/zvisor/zvisor.h>

#include "zvisor_internal.h"

LOG_MODULE_REGISTER(zvisor, CONFIG_ZVISOR_LOG_LEVEL);

enum zvisor_boot_state {
	ZVISOR_BOOT_UNINIT = 0,
	ZVISOR_BOOT_IN_PROGRESS = 1,
	ZVISOR_BOOT_DONE = 2,
};

static struct {
	atomic_t state;
	uint32_t host_mask;
	int vms_err;
	int start_err;
} zvisor_boot;

static int vms_status(void)
{
	return (atomic_get(&zvisor_boot.state) == ZVISOR_BOOT_DONE) ?
		zvisor_boot.vms_err : -EINPROGRESS;
}

uint32_t zvisor_host_cpu_mask_get(void)
{
	return vms_status() == 0 ? zvisor_boot.host_mask : 0U;
}

bool zvisor_vms_ready(void)
{
	return vms_status() == 0;
}

int zvisor_boot_status_get(void)
{
	if (atomic_get(&zvisor_boot.state) != ZVISOR_BOOT_DONE) {
		return -EINPROGRESS;
	}

	return (zvisor_boot.vms_err != 0) ? zvisor_boot.vms_err : zvisor_boot.start_err;
}

const struct zvisor_vm *zvisor_vm_get_by_id(uint32_t id)
{
	if (vms_status() != 0) {
		return NULL;
	}

	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		if (vm->config->id == id) {
			return vm;
		}
	}

	return NULL;
}

int zvisor_vm_foreach(zvisor_vm_foreach_cb_t cb, void *user_data)
{
	int ret;

	if (cb == NULL) {
		return -EINVAL;
	}

	ret = vms_status();
	if (ret != 0) {
		return ret;
	}

	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		ret = cb(vm, user_data);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

static int vms_load(void)
{
	const struct zvisor_vm *failed_vm = NULL;
	size_t count;
	int ret;

	STRUCT_SECTION_COUNT(zvisor_vm, &count);
	if (count > ZVISOR_STORAGE_VM_COUNT) {
		LOG_ERR("%zu VMs exceed static VM capacity", count);
		return -ENOSPC;
	}

	ret = zvisor_vdev_registry_validate();
	if (ret != 0) {
		LOG_ERR("vdev registry validation failed (%d)", ret);
		return ret;
	}

	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		ret = zvisor_vm_prepare(vm);
		if (ret != 0) {
			LOG_ERR("vm%" PRIu32 ": prepare failed (%d)",
				vm->config->id, ret);
			failed_vm = vm;
			goto err_rollback;
		}
		(void)atomic_set(&vm->data->managed, 1);
	}

	/* Freeze the scheduling policy before any vCPU thread can start. */
	ret = zvisor_cpu_init(&zvisor_boot.host_mask);
	if (ret != 0) {
		goto err_rollback;
	}

	return 0;

err_rollback:
	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		if (vm == failed_vm) {
			break;
		}
		(void)atomic_clear(&vm->data->managed);
		zvisor_vm_state_set(vm, ZVISOR_VM_STATE_UNSET);
	}

	return ret;
}

/*
 * Start every loaded VM. A failing VM is destroyed and skipped; autostart
 * fails only if cleanup itself fails or no VM could start.
 */
static int vms_auto_start(void)
{
	size_t started = 0U;
	int first_err = 0;

	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		int cleanup;
		int ret;

		ret = zvisor_vm_create_internal(vm);
		if (ret == 0) {
			ret = zvisor_vm_start_internal(vm);
		}
		if (ret == 0) {
			started++;
			continue;
		}

		LOG_ERR("vm%" PRIu32 ": auto-start failed (%d)",
			vm->config->id, ret);
		if (first_err == 0) {
			first_err = ret;
		}

		cleanup = zvisor_vm_destroy_internal(vm);
		if (cleanup != 0) {
			LOG_ERR("vm%" PRIu32 ": cleanup failed (%d)",
				vm->config->id, cleanup);
			return cleanup;
		}
	}

	if ((started == 0U) && (first_err != 0)) {
		return first_err;
	}

	LOG_INF("static VM set started: %zu VMs", started);
	return 0;
}

static int zvisor_init(void)
{
	int ret;

	if (!atomic_cas(&zvisor_boot.state, ZVISOR_BOOT_UNINIT,
			ZVISOR_BOOT_IN_PROGRESS)) {
		if (atomic_get(&zvisor_boot.state) == ZVISOR_BOOT_DONE) {
			return zvisor_boot_status_get();
		}
		return -EINPROGRESS;
	}

	LOG_DBG("Initializing %s backend", zvisor_arch_name_get());
	ret = zvisor_arch_init();
	if (ret != 0) {
		LOG_ERR("%s initialization failed (%d)",
			zvisor_arch_name_get(), ret);
		zvisor_boot.vms_err = ret;
		goto finish;
	}

	ret = vms_load();
	if (ret != 0) {
		zvisor_boot.vms_err = ret;
		goto finish;
	}

	if (IS_ENABLED(CONFIG_ZVISOR_AUTO_START)) {
		ret = vms_auto_start();
		zvisor_boot.start_err = ret;
	}

finish:
	if (zvisor_boot.vms_err == 0) {
		if (ret == 0) {
			zvisor_cpu_release(zvisor_boot.host_mask);
		} else {
			zvisor_cpu_abort(zvisor_boot.host_mask);
			if (zvisor_boot.host_mask != 0U) {
				zvisor_cpu_release(zvisor_boot.host_mask);
			}
		}
	}
	(void)atomic_set(&zvisor_boot.state, ZVISOR_BOOT_DONE);

	if (ret != 0) {
		LOG_ERR("initialization failed (%d)", ret);
	}

	return ret;
}

SYS_INIT(zvisor_init, SMP, CONFIG_ZVISOR_SYS_INIT_PRIORITY);
