/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "test_vm_runtime.h"

ZTEST(zvisor_vm_lifecycle, test_stop_from_wfe_loop)
{
	uint32_t waits;

	vm_start_guest();
	wait_for_boot();
	waits = guest_status(GUEST_WAITS);
	send_command('e');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_WFE) == 1U, WAIT_US, k_msleep(1)),
		     "Guest did not enter the WFE loop");
	/*
	 * QEMU TCG executes WFE as a yield and never takes the HCR_EL2.TWE
	 * trap, so the loop stays in the Guest between its mailbox polls.
	 */
	k_msleep(20);
	zassert_equal(guest_status(GUEST_WAITS), waits, "the WFE loop executed WFI");
	zassert_ok(zvisor_vm_stop(test_vm));
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_STOPPED);
	zassert_false(guest_entered());
}

ZTEST(zvisor_vm_lifecycle, test_stop_from_irq_masked_guest)
{
	enter_spin();
	/* The Guest never exits by itself; the stop IPI forces the exit. */
	zassert_ok(zvisor_vm_stop(test_vm));
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_STOPPED);
	zassert_false(guest_entered());
}

ZTEST(zvisor_vm_lifecycle, test_guest_fault_quiesces_before_publication)
{
	vm_start_guest();
	wait_for_boot();
	check_psci('n', 0);
	send_command('f');
	zvisor_vcpu_wake(test_vcpu);
	zassert_ok(zvisor_vm_fault_wait(test_vm, TIMEOUT));
	zassert_ok(zvisor_vm_fault_wait(test_vm, K_NO_WAIT));
	zassert_true(WAIT_FOR(zvisor_vm_state_get(test_vm) == ZVISOR_VM_FAULTED,
			      WAIT_US, k_msleep(1)));
	check_quiescence(ZVISOR_VM_FAULTED);
	zassert_true(zvisor_vm_fault_pending(test_vm));
	zassert_equal(guest_status(GUEST_UNEXPECTED), 0U);
	zassert_equal(zvisor_vm_stop(test_vm), -EIO);
	zassert_equal(zvisor_vm_start(test_vm), -EIO);
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_FAULTED);
	zassert_ok(zvisor_vm_reset(test_vm));
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_READY);
	zassert_false(zvisor_vm_fault_pending(test_vm));
	zassert_equal(zvisor_vm_fault_wait(test_vm, K_NO_WAIT), -EAGAIN);
	vm_start_guest();
	wait_for_boot();
	check_psci('a', 1);
}

ZTEST(zvisor_vm_lifecycle, test_reset_state_matrix)
{
	static const enum zvisor_vm_state states[] = {
		ZVISOR_VM_READY, ZVISOR_VM_RUNNING, ZVISOR_VM_STOPPED, ZVISOR_VM_FAULTED,
	};
	struct zvisor_vcpu_boot boot = test_vm->config->boot.params;

	for (size_t i = 0U; i < ARRAY_SIZE(states); i++) {
		if (states[i] != ZVISOR_VM_READY) {
			vm_start_guest();
			wait_for_boot();
		}
		if (states[i] == ZVISOR_VM_STOPPED) {
			zassert_ok(zvisor_vm_stop(test_vm));
		} else if (states[i] == ZVISOR_VM_FAULTED) {
			send_command('f');
			zvisor_vcpu_wake(test_vcpu);
			zassert_true(WAIT_FOR(zvisor_vm_state_get(test_vm) == ZVISOR_VM_FAULTED,
					      WAIT_US, k_msleep(1)));
		}
		zassert_equal(zvisor_vm_state_get(test_vm), states[i]);
		zassert_ok(zvisor_vm_reset(test_vm));
		zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_READY);
		zassert_false(zvisor_vm_fault_pending(test_vm));
		zassert_equal(zvisor_vcpu_thread_get(test_vcpu), test_target);
		for (size_t j = 0U; j < test_vm->config->vcpu_count; j++) {
			zassert_equal(zvisor_vcpu_state_get(&test_vm->config->vcpus[j]),
				      ZVISOR_VCPU_OFFLINE);
		}
		zassert_equal(zvisor_vcpu_power_on(test_vcpu, &boot), -ECANCELED);
	}
	zassert_ok(zvisor_vm_destroy(test_vm));
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_DEFINED);
	zassert_ok(zvisor_vm_destroy(test_vm));
	zassert_equal(zvisor_vm_fault_wait(test_vm, K_NO_WAIT), -ECANCELED);
	zassert_equal(zvisor_vm_fault_wait(test_vm, K_MSEC(50)), -ECANCELED);
	zassert_equal(zvisor_vm_start(test_vm), -EPERM);
	zassert_equal(zvisor_vm_reset(test_vm), -EPERM);
	zassert_ok(zvisor_vm_create(test_vm));
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_READY);
	zassert_equal(zvisor_vm_create(test_vm), -EALREADY);
	vm_start_guest();
	wait_for_boot();
	zassert_equal(zvisor_vm_start(test_vm), -EALREADY);
}

