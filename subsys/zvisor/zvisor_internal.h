/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Internal ZVisor core subsystem interfaces.
 */

#ifndef ZEPHYR_SUBSYS_ZVISOR_ZVISOR_INTERNAL_H_
#define ZEPHYR_SUBSYS_ZVISOR_ZVISOR_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/zvisor/internal/arch.h>
#include <zephyr/zvisor/internal/vcpu.h>
#include <zephyr/zvisor/internal/vm.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

/**
 * @name Host CPU Partitioning
 * @{
 */

/** Compute the Host logical CPU mask and validate static CPU assignments. */
int zvisor_cpu_init(uint32_t *hosts);

/** Release vCPU threads to allow Guest entry after startup completes. */
void zvisor_cpu_release(uint32_t hosts);

/** Abort Host CPU handoff on startup failure (no op when CPU 0 remains owned by the Host). */
void zvisor_cpu_abort(uint32_t hosts);

/** Return whether Host CPU handoff was aborted before release. */
bool zvisor_cpu_handoff_aborted(void);

/** @} */

/**
 * @name VM Registration and State Management
 * @{
 */

/** Sentinel state for a VM that has not been prepared or initialized. */
#define ZVISOR_VM_STATE_UNSET ((enum zvisor_vm_state)0)

/**
 * @brief Return whether ZVisor has finished initializing the static VM set.
 *
 * @retval true System initialization completed and the static VM set is valid.
 * @retval false System initialization is still running or failed.
 */
bool zvisor_vms_ready(void);

/** Release vCPU threads waiting for the Host to allow Guest entry. */
void zvisor_vcpu_threads_boot_complete(void);

/**
 * @brief Prepare one VM before completing static VM set initialization.
 *
 * Resolves virtual device backends, validates the embedded payload,
 * initializes each VM's synchronization primitives and vCPU state, and resolves
 * physical CPU assignments.
 *
 * @param vm Nonnull VM to prepare.
 *
 * @retval 0 The VM is prepared in @ref ZVISOR_VM_DEFINED.
 * @retval -EINVAL @p vm has invalid region, device, or payload metadata.
 * @retval -EBUSY @p vm is already initialized in a live state.
 * @retval -ENODEV A declared virtual device has no registered backend.
 * @retval -ERANGE Payload bounds overflow or a CPU identity is out of range.
 * @retval -EACCES The boot entry is outside executable private RAM.
 */
int zvisor_vm_prepare(const struct zvisor_vm *vm);

/**
 * @brief Internal create helper used during ZVisor autostart.
 *
 * Reuses the VM control mutex and fault completion handling without
 * requiring system initialization to have completed.
 *
 * @param vm Managed VM to create.
 *
 * @retval 0 Runtime resources are allocated and the VM is @ref ZVISOR_VM_READY.
 * @retval <0 Negative errno on failure.
 */
int zvisor_vm_create_internal(const struct zvisor_vm *vm);

/**
 * @brief Internal start helper used during ZVisor autostart.
 *
 * Reuses the VM control mutex and fault completion handling without
 * requiring system initialization to have completed.
 *
 * @param vm Managed VM to start.
 *
 * @retval 0 The VM is @ref ZVISOR_VM_RUNNING.
 * @retval <0 Negative errno on failure.
 */
int zvisor_vm_start_internal(const struct zvisor_vm *vm);

/**
 * @brief Internal destroy helper used during ZVisor autostart cleanup.
 *
 * Reuses the VM control mutex and fault completion handling without
 * requiring system initialization to have completed.
 *
 * @param vm Managed VM to destroy.
 *
 * @retval 0 Runtime resources are released and the VM is @ref ZVISOR_VM_DEFINED.
 * @retval <0 Negative errno on failure.
 */
int zvisor_vm_destroy_internal(const struct zvisor_vm *vm);

