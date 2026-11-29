/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/arch/arch_interface.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor_generated.h>

#include "zvisor_priv.h"
#include "vcpu_thread.h"

LOG_MODULE_REGISTER(zvisor_vcpu_thread, CONFIG_ZVISOR_VCPU_THREAD_LOG_LEVEL);

BUILD_ASSERT(CONFIG_ZVISOR_VCPU_SLICE_TICKS > 0, "default vCPU time slice must be positive");
BUILD_ASSERT(CONFIG_ZVISOR_VCPU_SLICE_TICKS <= INT32_MAX,
	     "vCPU time slice must fit int32_t");
BUILD_ASSERT(CONFIG_ZVISOR_VCPU_THREAD_PRIORITY >= 0, "vCPU thread priority must be non-negative");

static struct zvisor_vcpu_thread threads[ZVISOR_STORAGE_VCPU_COUNT];
static K_KERNEL_STACK_ARRAY_DEFINE(thread_stacks, ZVISOR_STORAGE_VCPU_COUNT,
				   CONFIG_ZVISOR_VCPU_STACK_SIZE);
static struct k_spinlock thread_lock;

static bool thread_slot_get(const struct zvisor_vcpu *vcpu, size_t *slot)
{
	size_t index = 0U;

	if (vcpu == NULL || vcpu->vm == NULL || vcpu->vm->config == NULL) {
		return false;
	}
	STRUCT_SECTION_FOREACH(zvisor_vm, vm) {
		if (vm == vcpu->vm) {
			size_t vcpu_index = zvisor_vcpu_index_get(vcpu);

			if (vcpu_index >= vm->config->vcpu_count) {
				return false;
			}
			*slot = index + vcpu_index;
			return *slot < ARRAY_SIZE(threads);
		}
		if (vm->config != NULL) {
			index += vm->config->vcpu_count;
		}
	}
	return false;
}

static struct zvisor_vcpu_thread *thread_lookup_locked(const struct zvisor_vcpu *vcpu)
{
	size_t slot;

	if (thread_slot_get(vcpu, &slot) && threads[slot].owner == vcpu) {
		return &threads[slot];
	}
	return NULL;
}

struct zvisor_vcpu_thread *zvisor_vcpu_thread_get(const struct zvisor_vcpu *vcpu)
{
	struct zvisor_vcpu_thread *thread;
	k_spinlock_key_t key;

	if (vcpu == NULL) {
		return NULL;
	}
	key = k_spin_lock(&thread_lock);
	thread = thread_lookup_locked(vcpu);
	k_spin_unlock(&thread_lock, key);
	return thread;
}

enum zvisor_vcpu_thread_state
zvisor_vcpu_thread_state_get(const struct zvisor_vcpu_thread *thread)
{
	if (thread == NULL) {
		return ZVISOR_VCPU_THREAD_CREATED;
	}
	return (enum zvisor_vcpu_thread_state)atomic_get(&thread->state);
}

/*
 * Move a thread between lifecycle states. The caller supplies the states from
 * which the transition is valid; the compare-and-swap keeps a concurrent
 * caller from applying the same transition twice.
 */
static int thread_state_transition(struct zvisor_vcpu_thread *thread,
				   uint32_t allowed, enum zvisor_vcpu_thread_state next)
{
	atomic_val_t current = atomic_get(&thread->state);

	for (;;) {
		if ((current < 0) ||
		    (current > (atomic_val_t)ZVISOR_VCPU_THREAD_DESTROYED) ||
		    (((uint32_t)BIT((uint32_t)current) & allowed) == 0U)) {
			return -EALREADY;
		}
		if (atomic_cas(&thread->state, current, (atomic_val_t)next)) {
			return 0;
		}
		current = atomic_get(&thread->state);
	}
}

static void thread_events_clear(struct zvisor_vcpu_thread *thread, uint32_t events)
{
	(void)k_event_clear(&thread->events, events);
}

static uint32_t thread_events_wait(struct zvisor_vcpu_thread *thread, uint32_t events,
				   k_timeout_t timeout)
{
	return k_event_wait(&thread->events, events, false, timeout);
}

