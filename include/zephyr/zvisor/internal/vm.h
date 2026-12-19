/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VM_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VM_H_

#include <stdbool.h>
#include <stddef.h>

#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/types.h>

#include <zephyr/zvisor/internal/vaddr.h>
#include <zephyr/zvisor/internal/vcpu.h>
#include <zephyr/zvisor/zvisor.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

struct zvisor_vdev;
struct zvisor_vm_arch;

struct zvisor_payload {
	const uint8_t *start;
	const uint8_t *end;
	uint64_t load_gpa;
};

struct zvisor_vm_vcpu_boot {
	const struct zvisor_vcpu *vcpu;
	struct zvisor_vcpu_boot params;
};

struct zvisor_passthrough {
	uint32_t host_irq_type;
	uint32_t host_irq;
	uint32_t guest_irq_type;
	uint32_t guest_irq;
	uint8_t priority;
};

struct zvisor_vm_config {
	uint32_t id;
	const struct zvisor_vcpu *vcpus;
	size_t vcpu_count;
	struct zvisor_vm_vcpu_boot boot;
	const struct zvisor_vdev *vdevs;
	size_t vdev_count;
	const struct zvisor_passthrough *passthroughs;
	size_t passthrough_count;
	const struct zvisor_vaddr *vaddr;
	struct zvisor_payload payload;
};

struct zvisor_vm_cpu {
	uint64_t pcpu;
	unsigned int lcpu;
};

enum zvisor_vm_power_action {
	ZVISOR_VM_POWER_NONE,
	ZVISOR_VM_POWER_OFF,
	ZVISOR_VM_POWER_RESET,
};

struct zvisor_vm_data {
	struct zvisor_vm_arch *arch;
	struct k_spinlock lock;
	struct k_mutex control_mutex;
	struct k_event fault_event;
	struct k_sem ops_drained;
	uint32_t active_ops;
	atomic_t managed;
	enum zvisor_vm_state state;
	enum zvisor_vm_power_action power_action;
	struct k_timer power_timer;
	k_timepoint_t power_deadline;
	bool stop_requested;
	bool fault_pending;
	struct zvisor_vm_cpu cpus[CONFIG_MP_MAX_NUM_CPUS];
	size_t cpu_count;
};

struct zvisor_vm {
	const struct zvisor_vm_config *config;
	struct zvisor_vm_data *data;
};

static inline size_t zvisor_vm_index_get(const struct zvisor_vm *vm)
{
	STRUCT_SECTION_START_EXTERN(zvisor_vm);

	return (size_t)(vm - STRUCT_SECTION_START(zvisor_vm));
}

void zvisor_vm_wake(const struct zvisor_vm *vm);
bool zvisor_vm_is_initialized(const struct zvisor_vm *vm);
enum zvisor_vm_state zvisor_vm_state_get(const struct zvisor_vm *vm);
const char *zvisor_vm_state_str(enum zvisor_vm_state state);
bool zvisor_vm_fault_pending(const struct zvisor_vm *vm);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VM_H_ */