/**
 * @brief Set a new lifecycle state for a VM.
 *
 * Clears stop request latches, clears any latched fault when entering
 * @ref ZVISOR_VM_READY or @ref ZVISOR_VM_DEFINED, and posts the fault event
 * when entering @ref ZVISOR_VM_FAULTED.
 *
 * @param vm Target VM.
 * @param state New lifecycle state to set.
 */
void zvisor_vm_state_set(const struct zvisor_vm *vm, enum zvisor_vm_state state);

/**
 * @brief Return the number of VM operations currently admitted.
 *
 * @param vm Target VM.
 *
 * @return Current admitted operation reference count.
 */
uint32_t zvisor_vm_active_ops(const struct zvisor_vm *vm);

/** @} */

/**
 * @name VM Fault Handling
 * @{
 */

/**
 * @brief Complete a latched fault once the reporting vCPU has parked.
 *
 * The current lifecycle owner handles quiescence if the control mutex is busy.
 *
 * @param vm Target VM.
 * @param deadline Deadline for quiescing the VM.
 */
void zvisor_vm_fault_try_finish(const struct zvisor_vm *vm, k_timepoint_t deadline);

/**
 * @brief Latch a fault and stop request on a running VM without blocking.
 *
 * Closes operation admission and signals @ref zvisor_vm_data::fault_event so
 * waiters observe the fault immediately.
 *
 * @param vm Nonnull target VM.
 *
 * @retval true A new fault was latched on a @ref ZVISOR_VM_RUNNING VM.
 * @retval false @p vm is not running or already has a latched fault.
 */
bool zvisor_vm_fault_request(const struct zvisor_vm *vm);

/**
 * @brief Request an asynchronous Guest initiated VM power transition.
 *
 * Closes operation admission and requests every vCPU thread to stop. The
 * boot vCPU thread completes the transition after acknowledging its stop.
 *
 * @param vm Nonnull target VM.
 * @param action Requested power transition (@ref ZVISOR_VM_POWER_OFF or
 *        @ref ZVISOR_VM_POWER_RESET).
 *
 * @retval true A new power action was latched.
 * @retval false @p action is invalid, or @p vm is not running, already
 *         stopping/faulted, or already has a pending power action.
 */
bool zvisor_vm_power_request(const struct zvisor_vm *vm,
			     enum zvisor_vm_power_action action);

/**
 * @brief Process a pending power request from the parked boot vCPU thread.
 *
 * @param vm VM owned by the calling boot vCPU.
 *
 * @retval true The request was handled or no request remains.
 * @retval false Retry when the lifecycle owner wakes the boot vCPU.
 */
bool zvisor_vm_power_finish(const struct zvisor_vm *vm);

/** @} */

/**
 * @name Guest Payload and Private RAM
 * @{
 */

/**
 * @brief Copy callback used by zvisor_payload_load().
 *
 * @param destination_hpa Destination Host physical address.
 * @param source Pointer to payload bytes in Host memory.
 * @param size Number of bytes to copy.
 *
 * @retval 0 Copy succeeded.
 * @retval <0 Negative errno on copy failure.
 */
typedef int (*zvisor_payload_copy_t)(uint64_t destination_hpa,
				     const void *source, size_t size);

/**
 * @brief Validate a VM's embedded payload placement and boot entry point.
 *
 * Verifies that the payload fits inside private nonshareable RAM and that
 * the boot entry lies in executable private RAM and passes architecture checks.
 *
 * @param vm Nonnull VM to validate.
 *
 * @retval 0 Payload placement and boot entry are valid.
 * @retval -EINVAL Payload bounds are NULL or the payload does not fit in private RAM.
 * @retval -ERANGE Payload bounds are empty or invalid.
 * @retval -EACCES Boot entry is unmapped, nonexecutable, shareable, or misaligned.
 */
int zvisor_payload_validate(const struct zvisor_vm *vm);

