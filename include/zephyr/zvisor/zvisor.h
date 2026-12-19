/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Public ZVisor hypervisor API.
 * @ingroup zvisor_apis
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_ZVISOR_H_
#define ZEPHYR_INCLUDE_ZVISOR_ZVISOR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/clock.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup zvisor_apis ZVisor
 * @since 4.6
 * @version 0.1.0
 * @ingroup os_services
 * @{
 */

/**
 * @name Types and State
 * @{
 */

/** Opaque handle to a statically configured virtual machine. */
struct zvisor_vm;

/**
 * @brief VM lifecycle state.
 *
 * Value 0 is reserved so a zeroed @ref zvisor_vm_status cannot alias
 * a valid lifecycle state.
 *
 * System initialization loads accepted VMs into @ref ZVISOR_VM_DEFINED.
 * The normal lifecycle is:
 *
 *   DEFINED -> READY -> RUNNING
 *
 * A running VM enters @ref ZVISOR_VM_STOPPED after Guest execution stops, or
 * @ref ZVISOR_VM_FAULTED after a lifecycle or Guest execution failure. Reset
 * returns to @ref ZVISOR_VM_READY while retaining runtime resources; destroy
 * releases runtime resources and returns to @ref ZVISOR_VM_DEFINED.
 */
enum zvisor_vm_state {
	/** Configuration is accepted; runtime resources are not allocated. */
	ZVISOR_VM_DEFINED = 1,
	/** Runtime resources are ready; the Guest is not running. */
	ZVISOR_VM_READY = 2,
	/** vCPU threads may execute the Guest; individual vCPUs may be offline. */
	ZVISOR_VM_RUNNING = 3,
	/** Guest execution has stopped without a reported fault. */
	ZVISOR_VM_STOPPED = 4,
	/** A lifecycle or Guest execution failure requires reset or destroy. */
	ZVISOR_VM_FAULTED = 5,
};

/** Snapshot of a VM's public identity and lifecycle status. */
struct zvisor_vm_status {
	/** Numeric VM identifier from devicetree ``reg``. */
	uint32_t id;
	/** Number of configured vCPUs owned by the VM. */
	uint32_t vcpu_count;
	/** Current lifecycle state. */
	enum zvisor_vm_state state;
	/** True when a fault has been latched and awaits recovery. */
	bool fault_pending;
};

/**
 * @brief Callback used to enumerate VMs.
 *
 * Return 0 to continue enumeration or any nonzero value to stop immediately
 * and propagate that value from zvisor_vm_foreach(). Positive values are
 * recommended for early stop (such as a search match) and negative errno
 * values for errors.
 *
 * @param vm Current VM handle.
 * @param user_data Opaque argument passed to zvisor_vm_foreach().
 *
 * @return 0 to continue iteration, or a nonzero value to stop and return it.
 */
typedef int (*zvisor_vm_foreach_cb_t)(const struct zvisor_vm *vm,
				      void *user_data);

/** @} */

/**
 * @name System Status and VM Discovery
 * @{
 */

/**
 * @brief Return the result of ZVisor system initialization.
 *
 * Bring all assigned CPUs online before ZVisor initializes. An unavailable
 * CPU prevents initialization of the entire VM set.
 *
 * When @kconfig{CONFIG_ZVISOR_AUTO_START} is enabled, a VM that fails to
 * create or start is destroyed and skipped while remaining VMs continue.
 * In that case this function still returns 0 as long as at least one VM
 * started and every failed VM's cleanup succeeded; inspect individual VMs
 * with zvisor_vm_status_get() to detect partial autostart failures.
 *
 * @isr_ok
 *
 * @return Negative errno recorded when system initialization failed, when
 *         autostart cleanup failed, or when every VM failed to autostart.
 * @retval 0 System initialization succeeded (and, if
 *         @kconfig{CONFIG_ZVISOR_AUTO_START} is enabled, at least one VM
 *         started without a cleanup failure, or the VM set is empty).
 * @retval -EINPROGRESS System initialization has not completed yet.
 */
int zvisor_boot_status_get(void);

/**
 * @brief Return the logical CPUs available to Host threads.
 *
 * Each set bit @c N identifies online logical CPU @c N outside the static
 * Guest assignments. The bitmask supports up to 32 CPUs
 * (``CONFIG_MP_MAX_NUM_CPUS <= 32``), matching Zephyr's CPU mask width.
 * Bind new Host threads to one of these CPUs before starting them.
 *
 * @isr_ok
 *
 * @return The CPU mask, or zero before the VM set is initialized or when
 *         all CPUs are assigned to Guests.
 */
uint32_t zvisor_host_cpu_mask_get(void);

/**
 * @brief Look up an initialized VM by its numeric identifier.
 *
 * @isr_ok
 *
 * @param id VM identifier from devicetree ``reg``.
 *
 * @return VM handle, or NULL if not found or ZVisor has not initialized the VM set.
 */
const struct zvisor_vm *zvisor_vm_get_by_id(uint32_t id);

/**
 * @brief Iterate over all VMs accepted by ZVisor.
 *
 * Enumeration is read only and becomes available once ZVisor system
 * initialization finishes. An empty VM set succeeds with zero callbacks.
 * Iteration stops immediately when @p cb returns a nonzero value, and that
 * value is returned to the caller. No internal locks are held while invoking
 * @p cb, so the callback may save VM handles or call lifecycle APIs from
 * thread context.
 *
 * @isr_ok Provided @p cb is ISR safe and nonblocking.
 *
 * @param cb Callback invoked for each accepted VM.
 * @param user_data Opaque argument passed to @p cb.
 *
 * @return Nonzero value returned by @p cb to stop iteration early, or a
 *         negative errno that kept ZVisor from initializing the VM set.
 * @retval 0 The callback returned 0 for every accepted VM.
 * @retval -EINVAL @p cb is NULL.
 * @retval -EINPROGRESS ZVisor system initialization has not completed yet.
 */
int zvisor_vm_foreach(zvisor_vm_foreach_cb_t cb, void *user_data);

/**
 * @brief Read a VM's identity and lifecycle status atomically.
 *
 * @isr_ok
 *
 * @param vm VM handle to query.
 * @param[out] status Output buffer populated on success.
 *
 * @retval 0 @p status was populated.
 * @retval -EINVAL @p vm or @p status is NULL.
 * @retval -ENODEV @p vm is not initialized.
 */
int zvisor_vm_status_get(const struct zvisor_vm *vm,
			 struct zvisor_vm_status *status);

/** @} */

/**
 * @name VM Lifecycle Control
 * @{
 */

/**
 * @brief Allocate a VM's runtime resources and load its Guest image.
 *
 * Must be called from thread context. Lifecycle operations are serialized per
 * VM with an internal mutex and may wait for an ongoing lifecycle
 * transition on the same VM to complete.
 *
 * On failure, ZVisor rolls back allocated resources and returns the VM to
 * @ref ZVISOR_VM_DEFINED. If rollback itself fails while releasing
 * architecture resources, the VM enters @ref ZVISOR_VM_FAULTED and the
 * rollback error is returned; call zvisor_vm_destroy() to release any
 * remaining resources.
 *
 * @param vm VM to create.
 *
 * @retval 0 Runtime resources are allocated and the VM is @ref ZVISOR_VM_READY.
 * @retval -EINVAL @p vm is NULL, configuration is invalid, or called from ISR context.
 * @retval -ENODEV @p vm is not initialized or a virtual device is unavailable.
 * @retval -EALREADY The VM is not in @ref ZVISOR_VM_DEFINED.
 * @retval -EACCES The payload cannot be loaded into private RAM.
 * @retval -ENOSPC Stage 2 table or virtual interrupt capacity is exhausted.
 * @retval -EEXIST A vCPU thread slot is already assigned.
 * @retval -EBUSY A physical interrupt route or vCPU thread is in use.
 * @retval -ENOTSUP The architecture backend does not support the request.
 * @retval -ERANGE A Guest or Host address cannot be represented.
 * @retval -EIO Copying the Guest payload failed.
 */
int zvisor_vm_create(const struct zvisor_vm *vm);

/**
 * @brief Start a VM's vCPU threads.
 *
 * Must be called from thread context. Lifecycle operations are serialized per
 * VM with an internal mutex and may wait for an ongoing lifecycle
 * transition on the same VM to complete. A @ref ZVISOR_VM_STOPPED VM is
 * rebuilt from its embedded image before entry: private RAM and payload are
 * restored, architecture, timer and device state are reset, and secondary
 * vCPUs return to offline while runtime allocations are retained.
 *
 * @param vm VM to start.
 *
 * @retval 0 The VM is @ref ZVISOR_VM_RUNNING.
 * @retval -EINVAL @p vm is NULL, vCPU assignment is invalid, or called from ISR context.
 * @retval -ENODEV @p vm is not initialized.
 * @retval -EPERM The VM is @ref ZVISOR_VM_DEFINED; call zvisor_vm_create() first.
 * @retval -EACCES The payload cannot be loaded into private RAM.
 * @retval -EALREADY The VM is already @ref ZVISOR_VM_RUNNING.
 * @retval -EBUSY A vCPU is not offline or is still stopping, or Guest CPUs
 *         remain owned by the Host after an aborted zero Host CPU handoff.
 * @retval -ENOTSUP The architecture backend does not support the request.
 * @retval -ERANGE A Guest or Host address cannot be represented.
 * @retval -EIO The VM is @ref ZVISOR_VM_FAULTED or has a latched fault (use
 *         zvisor_vm_reset() or zvisor_vm_destroy()), or copying the Guest
 *         payload failed.
 * @retval -ETIMEDOUT A stopped VM could not be rebuilt or a latched fault
 *         could not finish quiescing before the deadline.
 * @retval -ECANCELED A fault canceled startup.
 */
int zvisor_vm_start(const struct zvisor_vm *vm);

/**
 * @brief Stop a VM's Guest execution while retaining runtime resources.
 *
 * Must be called from thread context. Lifecycle operations are serialized per
 * VM with an internal mutex. A timeout retains the stop request so a
 * subsequent call can finish stopping.
 *
 * @param vm VM to stop.
 *
 * @retval 0 Guest execution and admitted operations have stopped cleanly.
 * @retval -EINVAL @p vm is NULL, configuration or Stage 2 state is invalid,
 *         or called from ISR context.
 * @retval -ENODEV @p vm is not initialized.
 * @retval -EIO The VM is @ref ZVISOR_VM_FAULTED or faulted while stopping;
 *         use zvisor_vm_reset() or zvisor_vm_destroy().
 * @retval -ETIMEDOUT Quiescence did not complete before the deadline.
 */
int zvisor_vm_stop(const struct zvisor_vm *vm);

/**
 * @brief Reset a VM to @ref ZVISOR_VM_READY.
 *
 * Must be called from thread context. Lifecycle operations are serialized per
 * VM with an internal mutex. Stops Guest execution if needed, restores private
 * RAM and the embedded payload, and resets architecture, device and vCPU
 * state. Clears any latched fault on success. Call zvisor_vm_start() to boot
 * the VM again.
 *
 * @param vm VM to reset.
 *
 * @retval 0 The VM is @ref ZVISOR_VM_READY.
 * @retval -EINVAL @p vm is NULL, configuration or Stage 2 state is invalid,
 *         or called from ISR context.
 * @retval -ENODEV @p vm is not initialized.
 * @retval -EPERM The VM is @ref ZVISOR_VM_DEFINED; call zvisor_vm_create() first.
 * @retval -EACCES The payload cannot be loaded into private RAM.
 * @retval -EBUSY A virtual CPU or interrupt controller interface is still resident.
 * @retval -ERANGE A Guest or Host address cannot be represented.
 * @retval -EIO Copying the Guest payload failed.
 * @retval -ENOTSUP The architecture backend does not support the request.
 * @retval -ETIMEDOUT Quiescence or timer cleanup did not complete.
 */
int zvisor_vm_reset(const struct zvisor_vm *vm);

/**
 * @brief Stop a VM if needed and release its runtime resources back to @ref ZVISOR_VM_DEFINED.
 *
 * Must be called from thread context. Lifecycle operations are serialized per
 * VM with an internal mutex. Destroying a VM already in @ref ZVISOR_VM_DEFINED
 * succeeds. Any threads blocked in zvisor_vm_fault_wait() are woken with
 * ``-ECANCELED``. The static VM handle remains valid and can be passed to
 * zvisor_vm_create() again.
 *
 * @param vm VM to destroy.
 *
 * @retval 0 Runtime resources are released and the VM is @ref ZVISOR_VM_DEFINED.
 * @retval -EINVAL @p vm is NULL, configuration is invalid, or called from ISR context.
 * @retval -ENODEV @p vm is not initialized.
 * @retval -ETIMEDOUT Quiescence or timer cleanup did not complete.
 */
int zvisor_vm_destroy(const struct zvisor_vm *vm);

/** @} */

/**
 * @name Fault Monitoring
 * @{
 */

/**
 * @brief Wait until a VM latches a fault or enters @ref ZVISOR_VM_FAULTED.
 *
 * Multiple callers may wait concurrently. The fault condition stays latched
 * across repeated calls until the VM is recovered by zvisor_vm_reset() or torn
 * down by zvisor_vm_destroy(). When this function returns 0, Guest quiescence
 * may still be in progress (``fault_pending`` is true while ``state`` is still
 * @ref ZVISOR_VM_RUNNING until quiescence completes and transitions to
 * @ref ZVISOR_VM_FAULTED).
 *
 * A concurrent zvisor_vm_reset() keeps blocked waiters waiting for a future
 * fault, whereas a VM in @ref ZVISOR_VM_DEFINED (or destroyed while waiting)
 * wakes waiters immediately with ``-ECANCELED``.
 *
 * @isr_ok Only when @p timeout is ``K_NO_WAIT``; blocking timeouts must be
 *         called from thread context.
 *
 * @param vm VM handle to monitor.
 * @param timeout Maximum time to wait, ``K_NO_WAIT`` to poll, or ``K_FOREVER``.
 *
 * @retval 0 The VM has a latched fault or is in @ref ZVISOR_VM_FAULTED.
 * @retval -EINVAL @p vm is NULL or a blocking wait was called from ISR context.
 * @retval -ENODEV @p vm is not initialized.
 * @retval -ECANCELED The VM is @ref ZVISOR_VM_DEFINED or was destroyed while waiting.
 * @retval -EAGAIN @p timeout is ``K_NO_WAIT`` and no fault is pending.
 * @retval -ETIMEDOUT @p timeout expired without a fault.
 */
int zvisor_vm_fault_wait(const struct zvisor_vm *vm, k_timeout_t timeout);

/** @} */

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_ZVISOR_H_ */
