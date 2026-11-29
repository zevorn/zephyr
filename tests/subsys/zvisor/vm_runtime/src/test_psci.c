/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "test_vm_runtime.h"

ZTEST(zvisor_psci, test_psci_boot_cpu_off_denied)
{
	const struct arm64_stage2 *stage2;

	vm_start_guest();
	wait_for_boot();
	stage2 = zvisor_arm64_vcpu_arch(test_vcpu)->ctx.stage2;
	check_psci('o', -3);
	zassert_equal(zvisor_vm_state_get(test_vm), ZVISOR_VM_RUNNING);
	zassert_equal(zvisor_vcpu_state_get(test_vcpu), ZVISOR_VCPU_RUNNING);
	zassert_equal(zvisor_arm64_vcpu_arch(test_vcpu)->ctx.stage2, stage2);
	zassert_false(test_vcpu->data->stop_requested);
	check_psci('o', -3);
	send_command('x');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_ECHOES) == 1U, WAIT_US, k_msleep(1)));
}

ZTEST(zvisor_psci, test_psci_affinity_and_duplicate_cpu_on)
{
	const struct zvisor_vcpu *secondary = &test_vm->config->vcpus[1];

	vm_start_guest();
	wait_for_boot();
	check_psci('a', 1);
	check_psci('n', 0);
	zassert_equal(zvisor_vcpu_state_get(secondary), ZVISOR_VCPU_RUNNING);
	zassert_not_null(zvisor_arm64_vcpu_arch(secondary)->ctx.stage2);
	zassert_false(secondary->data->starting);
	check_psci('a', 0);
	check_psci('n', -4);
	zassert_ok(zvisor_vm_stop(test_vm));
	check_quiescence(ZVISOR_VM_STOPPED);
	vm_start_guest();
	wait_for_boot();
	check_psci('a', 1);
}

ZTEST(zvisor_psci, test_psci_suspend_with_pending_irq_does_not_sleep)
{
	struct zvisor_vcpu_thread *thread = zvisor_vcpu_thread_get(test_vcpu);
	uint32_t reports;
	uint32_t waits;

	vm_start_guest();
	wait_for_boot();
	waits = guest_status(GUEST_WAITS);

	/* Stay in the busy loop so the 's' transition consumes its wake. */
	send_command('b');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_BUSY) == 1U, WAIT_US, k_msleep(1)),
		     "Guest did not enter busy polling");
	gicv3_virt_set_ppi_pending(&zvisor_arm64_vm_arch(test_vm)->vgic.state, 0U, 1U);
	send_command('s');
	wait_for_guest(waits);

	/*
	 * SGI 1 is enabled and pending when PSCI_CPU_SUSPEND runs. The
	 * pending virtual interrupt must turn the wait into an immediate
	 * re-entry instead of parking the vCPU without a wake source.
	 */
	reports = guest_status(GUEST_PSCI_SEQ);
	send_command('z');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_PSCI_SEQ) != reports, WAIT_US, k_msleep(1)),
		     "PSCI suspend reported no result");
	zassert_equal(guest_status(GUEST_PSCI_RESULT), 0U);
	zassert_false(zvisor_vcpu_thread_is_waiting(thread),
		      "PSCI suspend slept with a pending virtual interrupt");
	zassert_false(zvisor_arm64_vcpu_arch(test_vcpu)->wake.armed);
	zassert_ok(zvisor_vm_stop(test_vm));
}

ZTEST(zvisor_psci, test_psci_suspend_without_pending_irq_waits_for_wake)
{
	struct zvisor_vcpu_thread *thread = zvisor_vcpu_thread_get(test_vcpu);
	uint32_t reports;
	uint32_t waits;

	vm_start_guest();
	wait_for_boot();
	waits = guest_status(GUEST_WAITS);
	reports = guest_status(GUEST_PSCI_SEQ);

	send_command('z');
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_SUSPEND) == 1U, WAIT_US, k_msleep(1)),
		     "Guest did not reach PSCI standby");
	zassert_true(WAIT_FOR(zvisor_vcpu_thread_is_waiting(thread), WAIT_US, k_msleep(1)),
		     "PSCI suspend without a pending interrupt did not wait");
	zassert_false(zvisor_arm64_vcpu_arch(test_vcpu)->wake.armed);
	zassert_equal(guest_status(GUEST_PSCI_SEQ), reports,
		      "PSCI suspend returned before the vCPU blocked");

	/* The Guest has no timer armed, so only an explicit wake resumes it. */
	zvisor_vcpu_wake(test_vcpu);
	zassert_true(WAIT_FOR(guest_status(GUEST_PSCI_SEQ) != reports, WAIT_US, k_msleep(1)),
		     "PSCI suspend did not return after the wake");
	zassert_equal(guest_status(GUEST_PSCI_RESULT), 0U);
	wait_for_guest(waits);
	zassert_ok(zvisor_vm_stop(test_vm));
}

ZTEST(zvisor_psci, test_psci_secondary_cpu_off_and_reactivation)
{
	const struct zvisor_vcpu *secondary = &test_vm->config->vcpus[1];
	struct zvisor_vcpu_thread *thread = zvisor_vcpu_thread_get(secondary);

	vm_start_guest();
	wait_for_boot();
	for (uint32_t i = 0U; i < 3U; i++) {
		check_psci('q', 0);
		zassert_true(WAIT_FOR(guest_status(GUEST_SECONDARY) == i + 1U &&
				      zvisor_vcpu_state_get(secondary) == ZVISOR_VCPU_OFFLINE,
				      WAIT_US, k_msleep(1)));
		zassert_false(secondary->data->executing);
		zassert_false(secondary->data->starting);
		zassert_equal(zvisor_vcpu_thread_get(secondary), thread);
		zassert_equal(guest_status(GUEST_UNEXPECTED), 0U);
		check_psci('a', 1);
	}
	zassert_ok(zvisor_vm_stop(test_vm));
	check_quiescence(ZVISOR_VM_STOPPED);
	vm_start_guest();
	wait_for_boot();
	check_psci('a', 1);
	zassert_equal(guest_status(GUEST_SECONDARY), 0U);
	zassert_equal(guest_status(GUEST_UNEXPECTED), 0U);
}

ZTEST_SUITE(zvisor_psci, NULL, vm_runtime_setup, vm_runtime_before, vm_runtime_after, NULL);