/* Mark the vCPU thread as blocked in Guest context for diagnostics and tests. */
static uint32_t guest_wait(struct zvisor_vcpu_thread *thread, uint32_t events,
			   k_timeout_t timeout)
{
	uint32_t received;

	(void)atomic_set(&thread->waiting, 1);
	received = thread_events_wait(thread, events, timeout);
	(void)atomic_set(&thread->waiting, 0);
	return received;
}

static int run_guest(struct zvisor_vcpu_thread *thread)
{
	const struct zvisor_vcpu *vcpu = thread->owner;
	const struct zvisor_vm *vm = vcpu->vm;

	while (!zvisor_vcpu_thread_stop_requested(thread)) {
		enum zvisor_exit_reason reason = ZVISOR_EXIT_UNKNOWN;
		int ret;

		/* A wake event posted before this point is re-sampled below. */
		thread_events_clear(thread, ZVISOR_VCPU_THREAD_EVENT_WAKE);
		if (zvisor_vcpu_thread_stop_requested(thread)) {
			break;
		}
		if (!zvisor_vcpu_is_active(vcpu)) {
			(void)guest_wait(thread,
				(uint32_t)ZVISOR_VCPU_THREAD_EVENT_WAKE |
				(uint32_t)ZVISOR_VCPU_THREAD_EVENT_STOP,
				K_FOREVER);
			continue;
		}
		ret = zvisor_vcpu_run(vcpu, &reason);
		if (ret == -EAGAIN) {
			continue;
		}
		if (ret != 0) {
			if (ret == -ECANCELED && zvisor_vcpu_is_stopping(vcpu)) {
				return 0;
			}
			LOG_ERR("vm%" PRIu32 ": vCPU %" PRIu64 " execution failed (%d)",
				vm->config->id, vcpu->config->id, ret);
			return ret;
		}
		if (reason == ZVISOR_EXIT_CPU_OFF) {
			/* CPU_OFF must not become a return to the Guest after Host stop/start. */
			continue;
		}
		if (zvisor_vcpu_thread_stop_requested(thread)) {
			break;
		}
		switch (reason) {
		case ZVISOR_EXIT_WAIT:
			(void)guest_wait(thread,
				(uint32_t)ZVISOR_VCPU_THREAD_EVENT_WAKE |
				(uint32_t)ZVISOR_VCPU_THREAD_EVENT_STOP,
				K_FOREVER);
			break;
		case ZVISOR_EXIT_WAIT_EVENT:
			/* A Guest wait-for-event has no Host event producer. */
			(void)guest_wait(thread,
				(uint32_t)ZVISOR_VCPU_THREAD_EVENT_WAKE |
				(uint32_t)ZVISOR_VCPU_THREAD_EVENT_STOP,
				K_MSEC(1));
			break;
		case ZVISOR_EXIT_IRQ:
			break;
		default:
			LOG_ERR("vm%" PRIu32 ": vCPU %" PRIu64 " unhandled Guest exit %" PRIu32,
				vm->config->id, vcpu->config->id, (uint32_t)reason);
			return reason == ZVISOR_EXIT_UNHANDLED_MMIO ? -ENOSYS : -EFAULT;
		}
	}
	return 0;
}

