/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_ARCH_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_ARCH_H_

#include <stdbool.h>

#include <zephyr/sys/clock.h>
#include <zephyr/toolchain.h>
#include <zephyr/types.h>

#if defined(CONFIG_ZVISOR)
#include <zephyr/sys/util.h>
#include <zephyr/zvisor_generated.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

#if defined(CONFIG_ZVISOR)
#define ZVISOR_STORAGE_VM_COUNT              MAX(ZVISOR_GENERATED_VM_COUNT, 1)
#define ZVISOR_STORAGE_VCPU_COUNT            MAX(ZVISOR_GENERATED_VCPU_COUNT, 1)
#define ZVISOR_STORAGE_MAX_VCPUS_PER_VM      MAX(ZVISOR_GENERATED_MAX_VCPUS_PER_VM, 1)
#define ZVISOR_STORAGE_MAX_PASSTHROUGH_PER_VM MAX(ZVISOR_GENERATED_MAX_PASSTHROUGH_PER_VM, 1)
#define ZVISOR_STORAGE_MAX_VIRQ_PER_VM       MAX(ZVISOR_GENERATED_MAX_VIRQ_PER_VM, 1)
#endif /* CONFIG_ZVISOR */

struct zvisor_vm;
struct zvisor_vm_arch;
struct zvisor_vcpu;
struct zvisor_vcpu_arch;
struct zvisor_vaddr_region;
struct zvisor_vcpu_boot;

enum zvisor_exit_reason {
	ZVISOR_EXIT_UNKNOWN,
	ZVISOR_EXIT_UNHANDLED_MMIO,
	ZVISOR_EXIT_WAIT,
	ZVISOR_EXIT_WAIT_EVENT,
	ZVISOR_EXIT_IRQ,
	ZVISOR_EXIT_ADDRESS_FAULT,
	ZVISOR_EXIT_ARCH_FAULT,
	ZVISOR_EXIT_CPU_OFF,
	ZVISOR_EXIT_SYSTEM_OFF,
	ZVISOR_EXIT_SYSTEM_RESET,
};

/* Platform initialization, CPU resolution and memory helpers. */
const char *zvisor_arch_name_get(void);
int zvisor_arch_init(void);
int zvisor_arch_cpu_phys_to_logical(uint64_t phys, unsigned int *cpu);
void zvisor_arch_cpu_kick(unsigned int cpu, bool reschedule);
int zvisor_arch_vcpu_entry_validate(uint64_t entry_gpa, uint64_t available);
int zvisor_arch_payload_copy(uint64_t destination_hpa, const void *source, size_t size);
int zvisor_arch_ram_clear(uint64_t destination_hpa, size_t size);

/* Architecture VM lifecycle hooks. */
int zvisor_arch_vm_map(const struct zvisor_vm *vm,
		       const struct zvisor_vaddr_region *regions,
		       size_t count);
int zvisor_arch_vm_create(const struct zvisor_vm *vm);
int zvisor_arch_vm_stop_timeout(const struct zvisor_vm *vm, k_timepoint_t deadline);
int zvisor_arch_vm_stop(const struct zvisor_vm *vm);
int zvisor_arch_vm_reset(const struct zvisor_vm *vm);
int zvisor_arch_vm_destroy(const struct zvisor_vm *vm);

#if defined(CONFIG_ZVISOR_ARM64)
void zvisor_arch_vm_stop_notify(const struct zvisor_vm *vm);
void zvisor_arch_vm_dev_irq_notify(const struct zvisor_vm *vm);
#else
static inline void zvisor_arch_vm_stop_notify(const struct zvisor_vm *vm)
{
	ARG_UNUSED(vm);
}

static inline void zvisor_arch_vm_dev_irq_notify(const struct zvisor_vm *vm)
{
	ARG_UNUSED(vm);
}
#endif

/* Architecture vCPU lifecycle and execution hooks. */
void zvisor_arch_vcpu_init(const struct zvisor_vcpu *vcpu);
int zvisor_arch_vcpu_reset(const struct zvisor_vcpu *vcpu,
			   const struct zvisor_vcpu_boot *boot);
int zvisor_arch_vcpu_run(const struct zvisor_vcpu *vcpu,
			 enum zvisor_exit_reason *reason);

/* State accessors and execution admission between core and architecture. */
struct zvisor_vm_arch *zvisor_vm_arch_data_get(const struct zvisor_vm *vm);
void zvisor_vm_arch_data_set(const struct zvisor_vm *vm, struct zvisor_vm_arch *arch);
struct zvisor_vcpu_arch *zvisor_vcpu_arch_data_get(const struct zvisor_vcpu *vcpu);
void zvisor_vcpu_arch_data_set(const struct zvisor_vcpu *vcpu, struct zvisor_vcpu_arch *arch);
unsigned int zvisor_vcpu_lcpu_get(const struct zvisor_vcpu *vcpu);

bool zvisor_arch_vcpu_stop_requested(const struct zvisor_vcpu *vcpu);
bool zvisor_arch_vcpu_entry_allowed(const struct zvisor_vcpu *vcpu);
bool zvisor_arch_vcpu_ipi_clear(const struct zvisor_vcpu *vcpu);
bool zvisor_vm_operation_begin(const struct zvisor_vm *vm);
void zvisor_vm_operation_end(const struct zvisor_vm *vm);

/* vCPU status snapshot captured under the lock. */
struct zvisor_vcpu_status {
	bool online;
	bool starting;
	bool vm_running;
	bool vm_stopping;
	bool vm_fault_pending;
};

typedef bool (*zvisor_vcpu_status_cb_t)(const struct zvisor_vcpu *vcpu,
					const struct zvisor_vcpu_status *status,
					void *user_data);

int zvisor_vm_vcpu_status_foreach(const struct zvisor_vm *vm,
				  zvisor_vcpu_status_cb_t cb,
				  void *user_data);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_ARCH_H_ */