static void verify_clean_boot_cycle(uint32_t cycle)
{
	const struct zvisor_vcpu *secondary = &test_vm->config->vcpus[1];
	struct zvisor_vcpu_arch *boot_arch = zvisor_arm64_vcpu_arch(test_vcpu);
	uint32_t waits;

	/* Commands must work on every cycle. */
	waits = guest_status(GUEST_WAITS);
	send_command('x');
	zvisor_vcpu_wake(test_vcpu);
	wait_for_guest(waits);
	zassert_equal(guest_status(GUEST_ECHOES), 1U, "cycle %u lost a command", cycle);

	/* Virtual timer and vGIC must start clean and fire PPI 27. */
	zassert_false(boot_arch->wake.armed);
	zassert_false(arm64_vtimer_pending(&boot_arch->vtimer));
	waits = guest_status(GUEST_WAITS);
	send_command('t');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_VTIMER) == 1U, WAIT_US, k_msleep(1)),
		     "cycle %u virtual timer did not fire", cycle);
	wait_for_guest(waits);
	zassert_false(boot_arch->wake.armed);
	zassert_false(arm64_vtimer_pending(&boot_arch->vtimer));
	zassert_equal(guest_status(GUEST_UNEXPECTED), 0U,
		      "cycle %u observed stale timer or spurious IRQ", cycle);

	/* Secondary vCPU must begin OFFLINE and come back via PSCI CPU_ON. */
	zassert_equal(zvisor_vcpu_state_get(secondary), ZVISOR_VCPU_OFFLINE);
	check_psci('a', 1);
	check_psci('n', 0);
	zassert_equal(zvisor_vcpu_state_get(secondary), ZVISOR_VCPU_RUNNING);
	zassert_not_null(zvisor_arm64_vcpu_arch(secondary)->ctx.stage2);
	check_psci('a', 0);
	zassert_equal(guest_status(GUEST_UNEXPECTED), 0U);
}

ZTEST(zvisor_vm_lifecycle, test_multi_cycle_clean_restart)
{
	struct zvisor_vcpu_arch *boot_arch = zvisor_arm64_vcpu_arch(test_vcpu);

	zassert_true(test_vm->config->vcpu_count > 1U);

	/* Cycle 1: initial start from READY. */
	vm_start_guest();
	wait_for_boot();
	verify_clean_boot_cycle(1U);

	/* Leave an asserted vtimer and online secondary vCPU before stop. */
	send_command('p');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_VTIMER_PENDING) == 1U &&
			      arm64_vtimer_pending(&boot_arch->vtimer),
			      WAIT_US, k_msleep(1)),
		     "cycle 1 virtual timer did not latch pending");
	zassert_ok(zvisor_vm_stop(test_vm));
	check_quiescence(ZVISOR_VM_STOPPED);
	zassert_equal(zvisor_vcpu_thread_get(test_vcpu), test_target);
	zassert_equal(zvisor_vcpu_thread_state_get(test_target), ZVISOR_VCPU_THREAD_PARKED);
	zassert_equal(k_thread_join(&test_target->kernel, K_NO_WAIT), -EBUSY);
	zassert_false(boot_arch->wake.armed);
	zassert_false(arm64_vtimer_pending(&boot_arch->vtimer));

	/* Cycle 2: direct start from STOPPED rebuilds RAM, vtimer, vGIC, vCPUs. */
	vm_start_guest();
	wait_for_boot();
	verify_clean_boot_cycle(2U);

	/* Leave an armed Host wake timer and online secondary before reset. */
	send_command('l');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_VTIMER_LONG) == 1U &&
			      boot_arch->wake.armed && guest_waiting(),
			      WAIT_US, k_msleep(1)),
		     "cycle 2 wake timer was not armed");
	zassert_ok(zvisor_vm_reset(test_vm));
	check_quiescence(ZVISOR_VM_READY);
	zassert_false(boot_arch->wake.armed);
	zassert_false(arm64_vtimer_pending(&boot_arch->vtimer));

	/* Cycle 3: start from READY after direct RUNNING -> reset. */
	vm_start_guest();
	wait_for_boot();
	verify_clean_boot_cycle(3U);

	/* Stop then reset from STOPPED with pending vtimer and online secondary. */
	send_command('p');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_VTIMER_PENDING) == 1U &&
			      arm64_vtimer_pending(&boot_arch->vtimer),
			      WAIT_US, k_msleep(1)),
		     "cycle 3 virtual timer did not latch pending");
	zassert_ok(zvisor_vm_stop(test_vm));
	check_quiescence(ZVISOR_VM_STOPPED);
	zassert_ok(zvisor_vm_reset(test_vm));
	check_quiescence(ZVISOR_VM_READY);
	zassert_false(boot_arch->wake.armed);
	zassert_false(arm64_vtimer_pending(&boot_arch->vtimer));

	/* Cycle 4: start from READY after STOPPED -> reset. */
	vm_start_guest();
	wait_for_boot();
	verify_clean_boot_cycle(4U);

	zassert_ok(zvisor_vm_stop(test_vm));
	check_quiescence(ZVISOR_VM_STOPPED);
}