static void vcpu_thread_entry(void *p1, void *p2, void *p3)
{
	struct zvisor_vcpu_thread *thread = p1;
	const struct zvisor_vcpu *vcpu = thread->owner;
	uint32_t handled_run_seq = (uint32_t)atomic_get(&thread->run_seq);
	bool should_exit = false;
	int ret;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		ret = run_guest(thread);
		if (ret != 0 && zvisor_vm_state_get(vcpu->vm) != ZVISOR_VM_STOPPED) {
			zvisor_vm_fault(vcpu->vm);
		}
		zvisor_vcpu_thread_exit(vcpu);
		/*
		 * Publish the acknowledged stop generation before the PARKED
		 * state that lets a stop owner accept it. A delayed
		 * acknowledgment therefore cannot satisfy a later stop cycle.
		 */
		(void)atomic_set(&thread->stop_ack_seq, atomic_get(&thread->stop_req_seq));
		(void)thread_state_transition(thread, (uint32_t)BIT(ZVISOR_VCPU_THREAD_RUNNING),
					      ZVISOR_VCPU_THREAD_PARKED);
		/*
		 * A stop request may have arrived while this thread was parking.
		 * It is satisfied by this same park, so acknowledge the newer
		 * generation too.
		 */
		(void)atomic_set(&thread->stop_ack_seq, atomic_get(&thread->stop_req_seq));
		(void)k_event_post(&thread->events,
				   (uint32_t)ZVISOR_VCPU_THREAD_EVENT_STOP_ACK);

		for (;;) {
			uint32_t events = thread_events_wait(thread,
				(uint32_t)ZVISOR_VCPU_THREAD_EVENT_RUN |
				(uint32_t)ZVISOR_VCPU_THREAD_EVENT_DESTROY,
				K_FOREVER);

			if ((events & (uint32_t)ZVISOR_VCPU_THREAD_EVENT_DESTROY) != 0U) {
				should_exit = true;
				break;
			}
			if ((events & (uint32_t)ZVISOR_VCPU_THREAD_EVENT_RUN) != 0U) {
				uint32_t run_seq = (uint32_t)atomic_get(&thread->run_seq);

				thread_events_clear(thread, (uint32_t)ZVISOR_VCPU_THREAD_EVENT_RUN);
				if (run_seq == handled_run_seq) {
					/* A RUN event left over from an earlier cycle. */
					continue;
				}
				handled_run_seq = run_seq;
				break;
			}
		}
		if (should_exit) {
			break;
		}
	}
	(void)atomic_set(&thread->state, (atomic_val_t)ZVISOR_VCPU_THREAD_DESTROYED);
}

/*
 * Every vCPU owns one static wrapper. Reserving the slot does not publish the
 * owner; the thread becomes visible to interrupts only after its kernel
 * objects are initialized.
 */
static int thread_reserve(const struct zvisor_vcpu *vcpu, struct zvisor_vcpu_thread **thread)
{
	struct zvisor_vcpu_thread *object;
	k_spinlock_key_t key;
	size_t slot;

	key = k_spin_lock(&thread_lock);
	if (!thread_slot_get(vcpu, &slot)) {
		k_spin_unlock(&thread_lock, key);
		return -ENOMEM;
	}
	object = &threads[slot];
	if (object->owner == vcpu) {
		k_spin_unlock(&thread_lock, key);
		return -EEXIST;
	}
	if (object->owner != NULL || object->reserved) {
		k_spin_unlock(&thread_lock, key);
		return -EBUSY;
	}
	object->reserved = true;
	*thread = object;
	k_spin_unlock(&thread_lock, key);
	return 0;
}

static void thread_free(struct zvisor_vcpu_thread *thread)
{
	k_spinlock_key_t key;

	key = k_spin_lock(&thread_lock);
	thread->owner = NULL;
	(void)memset(thread, 0, sizeof(*thread));
	k_spin_unlock(&thread_lock, key);
}

int zvisor_vcpu_thread_create(const struct zvisor_vm *vm,
			      const struct zvisor_vcpu_config *config,
			      struct zvisor_vcpu_thread **thread)
{
	const struct zvisor_vcpu *vcpu;
	struct zvisor_vcpu_thread *object;
	struct zvisor_vcpu_data *vcpu_data;
	k_spinlock_key_t key;
	ptrdiff_t slot;
	int priority =
		CLAMP(CONFIG_ZVISOR_VCPU_THREAD_PRIORITY, 0, CONFIG_NUM_PREEMPT_PRIORITIES - 1);
	uint32_t slice_ticks;
	int ret;

	if (thread == NULL) {
		return -EINVAL;
	}
	*thread = NULL;
	if (vm == NULL || vm->config == NULL || config == NULL) {
		return -EINVAL;
	}
	vcpu = zvisor_vcpu_get_by_id(vm, config->id);
	if (vcpu == NULL || vcpu->config != config) {
		return -EINVAL;
	}
	vcpu_data = vcpu->data;
	if (vcpu_data->lcpu == ZVISOR_LCPU_NONE) {
		return -EAGAIN;
	}
#if defined(CONFIG_TIMESLICE_PER_THREAD)
	slice_ticks = (uint32_t)CONFIG_ZVISOR_VCPU_SLICE_TICKS;
#else
#if defined(CONFIG_TIMESLICING)
	if (CONFIG_TIMESLICE_SIZE == 0 ||
	    priority < CONFIG_TIMESLICE_PRIORITY) {
		slice_ticks = 0U;
	} else {
		slice_ticks = k_ms_to_ticks_ceil32(CONFIG_TIMESLICE_SIZE);
	}
#else
	slice_ticks = 0U;
#endif
#endif
	if (vm->data->state != ZVISOR_VM_DEFINED &&
	    vm->data->state != ZVISOR_VM_READY &&
	    vm->data->state != ZVISOR_VM_STOPPED &&
	    vm->data->state != ZVISOR_VM_FAULTED) {
		return -EAGAIN;
	}

