/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/mm.h>
#include <kernel_arch_interface.h>
#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/drivers/pm_cpu_ops/psci.h>
#include <zephyr/init.h>

static int el2_gic_initial_mode(void)
{
	uint64_t ctlr;

	/* Exercise CPU interface initialization from the opposite EOI mode. */
	write_sysreg(read_sysreg(ICC_SRE_EL1) | ICC_SRE_ELx_SRE_BIT, ICC_SRE_EL1);
	barrier_isync_fence_full();
	ctlr = read_sysreg(ICC_CTLR_EL1) & ~ICC_CTLR_EL1_EOI_MODE;
	if (!IS_ENABLED(CONFIG_GIC_V3_EOI_MODE)) {
		ctlr |= ICC_CTLR_EL1_EOI_MODE;
	}
	write_sysreg(ctlr, ICC_CTLR_EL1);
	barrier_isync_fence_full();
	return 0;
}

SYS_INIT(el2_gic_initial_mode, EARLY, 0);

extern int arch_page_phys_get(void *virt, uintptr_t *phys);

static volatile bool expect_fault;
static bool wt_noexec_mapped;

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(esf);

	if (expect_fault && reason == 0U) {
		expect_fault = false;
		ztest_test_pass();
		return;
	}

	printk("Unexpected fault during EL2 test (reason %u)\n", reason);
	k_fatal_halt(reason);
}

#define EL2_TEST_STACK_SIZE 2048U

K_THREAD_STACK_DEFINE(el2_test_stack, EL2_TEST_STACK_SIZE);
static struct k_thread el2_test_thread;
K_SEM_DEFINE(el2_worker_started, 0, 1);
K_SEM_DEFINE(el2_worker_release, 0, 1);
K_SEM_DEFINE(el2_worker_done, 0, 1);
#ifdef CONFIG_FPU_SHARING
static uint64_t el2_worker_d8;
static uint64_t el2_worker_d9;
#endif
static uint8_t translation_anchor;

#define EL2_EXEC_PAGE_SIZE 4096U
#define EL2_EXEC_ALIAS 0x70000000UL
#define EL2_WT_EXEC_ALIAS 0x70001000UL
#define EL2_WT_NOEXEC_ALIAS 0x70002000UL

static const uint32_t el2_exec_code[EL2_EXEC_PAGE_SIZE / sizeof(uint32_t)]
	__aligned(EL2_EXEC_PAGE_SIZE) = {
	0x52800540U, /* mov w0, #42 */
	0xd65f03c0U, /* ret */
};

static void el2_after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (wt_noexec_mapped) {
		(void)arch_mem_unmap((void *)EL2_WT_NOEXEC_ALIAS, EL2_EXEC_PAGE_SIZE);
		wt_noexec_mapped = false;
	}
	expect_fault = false;
}

static void el2_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_give(&el2_worker_started);
	(void)k_sem_take(&el2_worker_release, K_FOREVER);
	k_sem_give(&el2_worker_done);
}

#ifdef CONFIG_FPU_SHARING
static void el2_fpu_worker(void *p1, void *p2, void *p3)
{
	const uint64_t pat8 = 0xdeadbeefcafebabeULL;
	const uint64_t pat9 = 0x0123456789abcdefULL;
	uint64_t out8;
	uint64_t out9;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	__asm__ volatile("fmov d8, %0\n\tfmov d9, %1"
			 : : "r"(pat8), "r"(pat9) : "d8", "d9", "memory");
	k_sleep(K_MSEC(2));
	__asm__ volatile("fmov %0, d8\n\tfmov %1, d9"
			 : "=r"(out8), "=r"(out9) : : "memory");
	el2_worker_d8 = out8;
	el2_worker_d9 = out9;
	k_sem_give(&el2_worker_done);
}
#endif

ZTEST(arm64_el2, test_el2_current_el)
{
	zassert_equal(GET_EL(read_currentel()), MODE_EL2);
}

ZTEST(arm64_el2, test_el2_gic_eoi_mode)
{
	zassert_equal((read_sysreg(ICC_CTLR_EL1) & ICC_CTLR_EL1_EOI_MODE) != 0U,
		      IS_ENABLED(CONFIG_GIC_V3_EOI_MODE));
	for (size_t i = 0; i < 3U; i++) {
		int64_t before = k_uptime_get();

		k_sleep(K_MSEC(2));
		zassert_true(k_uptime_get() > before);
	}
}