struct isr_api_results {
	struct k_sem done;
	int create_ret;
	int start_ret;
	int stop_ret;
	int reset_ret;
	int destroy_ret;
	int poll_ret;
	int block_ret;
};

static void isr_api_check_expiry(struct k_timer *timer)
{
	struct isr_api_results *res = k_timer_user_data_get(timer);

	res->create_ret = zvisor_vm_create(test_vm);
	res->start_ret = zvisor_vm_start(test_vm);
	res->stop_ret = zvisor_vm_stop(test_vm);
	res->reset_ret = zvisor_vm_reset(test_vm);
	res->destroy_ret = zvisor_vm_destroy(test_vm);
	res->poll_ret = zvisor_vm_fault_wait(test_vm, K_NO_WAIT);
	res->block_ret = zvisor_vm_fault_wait(test_vm, K_MSEC(1));
	k_sem_give(&res->done);
}

ZTEST(zvisor_vm_lifecycle, test_isr_context_guards)
{
	struct isr_api_results res = {};
	struct k_timer timer;

	k_sem_init(&res.done, 0, 1);
	k_timer_init(&timer, isr_api_check_expiry, NULL);
	k_timer_user_data_set(&timer, &res);
	k_timer_start(&timer, K_MSEC(1), K_NO_WAIT);
	zassert_ok(k_sem_take(&res.done, TIMEOUT));
	zassert_ok(k_timer_cleanup(&timer));

	zassert_equal(res.create_ret, -EINVAL);
	zassert_equal(res.start_ret, -EINVAL);
	zassert_equal(res.stop_ret, -EINVAL);
	zassert_equal(res.reset_ret, -EINVAL);
	zassert_equal(res.destroy_ret, -EINVAL);
	zassert_equal(res.poll_ret, -EAGAIN);
	zassert_equal(res.block_ret, -EINVAL);
}

struct fault_wait_ctx {
	struct k_sem started;
	struct k_sem done;
	int ret;
};

static void fault_waiter_entry(void *p1, void *p2, void *p3)
{
	struct fault_wait_ctx *ctx = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
	k_sem_give(&ctx->started);
	ctx->ret = zvisor_vm_fault_wait(test_vm, K_FOREVER);
	k_sem_give(&ctx->done);
}

ZTEST(zvisor_vm_lifecycle, test_fault_wait_wakes_on_destroy)
{
	static K_THREAD_STACK_DEFINE(waiter_stack, 2048);
	static struct k_thread waiter_thread;
	struct fault_wait_ctx ctx = {};

	k_sem_init(&ctx.started, 0, 1);
	k_sem_init(&ctx.done, 0, 1);
	k_thread_create(&waiter_thread, waiter_stack, K_THREAD_STACK_SIZEOF(waiter_stack),
			fault_waiter_entry, &ctx, NULL, NULL,
			K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	zassert_ok(k_sem_take(&ctx.started, TIMEOUT));
	k_msleep(10);
	zassert_ok(zvisor_vm_destroy(test_vm));
	zassert_ok(k_sem_take(&ctx.done, TIMEOUT));
	zassert_equal(ctx.ret, -ECANCELED);
	zassert_ok(k_thread_join(&waiter_thread, TIMEOUT));
}

ZTEST(zvisor_vm_lifecycle, test_stop_reports_eio_when_fault_latched)
{
	vm_start_guest();
	wait_for_boot();
	zassert_true(zvisor_vm_fault_request(test_vm));
	zassert_equal(zvisor_vm_stop(test_vm), -EIO);
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_FAULTED);
	zassert_ok(zvisor_vm_reset(test_vm));
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_READY);
}

static int stop_early_cb(const struct zvisor_vm *vm, void *user_data)
{
	size_t *seen = user_data;

	ARG_UNUSED(vm);
	(*seen)++;
	return 42;
}

ZTEST(zvisor_vm_lifecycle, test_foreach_stops_early_and_propagates)
{
	size_t seen = 0U;

	zassert_equal(zvisor_vm_foreach(stop_early_cb, &seen), 42);
	zassert_equal(seen, 1U);
}

ZTEST_SUITE(zvisor_vm_lifecycle, NULL, vm_runtime_setup, vm_runtime_before,
	    vm_runtime_after, NULL);
