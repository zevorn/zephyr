/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/esr.h>
#include <zephyr/sys/util.h>

#include <zephyr/zvisor/internal/vaddr.h>
#include <zephyr/zvisor/internal/vdev.h>
#include <zephyr/zvisor/internal/vm.h>

#include "arm64.h"

/* SRT is a five bit field: index 31 encodes the zero register. */
BUILD_ASSERT(ARRAY_SIZE(((const struct arm64_vcpu_context *)NULL)->regs) == 31U);

static uint64_t arm64_mmio_load_value(uint64_t value, size_t width, uint32_t iss)
{
	if ((iss & ARM64_ESR_DABT_ISS_SSE) != 0U) {
		value = (uint64_t)sign_extend_64(
			value, (uint8_t)((width * 8U) - 1U));
	}

	return (iss & ARM64_ESR_DABT_ISS_SF) == 0U ?
		(uint64_t)(uint32_t)value : value;
}

static bool gic_read(struct zvisor_vm_arch *arch, uint32_t reg_index, uint32_t offset,
		     size_t width, uint64_t *value)
{
	if (reg_index == 0U) {
		return gicv3_virt_gicd_mmio_read(&arch->vgic.state, offset, width, value);
	}
	return reg_index == 1U &&
	       gicv3_virt_gicr_mmio_read(&arch->vgic.state, offset, width, value);
}

static bool resident_gic_read(struct zvisor_mmio_access *access)
{
	const struct zvisor_vm *vm = access->vcpu->vm;
	const struct zvisor_vaddr_region *region;
	const struct zvisor_vdev_window *window;
	uint64_t offset;

	if (access->write ||
	    zvisor_vaddr_lookup(vm->config->vaddr, access->gpa, &region, &offset) != 0) {
		return false;
	}
	window = region->vdev_window;
	if (region->type != ZVISOR_REGION_MMIO_EMULATED || window == NULL ||
	    (region->guest.perm & ZVISOR_REGION_PERM_READ) == 0U ||
	    access->width > region->guest.size - offset || offset > UINT32_MAX ||
	    zvisor_vdev_api(window->vdev) != &zvisor_arm64_gicv3_api) {
		return false;
	}

	/* The driver rejects pending/active reads while any interface is live. */
	return gic_read(zvisor_arm64_vm_arch(vm), window->reg_index, (uint32_t)offset,
			access->width, &access->value);
}

enum zvisor_arm64_mmio_result zvisor_arm64_mmio_handle(const struct zvisor_vcpu *vcpu,
						       bool resident)
{
	struct arm64_vcpu_context *ctx = &zvisor_arm64_vcpu_arch(vcpu)->ctx;
	struct zvisor_mmio_access access;
	uint32_t iss;
	uint32_t dfsc;
	uint32_t reg;

	if (ctx->exit.type != ARM64_VCPU_EXIT_SYNC ||
	    GET_ESR_EC(ctx->exit.esr) != ARM64_ESR_EC_DABT_LOWER) {
		return ZVISOR_ARM64_MMIO_SKIPPED;
	}

	iss = (uint32_t)GET_ESR_ISS(ctx->exit.esr);
	/*
	 * Only dispatch a stage 2 translation fault taken for the guest's own
	 * access: HPFAR then describes the faulting IPA. Other fault classes
	 * are not modeled as device MMIO.
	 */
	dfsc = (uint32_t)FIELD_GET(ARM64_ESR_DABT_ISS_DFSC_MASK, iss);

	if (dfsc < ARM64_ESR_DFSC_TRANSLATION_L0 ||
	    dfsc > ARM64_ESR_DFSC_TRANSLATION_L3 ||
	    (iss & ARM64_ESR_DABT_ISS_S1PTW) != 0U ||
	    (iss & ARM64_ESR_DABT_ISS_ISV) == 0U ||
	    ctx->pc > UINT64_MAX - sizeof(uint32_t)) {
		return ZVISOR_ARM64_MMIO_SKIPPED;
	}

	reg = (uint32_t)FIELD_GET(ARM64_ESR_DABT_ISS_SRT_MASK, iss);

	access = (struct zvisor_mmio_access) {
		.vcpu = vcpu,
		.gpa = arm64_esr_fault_ipa(ctx->exit.hpfar, ctx->exit.far),
		.width = (size_t)1U <<
			FIELD_GET(ARM64_ESR_DABT_ISS_SAS_MASK, iss),
		.write = (iss & ARM64_ESR_DABT_ISS_WNR) != 0U,
		.value = ((size_t)reg == ARRAY_SIZE(ctx->regs)) ? 0ULL :
			 ctx->regs[reg],
	};

	if (resident) {
		if (!resident_gic_read(&access)) {
			return ZVISOR_ARM64_MMIO_SKIPPED;
		}
	} else {
		int ret = zvisor_mmio_dispatch(vcpu->vm, &access);

		if (ret == -ENOENT || ret == -EACCES) {
			return ZVISOR_ARM64_MMIO_SKIPPED;
		}
		if (ret != 0) {
			return ZVISOR_ARM64_MMIO_FAILED;
		}
	}

	if (!access.write && ((size_t)reg < ARRAY_SIZE(ctx->regs))) {
		ctx->regs[reg] = arm64_mmio_load_value(
			access.value, access.width, iss);
	}

	ctx->pc += sizeof(uint32_t);
	return ZVISOR_ARM64_MMIO_HANDLED;
}