ZTEST(arm64_el2, test_el2_switches_threads_and_handles_timer)
{
	int64_t before;
	k_tid_t tid;

	k_sem_reset(&el2_worker_started);
	k_sem_reset(&el2_worker_release);
	k_sem_reset(&el2_worker_done);
	tid = k_thread_create(&el2_test_thread, el2_test_stack,
			      K_THREAD_STACK_SIZEOF(el2_test_stack), el2_worker,
			      NULL, NULL, NULL, K_PRIO_COOP(1), 0, K_NO_WAIT);
	zassert_not_null(tid);
	zassert_ok(k_sem_take(&el2_worker_started, K_MSEC(500)));
	k_sem_give(&el2_worker_release);
	zassert_ok(k_sem_take(&el2_worker_done, K_MSEC(500)));

	before = k_uptime_get();
	k_sleep(K_MSEC(2));
	zassert_true(k_uptime_get() > before);
}

ZTEST(arm64_el2, test_el2_shares_fpu_across_threads)
{
#ifdef CONFIG_FPU_SHARING
	const uint64_t main_pat8 = 0x1122334455667788ULL;
	const uint64_t main_pat9 = 0x99aabbccddeeff00ULL;
	uint64_t out8;
	uint64_t out9;
	k_tid_t tid;

	el2_worker_d8 = 0U;
	el2_worker_d9 = 0U;
	k_sem_reset(&el2_worker_done);

	__asm__ volatile("fmov d8, %0\n\tfmov d9, %1"
			 : : "r"(main_pat8), "r"(main_pat9) : "d8", "d9", "memory");
	tid = k_thread_create(&el2_test_thread, el2_test_stack,
			      K_THREAD_STACK_SIZEOF(el2_test_stack), el2_fpu_worker,
			      NULL, NULL, NULL, K_PRIO_COOP(1), 0, K_NO_WAIT);
	zassert_not_null(tid);
	zassert_ok(k_sem_take(&el2_worker_done, K_MSEC(500)));
	zassert_ok(k_thread_join(tid, K_MSEC(500)));

	__asm__ volatile("fmov %0, d8\n\tfmov %1, d9"
			 : "=r"(out8), "=r"(out9) : : "memory");
	zassert_equal(out8, main_pat8);
	zassert_equal(out9, main_pat9);
	zassert_equal(el2_worker_d8, 0xdeadbeefcafebabeULL);
	zassert_equal(el2_worker_d9, 0x0123456789abcdefULL);
#else
	ztest_test_skip();
#endif
}

ZTEST(arm64_el2, test_el2_translates_kernel_memory)
{
	uintptr_t physical;

	zassert_ok(arch_page_phys_get(&translation_anchor, &physical));
	zassert_not_equal(physical, 0U);
}

ZTEST(arm64_el2, test_el2_reaches_psci_over_smc)
{
	uint32_t version = psci_version();
	uint32_t major = PSCI_VERSION_MAJOR(version);
	uint32_t minor = PSCI_VERSION_MINOR(version);

	/* A negative PSCI return value must not pass as a version. */
	zassert_equal(version & BIT(31), 0U, "PSCI version is an error return: %#x", version);
	zassert_true(major > 0U || minor >= 2U, "PSCI version is older than 0.2: %#x", version);
}

ZTEST(arm64_el2, test_el2_executes_dynamically_mapped_code)
{
	int (*code)(void) = (int (*)(void))EL2_EXEC_ALIAS;
	uintptr_t physical;

	zassert_ok(arch_page_phys_get((void *)el2_exec_code, &physical));
	arch_mem_map((void *)EL2_EXEC_ALIAS, physical, EL2_EXEC_PAGE_SIZE,
		     K_MEM_CACHE_WB | K_MEM_PERM_EXEC);
	zassert_equal(code(), 42);
	arch_mem_unmap((void *)EL2_EXEC_ALIAS, EL2_EXEC_PAGE_SIZE);
}

ZTEST(arm64_el2, test_el2_executes_wt_mapped_code)
{
	int (*code)(void) = (int (*)(void))EL2_WT_EXEC_ALIAS;
	uintptr_t physical;

	zassert_ok(arch_page_phys_get((void *)el2_exec_code, &physical));
	arch_mem_map((void *)EL2_WT_EXEC_ALIAS, physical, EL2_EXEC_PAGE_SIZE,
		     K_MEM_CACHE_WT | K_MEM_PERM_EXEC);
	zassert_equal(code(), 42);
	arch_mem_unmap((void *)EL2_WT_EXEC_ALIAS, EL2_EXEC_PAGE_SIZE);
}

ZTEST(arm64_el2, test_el2_wt_mapping_without_exec_is_not_executable)
{
	int (*code)(void) = (int (*)(void))EL2_WT_NOEXEC_ALIAS;
	uintptr_t physical;

	zassert_ok(arch_page_phys_get((void *)el2_exec_code, &physical));
	arch_mem_map((void *)EL2_WT_NOEXEC_ALIAS, physical, EL2_EXEC_PAGE_SIZE,
		     K_MEM_CACHE_WT);
	wt_noexec_mapped = true;
	expect_fault = true;
	(void)code();
	ztest_test_fail();
}

ZTEST_SUITE(arm64_el2, NULL, NULL, NULL, el2_after, NULL);
