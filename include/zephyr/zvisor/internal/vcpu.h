/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VCPU_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VCPU_H_

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

struct zvisor_vm;
struct zvisor_vcpu_arch;

#define ZVISOR_LCPU_NONE           UINT_MAX
#define ZVISOR_VCPU_BOOT_ARG_COUNT 4U

struct zvisor_vcpu_boot {
	uint64_t entry_gpa;
	uint64_t args[ZVISOR_VCPU_BOOT_ARG_COUNT];
};

enum zvisor_vcpu_state {
	ZVISOR_VCPU_OFFLINE,
	ZVISOR_VCPU_RUNNING,
};

enum zvisor_vcpu_entry_state {
	ZVISOR_VCPU_ENTRY_CLOSED,
	ZVISOR_VCPU_ENTRY_ALLOWED,
	ZVISOR_VCPU_ENTRY_STOPPING,
};

struct zvisor_vcpu_config {
	uint64_t id;
	uint64_t pcpu;
};

struct zvisor_vcpu_data {
	struct zvisor_vcpu_arch *arch;
	bool starting;
	bool executing;
	unsigned int lcpu;
	atomic_t entry_state;
	atomic_t pending_kick;
	atomic_t waiting;
	enum zvisor_vcpu_state state;
	struct zvisor_vcpu_boot boot;
};

struct zvisor_vcpu {
	const struct zvisor_vm *vm;
	const struct zvisor_vcpu_config *config;
	struct zvisor_vcpu_data *data;
};

const struct zvisor_vcpu *zvisor_vcpu_get_by_id(const struct zvisor_vm *vm, uint64_t id);
size_t zvisor_vcpu_index_get(const struct zvisor_vcpu *vcpu);
int zvisor_vcpu_power_on(const struct zvisor_vcpu *vcpu, const struct zvisor_vcpu_boot *boot);
enum zvisor_vcpu_state zvisor_vcpu_state_get(const struct zvisor_vcpu *vcpu);
void zvisor_vcpu_wake(const struct zvisor_vcpu *vcpu);
bool zvisor_vcpu_is_active(const struct zvisor_vcpu *vcpu);

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VCPU_H_ */