	ret = thread_reserve(vcpu, &object);
	if (ret != 0) {
		return ret;
	}
	slot = object - threads;
	object->stack = thread_stacks[(size_t)slot];
	object->priority = priority;
	object->slice_ticks = slice_ticks;
	object->kernel_started = false;
	k_event_init(&object->events);
	(void)atomic_set(&object->state, (atomic_val_t)ZVISOR_VCPU_THREAD_CREATED);
	(void)atomic_clear(&object->waiting);
	(void)atomic_clear(&object->run_seq);
	(void)atomic_clear(&object->stop_req_seq);
	(void)atomic_clear(&object->stop_ack_seq);

	(void)k_thread_create(&object->kernel, object->stack, CONFIG_ZVISOR_VCPU_STACK_SIZE,
			      vcpu_thread_entry, object, NULL, NULL, priority, 0, K_FOREVER);
	if (IS_ENABLED(CONFIG_TIMESLICE_PER_THREAD)) {
		k_thread_time_slice_set(&object->kernel, (int32_t)slice_ticks, NULL, NULL);
	}
	/* An unavailable CPU is reported by the start path so the VM stays in
	 * READY while the failed-create cleanup runs.
	 */
	if (vcpu_data->lcpu < arch_num_cpus()) {
		ret = k_thread_cpu_pin(&object->kernel, (int)vcpu_data->lcpu);
		if (ret != 0) {
			LOG_ERR("vm%" PRIu32 " vcpu%" PRIu64 ": pin pcpu%u failed (%d)",
				vm->config->id, config->id, vcpu_data->lcpu, ret);
			goto abort;
		}
	}
	key = k_spin_lock(&thread_lock);
	object->owner = vcpu;
	object->reserved = false;
	k_spin_unlock(&thread_lock, key);
	*thread = object;
	LOG_DBG("vm%" PRIu32 " vcpu%" PRIu64 " pcpu%u: thread created priority=%d slice=%" PRIu32,
		vm->config->id, config->id, vcpu_data->lcpu, priority, slice_ticks);
	return 0;

abort:
	k_thread_abort(&object->kernel);
	(void)k_thread_join(&object->kernel, K_NO_WAIT);
	thread_free(object);
	return ret;
}

void zvisor_vcpu_thread_prepare(struct zvisor_vcpu_thread *thread)
{
	const struct zvisor_vcpu *vcpu;
	struct zvisor_vcpu_data *vcpu_data;
	enum zvisor_vcpu_thread_state state;
	uint32_t run_seq;
	k_spinlock_key_t key;
	int ret;

	if (thread == NULL || thread->owner == NULL) {
		return;
	}
	state = zvisor_vcpu_thread_state_get(thread);
	if (state == ZVISOR_VCPU_THREAD_RUNNING ||
	    state == ZVISOR_VCPU_THREAD_DESTROYED) {
		/*
		 * An active start cycle owns the stop flags and the queued RUN
		 * event; clearing either would cancel a request that is already
		 * in progress.
		 */
		return;
	}
	vcpu = thread->owner;
	vcpu_data = vcpu->data;
	run_seq = (uint32_t)atomic_get(&thread->run_seq);
	if (!thread->kernel_started) {
		ret = thread_state_transition(thread,
			(uint32_t)BIT(ZVISOR_VCPU_THREAD_CREATED) |
			(uint32_t)BIT(ZVISOR_VCPU_THREAD_PREPARED) |
			(uint32_t)BIT(ZVISOR_VCPU_THREAD_PARKED),
			ZVISOR_VCPU_THREAD_PREPARED);
	} else {
		ret = thread_state_transition(thread,
			(uint32_t)BIT(ZVISOR_VCPU_THREAD_PARKED) |
			(uint32_t)BIT(ZVISOR_VCPU_THREAD_PREPARED),
			ZVISOR_VCPU_THREAD_PREPARED);
	}
	if (ret != 0) {
		return;
	}
	key = k_spin_lock(&vcpu->vm->data->lock);
	vcpu_data->stop_requested = false;
	k_spin_unlock(&vcpu->vm->data->lock, key);
	thread_events_clear(thread, UINT32_MAX);

	/*
	 * A concurrent start may have published RUNNING and its RUN event
	 * while the event set was cleared. Restore the wake-up for that cycle.
	 */
	if (zvisor_vcpu_thread_state_get(thread) == ZVISOR_VCPU_THREAD_RUNNING &&
	    (uint32_t)atomic_get(&thread->run_seq) != run_seq) {
		(void)k_event_post(&thread->events, (uint32_t)ZVISOR_VCPU_THREAD_EVENT_RUN);
	}
}

