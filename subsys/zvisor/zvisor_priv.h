/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Internal ZVisor core subsystem interfaces.
 */

#ifndef ZEPHYR_SUBSYS_ZVISOR_ZVISOR_PRIV_H_
#define ZEPHYR_SUBSYS_ZVISOR_ZVISOR_PRIV_H_

#include <zephyr/zvisor/internal/vaddr.h>
#include <zephyr/zvisor/internal/vdev.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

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

#endif /* ZEPHYR_SUBSYS_ZVISOR_ZVISOR_PRIV_H_ */