/**
 * @brief Copy a VM's embedded Guest payload into its private RAM.
 *
 * @param vm Nonnull target VM.
 * @param copy Nonnull copy callback transferring bytes to Host physical memory.
 *
 * @retval 0 Payload was copied successfully.
 * @retval -EINVAL Payload bounds are NULL.
 * @retval -ERANGE Payload bounds are empty or inverted.
 * @retval -EACCES Payload target lies outside private RAM or overflows HPA.
 * @retval -EIO @p copy returned a positive status.
 * @retval <0 Negative errno returned by @p copy.
 */
int zvisor_payload_load(const struct zvisor_vm *vm, zvisor_payload_copy_t copy);

/**
 * @brief Zero every private nonshareable RAM region of a VM.
 *
 * @param vm Nonnull target VM.
 *
 * @retval 0 All private RAM regions were cleared.
 * @retval -EINVAL A region has no valid Host backing.
 * @retval -ERANGE A Host physical range cannot be represented.
 * @retval -ENOTSUP A region has no direct physical backing.
 */
int zvisor_private_ram_clear(const struct zvisor_vm *vm);

/** @} */

/**
 * @name vCPU Execution and Lifecycle
 * @{
 */

/**
 * @brief Return whether a Host stop request is latched on a vCPU.
 *
 * @param vcpu vCPU to query; must belong to an initialized VM.
 *
 * @retval true A stop request is pending on @p vcpu.
 * @retval false No stop request is pending on @p vcpu.
 */
static inline bool zvisor_vcpu_is_stopping(const struct zvisor_vcpu *vcpu)
{
	return atomic_get(&vcpu->data->entry_state) == ZVISOR_VCPU_ENTRY_STOPPING;
}

/** Revoke Guest entry and latch a stop request while holding the VM lock. */
static inline void zvisor_vcpu_stop_locked(const struct zvisor_vcpu *vcpu)
{
	(void)atomic_set(&vcpu->data->entry_state, ZVISOR_VCPU_ENTRY_STOPPING);
}

/** Prevent all vCPUs from reentering the Guest while holding the VM lock. */
static inline void zvisor_vcpus_stop_locked(const struct zvisor_vm *vm)
{
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		zvisor_vcpu_stop_locked(&vm->config->vcpus[i]);
	}
}

/**
 * @brief Initialize core and architecture state for one vCPU.
 *
 * Resets logical CPU assignment, core flags, and lifecycle state to
 * @ref ZVISOR_VCPU_OFFLINE, then invokes zvisor_arch_vcpu_init().
 *
 * @param vcpu vCPU to initialize.
 */
void zvisor_vcpu_init(const struct zvisor_vcpu *vcpu);

/**
 * @brief Reset core runtime state of one vCPU back to @ref ZVISOR_VCPU_OFFLINE.
 *
 * Clears boot parameters and execution, starting, and stop flags under the
 * owning VM lock.
 *
 * @param vcpu vCPU to reset.
 */
void zvisor_vcpu_reset(const struct zvisor_vcpu *vcpu);

/**
 * @brief Admit and execute one Guest run slice on a vCPU.
 *
 * Validates VM and vCPU admission, marks the vCPU as executing, invokes
 * zvisor_arch_vcpu_run(), and updates vCPU power state on
 * @ref ZVISOR_EXIT_CPU_OFF.
 *
 * @param vcpu Nonnull vCPU to execute.
 * @param[out] reason Nonnull destination for the Guest exit reason on success.
 *
 * @retval 0 Guest exited normally and @p reason was populated.
 * @retval -ECANCELED The VM or vCPU is stopping, faulted, or not running.
 * @retval -EBUSY @p vcpu is already executing.
 * @retval -EAGAIN @p vcpu is offline or starting.
 * @retval <0 Negative errno returned by zvisor_arch_vcpu_run().
 */
int zvisor_vcpu_run(const struct zvisor_vcpu *vcpu, enum zvisor_exit_reason *reason);

/**
 * @brief Latch a stop request on one vCPU.
 *
 * @param vcpu Target vCPU.
 */