int zvisor_vcpu_thread_start(struct zvisor_vcpu_thread *thread)
{
	const struct zvisor_vcpu *vcpu;
	enum zvisor_vcpu_thread_state state;

	if (thread == NULL || thread->owner == NULL) {
		return -EINVAL;
	}
	state = zvisor_vcpu_thread_state_get(thread);
	if (state == ZVISOR_VCPU_THREAD_DESTROYED) {
		return -EINVAL;
	}
	vcpu = thread->owner;
	if (state != ZVISOR_VCPU_THREAD_RUNNING &&
	    state != ZVISOR_VCPU_THREAD_PREPARED) {
		zvisor_vcpu_thread_prepare(thread);
	}
	if (thread_state_transition(thread, (uint32_t)BIT(ZVISOR_VCPU_THREAD_PREPARED),
				    ZVISOR_VCPU_THREAD_RUNNING) != 0) {
		return 0;
	}
	/*
	 * The generation advances before RUN is posted so the thread can tell
	 * a new start from a stale event left over by a previous cycle.
	 */
	(void)atomic_inc(&thread->run_seq);
	if (!thread->kernel_started) {
		thread->kernel_started = true;
		k_thread_start(&thread->kernel);
		return 0;
	}
	thread_events_clear(thread, (uint32_t)ZVISOR_VCPU_THREAD_EVENT_STOP_ACK);
	(void)k_event_post(&thread->events, (uint32_t)ZVISOR_VCPU_THREAD_EVENT_RUN);
	LOG_DBG("vm%" PRIu32 " vcpu%" PRIu64 ": thread restarted", vcpu->vm->config->id,
		vcpu->config->id);
	return 0;
}

int zvisor_vcpu_thread_stop(struct zvisor_vcpu_thread *thread, k_timeout_t timeout)
{
	const struct zvisor_vcpu *vcpu;
	k_timepoint_t deadline = sys_timepoint_calc(timeout);
	k_spinlock_key_t key;
	uint32_t target;
	int status = 0;

	if (thread == NULL || thread->owner == NULL) {
		return -EINVAL;
	}
	vcpu = thread->owner;
	if (&thread->kernel == k_current_get()) {
		return -EBUSY;
	}
	/*
	 * Every stop request owns a generation. Only a park that acknowledged
	 * this generation or a later one satisfies the request, so an event
	 * left over by an earlier stop cycle cannot report success.
	 */
	target = (uint32_t)atomic_inc(&thread->stop_req_seq) + 1U;
	key = k_spin_lock(&vcpu->vm->data->lock);
	vcpu->data->stop_requested = true;
	k_spin_unlock(&vcpu->vm->data->lock, key);

	if (zvisor_vcpu_thread_state_get(thread) == ZVISOR_VCPU_THREAD_PARKED) {
		(void)atomic_set(&thread->stop_ack_seq, (atomic_val_t)target);
		return 0;
	}
	thread_events_clear(thread, (uint32_t)ZVISOR_VCPU_THREAD_EVENT_STOP_ACK);
	(void)k_event_post(&thread->events, (uint32_t)ZVISOR_VCPU_THREAD_EVENT_STOP);
	zvisor_vcpu_thread_signal(thread);

	if (!thread->kernel_started) {
		(void)thread_state_transition(thread,
			(uint32_t)BIT(ZVISOR_VCPU_THREAD_CREATED) |
			(uint32_t)BIT(ZVISOR_VCPU_THREAD_PREPARED) |
			(uint32_t)BIT(ZVISOR_VCPU_THREAD_PARKED),
			ZVISOR_VCPU_THREAD_PARKED);
		(void)atomic_set(&thread->stop_ack_seq, (atomic_val_t)target);
		return 0;
	}
	if (thread_state_transition(thread,
				    (uint32_t)BIT(ZVISOR_VCPU_THREAD_PREPARED) |
				    (uint32_t)BIT(ZVISOR_VCPU_THREAD_PARKED),
				    ZVISOR_VCPU_THREAD_PARKED) == 0) {
		(void)atomic_set(&thread->stop_ack_seq, (atomic_val_t)target);
		return 0;
	}
	for (;;) {
		if (zvisor_vcpu_thread_state_get(thread) == ZVISOR_VCPU_THREAD_PARKED &&
		    atomic_get(&thread->stop_ack_seq) >= (atomic_val_t)target) {
			break;
		}
		if (sys_timepoint_expired(deadline)) {
			status = -ETIMEDOUT;
			break;
		}
		(void)thread_events_wait(thread, (uint32_t)ZVISOR_VCPU_THREAD_EVENT_STOP_ACK,
					 sys_timepoint_timeout(deadline));
		thread_events_clear(thread, (uint32_t)ZVISOR_VCPU_THREAD_EVENT_STOP_ACK);
	}
	if (status == 0) {
		LOG_DBG("vm%" PRIu32 " vcpu%" PRIu64 ": thread parked",
			vcpu->vm->config->id, vcpu->config->id);
	} else {
		LOG_ERR("vm%" PRIu32 " vcpu%" PRIu64
			": thread stop acknowledgment timed out",
			vcpu->vm->config->id, vcpu->config->id);
	}
	return status;
}