static int gic_create(const struct zvisor_vm *vm, const struct zvisor_vdev *vdev,
		      void **instance)
{
	const struct zvisor_vaddr_config *vaddr = vm->config->vaddr->config;
	bool has_gicd = false;
	bool has_gicr = false;
	size_t window_count = 0U;

	for (size_t i = 0U; i < vaddr->region_count; i++) {
		const struct zvisor_vaddr_region *region = &vaddr->regions[i];

		if (region->type != ZVISOR_REGION_MMIO_EMULATED ||
		    region->vdev_window == NULL ||
		    region->vdev_window->vdev != vdev) {
			continue;
		}
		window_count++;
		if (region->vdev_window->reg_index == 0U &&
		    region->guest.size == (uint64_t)GICV3_VIRT_GICD_SIZE) {
			has_gicd = true;
		} else if (region->vdev_window->reg_index == 1U &&
			   region->guest.size ==
				   ((uint64_t)vm->config->vcpu_count *
				    (uint64_t)GICV3_VIRT_GICR_FRAME_SIZE)) {
			has_gicr = true;
		} else {
			return -EINVAL;
		}
	}
	if (window_count != 2U || !has_gicd || !has_gicr) {
		return -EINVAL;
	}

	*instance = zvisor_arm64_vm_arch(vm);
	return 0;
}

static void gic_sync_release(struct zvisor_vm_arch *arch, uint32_t cpu)
{
	(void)k_mutex_lock(&arch->vgic.sync_lock, K_FOREVER);
	gicv3_virt_sync_end(&arch->vgic.state, cpu);
	arch->vgic.sync_owner = -1;
	(void)k_condvar_broadcast(&arch->vgic.sync_cond);
	(void)k_mutex_unlock(&arch->vgic.sync_lock);
}

static int gic_sync(struct zvisor_vm_arch *arch, const struct zvisor_vcpu *vcpu,
		    uint32_t *cpu)
{
	int ret;

	*cpu = zvisor_vcpu_index_get(vcpu);
	(void)k_mutex_lock(&arch->vgic.sync_lock, K_FOREVER);
	(void)atomic_inc(&arch->vgic.sync_waiters);
	for (;;) {
		ret = gicv3_virt_sync_begin(&arch->vgic.state, *cpu);
		if (ret == 0) {
			arch->vgic.sync_owner = (int32_t)*cpu;
			break;
		}
		if (ret != -EAGAIN && ret != -EBUSY) {
			break;
		}
		if (ret == -EAGAIN) {
			arch->vgic.sync_owner = (int32_t)*cpu;
		}
		if (zvisor_arch_vcpu_stop_requested(vcpu)) {
			if (ret == -EAGAIN) {
				gicv3_virt_sync_end(&arch->vgic.state, *cpu);
				arch->vgic.sync_owner = -1;
			}
			ret = -ECANCELED;
			break;
		}
		/* Never hold the GIC state lock while waiting for another
		 * CPU's saved list registers.
		 */
		zvisor_vm_wake(vcpu->vm);
		(void)k_condvar_wait(&arch->vgic.sync_cond,
				     &arch->vgic.sync_lock, K_FOREVER);
	}
	(void)atomic_dec(&arch->vgic.sync_waiters);
	if (ret != 0) {
		(void)k_condvar_broadcast(&arch->vgic.sync_cond);
	}
	(void)k_mutex_unlock(&arch->vgic.sync_lock);
	return ret;
}

static int gic_mmio_read(void *instance, const struct zvisor_vcpu *vcpu,
			 uint32_t reg_index, uint64_t offset, size_t width,
			 uint64_t *value)
{
	struct zvisor_vm_arch *arch = instance;
	uint32_t cpu;
	bool handled;
	int ret;

	if (offset > UINT32_MAX) {
		return -EACCES;
	}
	ret = gic_sync(arch, vcpu, &cpu);
	if (ret != 0) {
		return ret;
	}
	handled = gic_read(arch, reg_index, (uint32_t)offset, width, value);
	gic_sync_release(arch, cpu);
	return handled ? 0 : -ENOTSUP;
}

static int gic_mmio_write(void *instance, const struct zvisor_vcpu *vcpu,
			  uint32_t reg_index, uint64_t offset, size_t width,
			  uint64_t value)
{
	struct zvisor_vm_arch *arch = instance;
	uint32_t cpu;
	bool handled;
	int ret;

	if (offset > UINT32_MAX) {
		return -EACCES;
	}
	if (reg_index == 0U &&
	    gicv3_virt_gicd_mmio_try_write(&arch->vgic.state, (uint32_t)offset, width, value)) {
		zvisor_vm_wake(vcpu->vm);
		return 0;
	}
	ret = gic_sync(arch, vcpu, &cpu);
	if (ret != 0) {
		return ret;
	}
	if (reg_index == 0U) {
		handled = gicv3_virt_gicd_mmio_write(
			&arch->vgic.state, (uint32_t)offset, width, value);
	} else if (reg_index == 1U) {
		handled = gicv3_virt_gicr_mmio_write(
			&arch->vgic.state, (uint32_t)offset, width, value, NULL);
	} else {
		handled = false;
	}
	gic_sync_release(arch, cpu);
	zvisor_vm_wake(vcpu->vm);
	return handled ? 0 : -ENOTSUP;
}

const struct zvisor_vdev_api zvisor_arm64_gicv3_api = {
	.compatible = "arm,gic-v3",
	.create = gic_create,
	.read = gic_mmio_read,
	.write = gic_mmio_write,
};

ZVISOR_VDEV_BACKEND_DEFINE(arm64_gicv3_vdev_backend, "arm,gic-v3", &zvisor_arm64_gicv3_api);
