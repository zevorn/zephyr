/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/zvisor/zvisor.h>
#include <zephyr/zvisor_generated.h>

#include "zvisor_internal.h"

LOG_MODULE_REGISTER(zvisor_cpu, CONFIG_ZVISOR_LOG_LEVEL);

BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS <= 32,
	     "ZVisor CPU masks support at most 32 CPUs");

#if defined(CONFIG_TIMESLICING) && ZVISOR_GENERATED_VCPU_COUNT > 0
BUILD_ASSERT(CONFIG_TIMESLICE_SIZE == 0 ||
	     MIN(CONFIG_ZVISOR_VCPU_THREAD_PRIORITY, CONFIG_NUM_PREEMPT_PRIORITIES - 1) <
		     CONFIG_TIMESLICE_PRIORITY,
	     "Exclude vCPU threads from global time slicing");
#endif

int zvisor_cpu_init(uint32_t *hosts)
{
	static const uint64_t physical[] = {
		DT_FOREACH_CHILD_STATUS_OKAY_SEP(DT_PATH(cpus), DT_REG_ADDR, (,))
	};
	uint32_t online = 0U;
	uint32_t guests = 0U;

	for (size_t i = 0; i < ARRAY_SIZE(physical); i++) {
		unsigned int cpu;

		if (zvisor_arch_cpu_phys_to_logical(physical[i], &cpu) == 0 &&
		    cpu < CONFIG_MP_MAX_NUM_CPUS) {
			online |= BIT(cpu);
		}
	}
	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		for (size_t i = 0; i < vm->config->vcpu_count; i++) {
			unsigned int cpu = vm->config->vcpus[i].data->lcpu;

			if (cpu >= CONFIG_MP_MAX_NUM_CPUS || (online & BIT(cpu)) == 0U) {
				LOG_ERR("Guest CPU unavailable at partition handoff");
				return -ENODEV;
			}
			if (cpu == 0U) {
				LOG_ERR("Logical CPU 0 is reserved for Host");
				return -EBUSY;
			}
			if ((guests & BIT(cpu)) != 0U) {
				return -EINVAL;
			}
			guests |= BIT(cpu);
		}
	}
	*hosts = online & ~guests;
	return 0;
}

void zvisor_cpu_release(uint32_t hosts)
{
	ARG_UNUSED(hosts);
	zvisor_vcpu_threads_boot_complete();
}

void zvisor_cpu_abort(uint32_t hosts)
{
	ARG_UNUSED(hosts);
}

bool zvisor_cpu_handoff_aborted(void)
{
	return false;
}