int zvisor_vcpu_thread_destroy(struct zvisor_vcpu_thread *thread)
{
	const struct zvisor_vcpu *vcpu;
	int ret;

	if (thread == NULL || thread->owner == NULL ||
	    zvisor_vcpu_thread_state_get(thread) == ZVISOR_VCPU_THREAD_DESTROYED) {
		return -EINVAL;
	}
	vcpu = thread->owner;
	if (!thread->kernel_started) {
		k_thread_abort(&thread->kernel);
		(void)k_thread_join(&thread->kernel, K_NO_WAIT);
	} else {
		zvisor_vcpu_stop_request(vcpu);
		(void)k_event_post(&thread->events,
				   (uint32_t)ZVISOR_VCPU_THREAD_EVENT_DESTROY);
		zvisor_vcpu_thread_signal(thread);
		ret = k_thread_join(&thread->kernel, K_FOREVER);
		if (ret != 0) {
			return ret;
		}
	}
	LOG_DBG("vm%" PRIu32 " vcpu%" PRIu64 ": thread destroyed",
		vcpu->vm->config->id, vcpu->config->id);
	thread_free(thread);
	return 0;
}

bool zvisor_arch_vcpu_stop_requested(const struct zvisor_vcpu *vcpu)
{
	return vcpu != NULL && zvisor_vcpu_is_stopping(vcpu);
}

bool zvisor_arch_vcpu_entry_allowed(const struct zvisor_vcpu *vcpu)
{
	struct zvisor_vcpu_data *vcpu_data;
	struct zvisor_vm_data *vm_data;
	k_spinlock_key_t key;
	bool allowed;

	if (vcpu == NULL) {
		return false;
	}
	vcpu_data = vcpu->data;
	vm_data = vcpu->vm->data;
	key = k_spin_lock(&vm_data->lock);
	allowed = !vm_data->stop_requested && !vm_data->fault_pending &&
		  !vcpu_data->stop_requested &&
		  vm_data->state == ZVISOR_VM_RUNNING &&
		  vcpu_data->state == ZVISOR_VCPU_RUNNING &&
		  !vcpu_data->starting && vcpu_data->executing;
	k_spin_unlock(&vm_data->lock, key);
	return allowed;
}

bool zvisor_arch_vcpu_ipi_clear(const struct zvisor_vcpu *vcpu)
{
	struct zvisor_vcpu_thread *thread = zvisor_vcpu_thread_get(vcpu);

	return thread != NULL &&
	       k_event_clear(&thread->events, (uint32_t)ZVISOR_VCPU_THREAD_EVENT_WAKE) != 0U;
}

