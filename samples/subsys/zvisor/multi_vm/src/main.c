/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/cache.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_backend.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/zvisor.h>
#include <zephyr/zvisor_generated.h>

#include "sample_status.h"

#define SAMPLE_STATUS_POLL_MS 10
#define SAMPLE_STATUS_TIMEOUT K_SECONDS(20)
#define SAMPLE_VM_SLOTS       MAX(ZVISOR_GENERATED_VM_COUNT, 1)

struct vm_observer {
	volatile struct zvisor_sample_status *status;
	uint32_t id;
	size_t vcpu_count;
	bool ready;
};

static struct vm_observer observers[SAMPLE_VM_SLOTS];
static size_t observer_count;
static size_t observer_vcpu_count;
static int observer_error;

static uintptr_t vm_ram_base(uint32_t id)
{
	if (id == 0U) {
		return DT_REG_ADDR(DT_NODELABEL(host_vm0_ram));
	}
	if (id == 1U) {
		return DT_REG_ADDR(DT_NODELABEL(host_vm1_ram));
	}
	return 0U;
}

static void observe_vm(const struct zvisor_vm *vm, void *user_data)
{
	struct zvisor_vm_status status;
	uintptr_t base;
	uint8_t *mapped;
	int ret;

	ARG_UNUSED(user_data);
	if (observer_error != 0) {
		return;
	}
	if (observer_count >= ARRAY_SIZE(observers)) {
		observer_error = -ENOSPC;
		return;
	}
	ret = zvisor_vm_status_get(vm, &status);
	if (ret != 0) {
		observer_error = ret;
		return;
	}
	base = vm_ram_base(status.id);
	if (base == 0U) {
		observer_error = -ENODEV;
		return;
	}
	k_mem_map_phys_bare(&mapped, base + SAMPLE_STATUS_OFFSET,
			    sizeof(struct zvisor_sample_status),
			    K_MEM_CACHE_WB | K_MEM_PERM_RW);
	observers[observer_count].status =
		(volatile struct zvisor_sample_status *)mapped;
	observers[observer_count].id = status.id;
	observers[observer_count].vcpu_count = status.vcpu_count;
	observers[observer_count].ready = false;
	observer_vcpu_count += status.vcpu_count;
	observer_count++;
}

static int wait_for_vms(void)
{
	k_timepoint_t deadline = sys_timepoint_calc(SAMPLE_STATUS_TIMEOUT);
	size_t ready = 0U;

	while (ready < observer_count) {
		for (size_t i = 0U; i < observer_count; i++) {
			struct vm_observer *observer = &observers[i];
			volatile struct zvisor_sample_status *status = observer->status;

			if (observer->ready) {
				continue;
			}
			(void)sys_cache_data_invd_range(
				(void *)status,
				ROUND_UP(sizeof(*status), CONFIG_DCACHE_LINE_SIZE));
			if (status->magic != SAMPLE_STATUS_MAGIC ||
			    status->ready_cpus != (uint32_t)observer->vcpu_count) {
				continue;
			}
			printk("VM%u: ZVisor Guest ready: %zu CPUs\n", observer->id,
			       observer->vcpu_count);
			observer->ready = true;
			ready++;
		}
		if (ready == observer_count) {
			break;
		}
		if (sys_timepoint_expired(deadline)) {
			for (size_t i = 0U; i < observer_count; i++) {
				if (!observers[i].ready) {
					printk("VM%u: Guest did not report %zu ready CPUs\n",
					       observers[i].id, observers[i].vcpu_count);
				}
			}
			return -ETIMEDOUT;
		}
		k_msleep(SAMPLE_STATUS_POLL_MS);
	}
	return 0;
}

static int start_host_shell(void)
{
	for (int i = 0; i < shell_backend_count_get(); i++) {
		const struct shell *sh = shell_backend_get((uint32_t)i);
		int ret;

		if (sh == NULL) {
			continue;
		}
		ret = shell_start(sh);
		if (ret != 0 && ret != -ENOTSUP) {
			return ret;
		}
	}
	return 0;
}

int main(void)
{
	int ret;

	ret = zvisor_boot_status_get();
	if (ret != 0) {
		printk("ZVisor initialization failed (%d)\n", ret);
		return ret;
	}

	ret = zvisor_vm_foreach(observe_vm, NULL);
	if (ret != 0 || observer_error != 0 || observer_count == 0U) {
		ret = ret != 0 ? ret : observer_error;
		if (ret == 0) {
			ret = -ENOENT;
		}
		printk("ZVisor VM discovery failed (%d)\n", ret);
		return ret;
	}

	ret = wait_for_vms();
	if (ret != 0) {
		return ret;
	}

	printk("ZVisor SMP sample ready: %zu VMs, %zu vCPUs\n", observer_count,
	       observer_vcpu_count);
	ret = start_host_shell();
	if (ret != 0) {
		printk("Host shell did not start (%d)\n", ret);
		return ret;
	}
	return 0;
}
