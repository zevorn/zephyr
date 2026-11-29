/*
 * Copyright 2020 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ARCH_ARM64_ARCH_INLINES_H
#define ZEPHYR_INCLUDE_ARCH_ARM64_ARCH_INLINES_H

#ifndef _ASMLANGUAGE

#include <zephyr/kernel_structs.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/arch/arm64/tpidrro_el0.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_ARCH_HAS_CUSTOM_CURRENT_IMPL
/* A register read cannot race with migration between a CPU lookup and load. */
static ALWAYS_INLINE struct k_thread *arch_current_thread(void)
{
	uintptr_t thread;

	/* The _current contract permits reusing this read. Code that needs an
	 * updated value before the context switch uses _raw_current instead.
	 */
	__asm__("mrs %0, tpidr_el1" : "=r"(thread));
	return (struct k_thread *)thread;
}

static ALWAYS_INLINE void arch_current_thread_set(struct k_thread *thread)
{
	/* The scheduler updates this CPU-local register with preemption disabled. */
	write_tpidr_el1((uintptr_t)thread);
}
#endif

int arch_cpu_phys_to_logical(uint64_t phys, unsigned int *cpu);

/* Note: keep in sync with `get_cpu` in arch/arm64/core/macro_priv.inc */
static ALWAYS_INLINE _cpu_t *arch_curr_cpu(void)
{
	return (_cpu_t *)(read_tpidrro_el0() & TPIDRROEL0_CURR_CPU);
}

static ALWAYS_INLINE int arch_exception_depth(void)
{
	return (read_tpidrro_el0() & TPIDRROEL0_EXC_DEPTH) / TPIDRROEL0_EXC_UNIT;
}

static ALWAYS_INLINE uint32_t arch_proc_id(void)
{
	/*
	 * Return the logical CPU index rather than MPIDR: affinity level 3
	 * does not fit in the 32-bit return type. TPIDRRO_EL0 is not
	 * initialized until z_prep_c(), so arch_curr_cpu() can return NULL
	 * before then; report the boot CPU in that case.
	 */
	return arch_curr_cpu() != NULL ? (uint32_t)arch_curr_cpu()->id : 0U;
}

static ALWAYS_INLINE unsigned int arch_num_cpus(void)
{
	return CONFIG_MP_MAX_NUM_CPUS;
}

#ifdef __cplusplus
}
#endif

#endif /* !_ASMLANGUAGE */
#endif /* ZEPHYR_INCLUDE_ARCH_ARM64_ARCH_INLINES_H */