static void thread_signal_locked(struct zvisor_vcpu_thread *thread)
{
	const struct zvisor_vcpu *owner;
	unsigned int target;

	if (thread == NULL) {
		return;
	}
	owner = thread->owner;
	if (owner == NULL) {
		return;
	}
	(void)k_event_post(&thread->events, (uint32_t)ZVISOR_VCPU_THREAD_EVENT_WAKE);
	target = owner->data->lcpu;

	/* A local wake is already observed by the current CPU. A remote CPU
	 * always receives a directed reschedule IPI; the wake event is
	 * re-sampled at every safe point.
	 */
	if (target != ZVISOR_LCPU_NONE && target < arch_num_cpus() &&
	    target != arch_curr_cpu()->id) {
		arch_sched_directed_ipi((uint32_t)BIT(target));
	}
}

void zvisor_vcpu_thread_signal(struct zvisor_vcpu_thread *thread)
{
	k_spinlock_key_t key;

	if (thread == NULL) {
		return;
	}
	key = k_spin_lock(&thread_lock);
	thread_signal_locked(thread);
	k_spin_unlock(&thread_lock, key);
}

int zvisor_vcpu_threads_create(const struct zvisor_vm *vm)
{
	int ret;

	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		struct zvisor_vcpu_thread *thread = NULL;

		ret = zvisor_vcpu_thread_create(vm, vm->config->vcpus[i].config, &thread);
		if (ret != 0) {
			for (size_t j = 0U; j < i; j++) {
				struct zvisor_vcpu_thread *live =
					zvisor_vcpu_thread_get(&vm->config->vcpus[j]);

				if (live != NULL) {
					(void)zvisor_vcpu_thread_destroy(live);
				}
			}
			return ret;
		}
	}
	return 0;
}

int zvisor_vcpu_threads_ensure(const struct zvisor_vm *vm)
{
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		struct zvisor_vcpu_thread *thread = NULL;
		int ret;

		if (zvisor_vcpu_thread_get(&vm->config->vcpus[i]) != NULL) {
			continue;
		}
		ret = zvisor_vcpu_thread_create(vm, vm->config->vcpus[i].config,
						&thread);
		if (ret != 0) {
			return ret;
		}
	}
	return 0;
}

int zvisor_vcpu_threads_start(const struct zvisor_vm *vm)
{
	const struct zvisor_vcpu *boot = vm->config->boot.vcpu;
	enum zvisor_vm_state state = zvisor_vm_state_get(vm);
	k_spinlock_key_t key;
	int ret;

	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		const struct zvisor_vcpu *vcpu = &vm->config->vcpus[i];
		unsigned int lcpu = vcpu->data->lcpu;

		if (lcpu == ZVISOR_LCPU_NONE || lcpu >= arch_num_cpus()) {
			LOG_ERR("vm%" PRIu32 " vcpu%" PRIu64 ": pcpu%u is not available",
				vm->config->id, vcpu->config->id, lcpu);
			return -EINVAL;
		}
	}
	if (state != ZVISOR_VM_READY && state != ZVISOR_VM_STOPPED &&
	    state != ZVISOR_VM_RUNNING) {
		return -EALREADY;
	}
	if (state == ZVISOR_VM_RUNNING) {
		for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
			if (zvisor_vcpu_is_stopping(&vm->config->vcpus[i])) {
				return -EBUSY;
			}
		}
		return 0;
	}
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		struct zvisor_vcpu_thread *thread =
			zvisor_vcpu_thread_get(&vm->config->vcpus[i]);

		if (thread == NULL) {
			return -EINVAL;
		}
		zvisor_vcpu_thread_prepare(thread);
	}
	key = k_spin_lock(&vm->data->lock);
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		const struct zvisor_vcpu_data *data = vm->config->vcpus[i].data;

		if (data->state != ZVISOR_VCPU_OFFLINE || data->starting ||
		    data->executing) {
			k_spin_unlock(&vm->data->lock, key);
			return -EBUSY;
		}
	}
	k_spin_unlock(&vm->data->lock, key);
	ret = zvisor_arch_vcpu_reset(boot, &vm->config->boot.params);
	if (ret != 0) {
		int cleanup = zvisor_arch_vm_stop(vm);

		if (cleanup != 0) {
			zvisor_vm_state_set(vm, ZVISOR_VM_FAULTED);
			return cleanup;
		}
		return ret;
	}
	key = k_spin_lock(&vm->data->lock);
	boot->data->boot = vm->config->boot.params;
	boot->data->starting = false;
	boot->data->state = ZVISOR_VCPU_RUNNING;
	vm->data->state = ZVISOR_VM_RUNNING;
	vm->data->stop_requested = false;
	k_spin_unlock(&vm->data->lock, key);
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		const struct zvisor_vcpu *vcpu = &vm->config->vcpus[i];
		struct zvisor_vcpu_thread *thread = zvisor_vcpu_thread_get(vcpu);

		if (thread == NULL) {
			(void)zvisor_vm_fault_request(vm);
			return -EINVAL;
		}
		ret = zvisor_vcpu_thread_start(thread);
		if (ret != 0) {
			(void)zvisor_vm_fault_request(vm);
			return ret;
		}
	}
	return 0;
}