void zvisor_vcpu_stop_request(const struct zvisor_vcpu *vcpu);

/** @} */

/**
 * @name vCPU Thread Wrapper
 * @{
 */

/** Lifecycle state of the thread wrapper. */
enum zvisor_vcpu_thread_state {
	/** The wrapper exists; the kernel thread has not been started. */
	ZVISOR_VCPU_THREAD_CREATED,
	/** The wrapper is ready for its next start. */
	ZVISOR_VCPU_THREAD_PREPARED,
	/** The thread executes the Guest run loop. */
	ZVISOR_VCPU_THREAD_RUNNING,
	/** The thread acknowledged a stop and waits for the next run. */
	ZVISOR_VCPU_THREAD_PARKED,
	/** The thread left its park loop and must be joined. */
	ZVISOR_VCPU_THREAD_DESTROYED,
};

/** Private execution object of one vCPU; owns the Zephyr thread. */
struct zvisor_vcpu_thread {
	/** Underlying Zephyr kernel thread object. */
	struct k_thread kernel;
	/** Dedicated stack buffer backing @ref kernel. */
	k_thread_stack_t *stack;
	/** Owning vCPU descriptor bound to this wrapper. */
	const struct zvisor_vcpu *owner;
	/** Drives lifecycle transitions and blocked Guest waits. */
	struct k_event events;
	/** Current lifecycle state from @ref zvisor_vcpu_thread_state. */
	atomic_t state;
	/** True after k_thread_start() was called and before it exits. */
	bool kernel_started;
	/** True while a thread slot is reserved during creation. */
	bool reserved;
	/** Generation counter incremented on each start cycle. */
	atomic_t run_seq;
	/** Generation counter incremented on each stop request. */
	atomic_t stop_req_seq;
	/** Highest stop generation acknowledged when parking. */
	atomic_t stop_ack_seq;
	/** Zephyr thread priority assigned to @ref kernel. */
	int priority;
};

/**
 * @brief Return the live thread wrapper of a vCPU.
 *
 * @param vcpu vCPU to query.
 *
 * @return Live thread wrapper, or NULL when none exists.
 */
struct zvisor_vcpu_thread *zvisor_vcpu_thread_get(const struct zvisor_vcpu *vcpu);

/**
 * @brief Return the current lifecycle state of a thread wrapper.
 *
 * @param thread Thread wrapper to query.
 *
 * @return Current state from @ref zvisor_vcpu_thread_state.
 */
enum zvisor_vcpu_thread_state zvisor_vcpu_thread_state_get(const struct zvisor_vcpu_thread *thread);

/**
 * @brief Return whether the vCPU thread is waiting for a Guest wake event.
 *
 * @param thread Thread wrapper to query.
 *
 * @retval true The thread is currently blocked in its Guest wait state.
 * @retval false The thread is not waiting or @p thread is NULL.
 */
static inline bool zvisor_vcpu_thread_is_waiting(const struct zvisor_vcpu_thread *thread)
{
	return thread != NULL && thread->owner != NULL &&
	       atomic_get(&thread->owner->data->waiting) != 0;
}

/**
 * @brief Return whether a wake event is pending observation by the thread.
 *
 * @param thread Thread wrapper to query.
 *
 * @retval true The vCPU has an unconsumed kick.
 * @retval false No wake event is pending or @p thread is NULL.
 */
static inline bool zvisor_vcpu_thread_ipi_pending(const struct zvisor_vcpu_thread *thread)
{
	return thread != NULL && thread->owner != NULL &&
	       atomic_get(&thread->owner->data->pending_kick) != 0;
}

/**
 * @brief Wake the Zephyr thread from any hold wait.
 *
 * Posts the thread wake event and sends a directed reschedule IPI when the
 * owning vCPU runs on another CPU. Safe from thread or ISR context.
 *
 * @param thread Target thread wrapper; ignored when NULL.
 */
void zvisor_vcpu_thread_signal(struct zvisor_vcpu_thread *thread);