void zvisor_vcpu_threads_stop_request(const struct zvisor_vm *vm)
{
	k_spinlock_key_t key = k_spin_lock(&vm->data->lock);

	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		const struct zvisor_vcpu *vcpu = &vm->config->vcpus[i];

		vcpu->data->stop_requested = true;
	}
	k_spin_unlock(&vm->data->lock, key);
	LOG_DBG("vm%" PRIu32 ": thread stop requested count=%zu", vm->config->id,
		vm->config->vcpu_count);
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		struct zvisor_vcpu_thread *thread =
			zvisor_vcpu_thread_get(&vm->config->vcpus[i]);

		if (thread != NULL) {
			(void)k_event_post(&thread->events,
					   (uint32_t)ZVISOR_VCPU_THREAD_EVENT_STOP);
			zvisor_vcpu_thread_signal(thread);
		} else {
			zvisor_vcpu_wake(&vm->config->vcpus[i]);
		}
	}
}

int zvisor_vcpu_threads_stop(const struct zvisor_vm *vm, k_timeout_t timeout)
{
	k_timepoint_t deadline = sys_timepoint_calc(timeout);
	int ret;

	zvisor_vcpu_threads_stop_request(vm);
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		const struct zvisor_vcpu *vcpu = &vm->config->vcpus[i];
		struct zvisor_vcpu_thread *thread = zvisor_vcpu_thread_get(vcpu);

		if (thread == NULL) {
			continue;
		}
		if (&thread->kernel == k_current_get()) {
			continue;
		}
		ret = zvisor_vcpu_thread_stop(thread, sys_timepoint_timeout(deadline));
		if (ret != 0) {
			LOG_ERR("vm%" PRIu32 " vcpu%" PRIu64 ": thread stop failed (%d)",
				vm->config->id, vcpu->config->id, ret);
			return ret;
		}
	}
	return 0;
}

int zvisor_vcpu_threads_destroy(const struct zvisor_vm *vm)
{
	int status = 0;

	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		struct zvisor_vcpu_thread *thread =
			zvisor_vcpu_thread_get(&vm->config->vcpus[i]);
		int ret;

		if (thread == NULL) {
			continue;
		}
		ret = zvisor_vcpu_thread_destroy(thread);
		if (ret != 0) {
			LOG_ERR("vm%" PRIu32 " vcpu%" PRIu64 ": thread destroy failed (%d)",
				vm->config->id, vm->config->vcpus[i].config->id, ret);
			if (status == 0) {
				status = ret;
			}
		}
	}
	return status;
}

void zvisor_vcpu_wake(const struct zvisor_vcpu *vcpu)
{
	struct zvisor_vcpu_thread *thread;
	k_spinlock_key_t key;

	if (vcpu == NULL) {
		return;
	}
	key = k_spin_lock(&thread_lock);
	thread = thread_lookup_locked(vcpu);
	thread_signal_locked(thread);
	k_spin_unlock(&thread_lock, key);
}

void zvisor_vm_wake(const struct zvisor_vm *vm)
{
	if (vm == NULL || vm->config == NULL) {
		return;
	}
	zvisor_arch_vm_dev_irq_notify(vm);
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		if (zvisor_vcpu_is_active(&vm->config->vcpus[i])) {
			zvisor_vcpu_wake(&vm->config->vcpus[i]);
		}
	}
}