/** @} */

/**
 * @name vCPU Thread Set Control
 * @{
 */

/**
 * @brief Create backing Zephyr threads for every vCPU of a VM.
 *
 * Rolls back and destroys any already created threads on failure.
 *
 * @param vm Target VM.
 *
 * @retval 0 All vCPU threads were created.
 * @retval <0 Negative errno on thread creation failure.
 */
int zvisor_vcpu_threads_create(const struct zvisor_vm *vm);

/**
 * @brief Create backing threads for any vCPUs of a VM that currently lack one.
 *
 * Used during recovery or reset when an earlier fault or teardown removed
 * individual thread wrappers.
 *
 * @param vm Target VM.
 *
 * @retval 0 Every vCPU of @p vm has a live thread wrapper.
 * @retval <0 Negative errno on thread creation failure.
 */
int zvisor_vcpu_threads_ensure(const struct zvisor_vm *vm);

/**
 * @brief Prepare and start every vCPU thread of a VM.
 *
 * Resets the boot vCPU architecture context, enters @ref ZVISOR_VM_RUNNING,
 * and starts all vCPU thread wrappers.
 *
 * @param vm Target VM.
 *
 * @retval 0 All vCPU threads started and the VM is @ref ZVISOR_VM_RUNNING.
 * @retval -EINVAL A vCPU has an unavailable CPU or missing thread wrapper.
 * @retval -EIO The VM is faulted.
 * @retval -EALREADY The VM is not in READY, STOPPED, or RUNNING state.
 * @retval -EBUSY A vCPU is still active or stopping.
 * @retval <0 Negative errno from architecture reset or thread start.
 */
int zvisor_vcpu_threads_start(const struct zvisor_vm *vm);

/**
 * @brief Latch a stop request for every vCPU of a VM and wake their threads.
 *
 * @param vm Target VM.
 */
void zvisor_vcpu_threads_stop_request(const struct zvisor_vm *vm);

/**
 * @brief Request every vCPU thread of a VM to stop and wait until all park.
 *
 * Skips waiting on the calling thread when invoked from a vCPU thread itself.
 *
 * @param vm Target VM.
 * @param timeout Maximum time to wait for all threads to park.
 *
 * @retval 0 Every other vCPU thread parked before the deadline.
 * @retval -ETIMEDOUT At least one vCPU thread did not park in time.
 * @retval <0 Negative errno on thread stop failure.
 */
int zvisor_vcpu_threads_stop(const struct zvisor_vm *vm, k_timeout_t timeout);

/**
 * @brief Destroy and join every vCPU thread owned by a VM.
 *
 * Attempts to destroy every thread even if one fails and returns the first
 * error encountered.
 *
 * @param vm Target VM.
 *
 * @retval 0 All vCPU threads were destroyed.
 * @retval <0 First negative errno on thread destruction failure.
 */
int zvisor_vcpu_threads_destroy(const struct zvisor_vm *vm);

/** @} */

/**
 * @name Virtual Device Lifecycle
 * @{
 */

/**
 * @brief Create backend instances for every virtual device owned by a VM.
 *
 * Destroys any already created device instances if creation fails.
 *
 * @param vm Target VM.
 *
 * @retval 0 All virtual device instances were created.
 * @retval -EINVAL A virtual device has no resolved backend API.
 * @retval <0 Negative errno returned by zvisor_vdev_api::create.
 */
int zvisor_vdev_create_all(const struct zvisor_vm *vm);

/**
 * @brief Reset every instantiated virtual device owned by a VM.
 *
 * @param vm Target VM.
 */
void zvisor_vdev_reset_all(const struct zvisor_vm *vm);

/**
 * @brief Destroy every virtual device instance owned by a VM in reverse order.
 *
 * @param vm Target VM.
 */
void zvisor_vdev_destroy_all(const struct zvisor_vm *vm);

/** @} */

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SUBSYS_ZVISOR_ZVISOR_INTERNAL_H_ */
