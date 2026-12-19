/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/toolchain.h>

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/drivers/interrupt_controller/gicv3_virt.h>

#include <kernel_arch_func.h>

#include "switch.h"

#define SPSR_M_AARCH32_BIT	BIT64(4)
#define HOST_USES_SP_EL0 \
	(IS_ENABLED(CONFIG_ARM64_SAFE_EXCEPTION_STACK) || IS_ENABLED(CONFIG_USERSPACE))

/*
 * Static capabilities sampled once per logical CPU. Indexed by ctx->lcpu only
 * after the caller is confirmed to run on that CPU with IRQs masked, so the
 * Guest hot path never rereads ID_AA64PFR0_EL1 or ICC_SRE_EL2.
 */
struct arm64_vcpu_cpu_caps {
	bool initialized;
	bool gic_traps_supported;
	bool sve_implemented;
};

static struct arm64_vcpu_cpu_caps arm64_vcpu_cpu_caps[CONFIG_MP_MAX_NUM_CPUS];

extern int arm64_vcpu_run(struct arm64_vcpu_context *ctx,
			  struct z_arm64_fp_context *host_fp_context, uint64_t guest_cptr);

static bool guest_pstate_valid(uint64_t pstate)
{
	uint64_t mode;

	if ((pstate & SPSR_M_AARCH32_BIT) != 0U) {
		return false;
	}

	mode = pstate & SPSR_MODE_MASK;
	return mode == SPSR_MODE_EL0T ||
	       mode == SPSR_MODE_EL1T ||
	       mode == SPSR_MODE_EL1H;
}

static uint64_t guest_hcr(bool native_wfi)
{
	/*
	 * Construct the Guest HCR_EL2 explicitly so unknown firmware or
	 * extension bits (such as NV/NV1/NV2 or EnSCXT) are never inherited.
	 * HCD stays clear for HVC; API/APK stay clear so PAC traps without
	 * Guest key state.
	 */
	uint64_t hcr = HCR_VM_BIT | HCR_SWIO_BIT | HCR_PTW_BIT |
		       HCR_FMO_BIT | HCR_IMO_BIT | HCR_AMO_BIT |
		       HCR_TWE_BIT | HCR_TID3_BIT | HCR_TSC_BIT |
		       HCR_TIDCP_BIT | HCR_TACR_BIT | HCR_TSW_BIT |
		       HCR_RW_BIT;

	if (!native_wfi) {
		hcr |= HCR_TWI_BIT;
	}

	return hcr;
}

static uint64_t guest_mdcr(uint64_t host_mdcr)
{
	/*
	 * Preserve the Host's legal HPMN value rather than writing 0, which is
	 * CONSTRAINED UNPREDICTABLE on PMUv3 CPUs without FEAT_HPMN0.
	 */
	host_mdcr &= ~(MDCR_EL2_HPME_BIT |
		       MDCR_EL2_E2PB_MASK | MDCR_EL2_E2TB_MASK |
		       MDCR_EL2_MTPME_BIT | MDCR_EL2_TDE_BIT);

	return host_mdcr | MDCR_EL2_TPMCR_BIT | MDCR_EL2_TPM_BIT |
	       MDCR_EL2_TDA_BIT | MDCR_EL2_TDOSA_BIT | MDCR_EL2_TDRA_BIT |
	       MDCR_EL2_TPMS_BIT | MDCR_EL2_TTRF_BIT | MDCR_EL2_TDCC_BIT;
}

static bool gicv3_cpuif_traps_supported(void)
{
	uint64_t features = read_id_aa64pfr0_el1();

	return ((features >> ID_AA64PFR0_GIC_SHIFT) &
		ID_AA64PFR0_GIC_MASK) != 0U;
}

static void el2_state_save(struct arm64_el2_host_state *state)
{
	state->hcr = read_hcr_el2();
	state->vtcr = read_vtcr_el2();
	state->vttbr = read_vttbr_el2();
	state->cptr = read_cptr_el2();
	state->mdcr = read_sysreg(mdcr_el2);
	state->cntvoff = read_cntvoff_el2();
	state->cnthctl = read_cnthctl_el2();
	state->cnthp_ctl = read_cnthp_ctl_el2();
	state->vmpidr = read_vmpidr_el2();
	state->vpidr = read_sysreg(vpidr_el2);
}

static void el2_state_restore(const struct arm64_el2_host_state *state)
{
	/* Disable Stage 2 before returning the Host translation controls. */
	write_hcr_el2(state->hcr);
	barrier_isync_fence_full();
	write_vtcr_el2(state->vtcr);
	write_vttbr_el2(state->vttbr);
	write_sysreg(state->mdcr, mdcr_el2);
	write_cntvoff_el2(state->cntvoff);
	write_cnthctl_el2(state->cnthctl);
	write_cnthp_ctl_el2(state->cnthp_ctl);
	write_vmpidr_el2(state->vmpidr);
	write_sysreg(state->vpidr, vpidr_el2);
	barrier_dsync_fence_full();
	barrier_isync_fence_full();
}

static void guest_timer_save(struct arm64_vcpu_context *ctx)
{
	ctx->vtimer.cntv_ctl = read_cntv_ctl_el0();
	ctx->vtimer.cntv_cval = read_cntv_cval_el0();
	ctx->vtimer.cntvoff = read_cntvoff_el2();
	/*
	 * The EL2 Host uses the hypervisor physical timer and connects no ISR
	 * to the virtual timer PPI, so disarm the virtual timer before
	 * unmasking Host interrupts.
	 */
	write_cntv_ctl_el0(0U);
}

static void guest_timer_restore(const struct arm64_vcpu_context *ctx)
{
	write_cntv_ctl_el0(0U);
	write_cntvoff_el2(ctx->vtimer.cntvoff);
	write_cntv_cval_el0(ctx->vtimer.cntv_cval);
	write_cntv_ctl_el0(ctx->vtimer.cntv_ctl);
	barrier_isync_fence_full();
}

static void el1_state_save(struct arm64_el1_sysregs *state)
{
	state->sctlr_el1 = read_sctlr_el1();
	state->tcr_el1 = read_tcr_el1();
	state->ttbr0_el1 = read_ttbr0_el1();
	state->ttbr1_el1 = read_sysreg(ttbr1_el1);
	state->mair_el1 = read_mair_el1();
	state->amair_el1 = read_sysreg(amair_el1);
	state->vbar_el1 = read_vbar_el1();
	state->cpacr_el1 = read_cpacr_el1();
	state->contextidr_el1 = read_sysreg(contextidr_el1);
	state->csselr_el1 = read_csselr_el1();
	state->sp_el1 = read_sysreg(sp_el1);
	state->elr_el1 = read_elr_el1();
	state->spsr_el1 = read_spsr_el1();
	state->esr_el1 = read_esr_el1();
	state->far_el1 = read_far_el1();
	state->afsr0_el1 = read_sysreg(afsr0_el1);
	state->afsr1_el1 = read_sysreg(afsr1_el1);
	state->par_el1 = read_par_el1();
	state->cntkctl_el1 = read_sysreg(cntkctl_el1);
}

static void el1_state_restore(const struct arm64_el1_sysregs *state)
{
	write_tcr_el1(state->tcr_el1);
	write_ttbr0_el1(state->ttbr0_el1);
	write_sysreg(state->ttbr1_el1, ttbr1_el1);
	write_mair_el1(state->mair_el1);
	write_sysreg(state->amair_el1, amair_el1);
	write_vbar_el1(state->vbar_el1);
	write_cpacr_el1(state->cpacr_el1);
	write_sysreg(state->contextidr_el1, contextidr_el1);
	write_csselr_el1(state->csselr_el1);
	write_sysreg(state->sp_el1, sp_el1);
	write_elr_el1(state->elr_el1);
	write_spsr_el1(state->spsr_el1);
	write_esr_el1(state->esr_el1);
	write_far_el1(state->far_el1);
	write_sysreg(state->afsr0_el1, afsr0_el1);
	write_sysreg(state->afsr1_el1, afsr1_el1);
	write_par_el1(state->par_el1);
	write_sysreg(state->cntkctl_el1, cntkctl_el1);
	write_sctlr_el1(state->sctlr_el1);
	barrier_isync_fence_full();
}

static uint64_t guest_el2_activate(const struct arm64_vcpu_context *ctx,
				   struct arm64_el2_host_state *host,
				   uint64_t vtcr, uint64_t vttbr,
				   bool has_gic, uint64_t host_icc_sre,
				   bool sve_implemented)
{
	uint64_t guest_cptr = host->cptr | CPTR_TFP_BIT;
	uint64_t midr = read_sysreg(midr_el1);

	/*
	 * The foundation vCPU context does not include trace unit state, so
	 * trap its system registers instead of letting the Guest reconfigure
	 * physical tracing for the Host.
	 */
	guest_cptr |= CPTR_TTA_BIT;

	/* Translation registers must be complete before HCR_EL2.VM is set. */
	write_vtcr_el2(vtcr);
	write_vttbr_el2(vttbr);
	if (sve_implemented) {
		/* Guest SVE state is not part of the foundation vCPU context. */
		guest_cptr |= CPTR_EL2_TZ_BIT;
	}
	write_sysreg(guest_mdcr(host->mdcr), mdcr_el2);
	/* EL1 boot protocols permit reading the physical counter, not its timer. */
	write_cnthctl_el2(CNTHCTL_EL2_EL1PCTEN);
	if (ctx->native_wfi && IS_ENABLED(CONFIG_SMP) &&
	    ctx->lcpu != z_arm64_el2_timer_cpu_get()) {
		/*
		 * Mask the Host EL2 physical timer on dedicated vCPU cores so
		 * Host ticks cannot spuriously wake a Guest executing native
		 * WFI. If this core currently holds an unmasked Host compare
		 * deadline, keep it masked on exit and hand sys_clock rearming
		 * to the timer CPU via SGI. The timer CPU never masks its own
		 * compare interrupt here.
		 */
		if ((host->cnthp_ctl &
		     (CNTV_CTL_ENABLE_BIT | CNTV_CTL_IMASK_BIT)) ==
		    CNTV_CTL_ENABLE_BIT) {
			host->cnthp_ctl |= CNTV_CTL_IMASK_BIT;
			write_cnthp_ctl_el2(host->cnthp_ctl);
			z_arm64_el2_timer_handoff();
		} else {
			write_cnthp_ctl_el2(host->cnthp_ctl |
					    CNTV_CTL_IMASK_BIT);
		}
	}
	write_vmpidr_el2(ctx->vmpidr);
	write_sysreg(midr, vpidr_el2);
	if (!has_gic) {
		/* Trap every EL1 ICC system register without a virtual GIC. */
		write_sysreg(host_icc_sre & ~ICC_SRE_ELx_EN_BIT,
			     ICC_SRE_EL2);
		write_sysreg(ICH_HCR_EL2_TC_BIT | ICH_HCR_EL2_TALL0_BIT |
			     ICH_HCR_EL2_TALL1_BIT, ICH_HCR_EL2);
	}
	barrier_dsync_fence_full();
	write_hcr_el2(guest_hcr(ctx->native_wfi));
	barrier_isync_fence_full();
	return guest_cptr;
}

int arm64_vcpu_init(struct arm64_vcpu_context *ctx,
		    const struct arm64_stage2 *stage2,
		    uint32_t lcpu, uint64_t vmpidr,
		    uint64_t entry_gpa)
{
	if (!stage2->finished) {
		return -EINVAL;
	}

	if (lcpu >= CONFIG_MP_MAX_NUM_CPUS) {
		return -ERANGE;
	}

	(void)memset(ctx, 0, sizeof(*ctx));
	ctx->stage2 = stage2;
	ctx->vmpidr = vmpidr;
	ctx->lcpu = lcpu;
	ctx->pc = entry_gpa;
	ctx->pstate = SPSR_DAIF_MASK | SPSR_MODE_EL1H;
	ctx->vtimer.cntv_cval = UINT64_MAX;
	ctx->el1.sctlr_el1 = SCTLR_EL1_RES1;

	return 0;
}

int arm64_vcpu_load(struct arm64_vcpu_session *session, struct arm64_vcpu_context *ctx,
		    const struct arm64_vcpu_gic *gic)
{
	/*
	 * Saved Host GICv3 CPU interface state per logical CPU while that CPU
	 * runs a vCPU. Indexed by ctx->lcpu only after confirming
	 * normal thread execution on that CPU with IRQs masked, keeping the 256 byte
	 * state off the thread stack.
	 */
	static struct gicv3_virt_cpuif_host_state arm64_host_gic[CONFIG_MP_MAX_NUM_CPUS];
	struct arm64_vcpu_cpu_caps *caps;
	unsigned int lock_key;
	bool has_gic = (gic != NULL && gic->state != NULL);
	uint64_t vtcr;
	uint64_t vttbr;
	int ret;

	if (ctx->stage2 == NULL || !ctx->stage2->finished ||
	    !guest_pstate_valid(ctx->pstate)) {
		return -EINVAL;
	}

	if (ctx->lcpu >= CONFIG_MP_MAX_NUM_CPUS) {
		return -ERANGE;
	}

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	ret = arm64_stage2_context_get(ctx->stage2, &vtcr, &vttbr);
	if (ret != 0) {
		return ret;
	}

	lock_key = arch_irq_lock();
	/* IRQs are disabled: the thread can no longer migrate to another CPU. */
	if (arch_curr_cpu()->id != ctx->lcpu) {
		arch_irq_unlock(lock_key);
		return -EXDEV;
	}
	caps = &arm64_vcpu_cpu_caps[ctx->lcpu];
	/*
	 * Sample static capabilities once on the assigned CPU. The EL2 check
	 * leaves initialized clear on failure so a later entry reverifies it.
	 */
	if (!caps->initialized) {
		if (GET_EL(read_currentel()) != MODE_EL2) {
			arch_irq_unlock(lock_key);
			return -ENOTSUP;
		}
		caps->gic_traps_supported = gicv3_cpuif_traps_supported();
		caps->sve_implemented = is_sve_implemented();
		caps->initialized = true;
	}
	if (!caps->gic_traps_supported) {
		arch_irq_unlock(lock_key);
		return -ENOTSUP;
	}
	session->lock_key = lock_key;
	session->host_gic = &arm64_host_gic[ctx->lcpu];
	session->host_icc_sre = 0U;
	/*
	 * arch_irq_lock() masked IRQs and arch_irq_unlock() restores the full
	 * DAIF value it captured, so one DAIFSet masks all four exception
	 * classes.
	 */
	__asm__ volatile("msr DAIFSet, %0"
			 :: "i" (DAIFSET_DBG_BIT | DAIFSET_ABT_BIT |
				  DAIFSET_IRQ_BIT | DAIFSET_FIQ_BIT) : "memory");

	if (has_gic) {
		ret = gicv3_virt_cpuif_load(gic->state, gic->cpu, session->host_gic);
		if (ret != 0) {
			arch_irq_unlock(lock_key);
			return ret;
		}
	} else {
		session->host_icc_sre = read_sysreg(ICC_SRE_EL2);
		session->host_ich_hcr = read_sysreg(ICH_HCR_EL2);
	}

	el2_state_save(&session->host);
	session->guest_cptr = guest_el2_activate(ctx, &session->host, vtcr, vttbr, has_gic,
						 session->host_icc_sre, caps->sve_implemented);
	el1_state_restore(&ctx->el1);
	guest_timer_restore(ctx);
	session->host_sp_el0 = read_sp_el0();
	session->host_tpidr_el0 = read_sysreg(tpidr_el0);
	session->host_tpidr_el1 = read_sysreg(tpidr_el1);
	session->host_tpidrro_el0 = read_tpidrro_el0();
	if (!IS_ENABLED(CONFIG_ARCH_HAS_CUSTOM_CURRENT_IMPL)) {
		write_tpidr_el1(ctx->el1.tpidr_el1);
	}
	if (!IS_ENABLED(CONFIG_THREAD_LOCAL_STORAGE)) {
		write_sysreg(ctx->el1.tpidr_el0, tpidr_el0);
	}
	if (!HOST_USES_SP_EL0) {
		write_sp_el0(ctx->el1.sp_el0);
	}
	return 0;
}

int arm64_vcpu_run_once(struct arm64_vcpu_session *session, struct arm64_vcpu_context *ctx)
{
	struct z_arm64_fp_context host_fp;
	int ret;

	if (!guest_pstate_valid(ctx->pstate)) {
		return -EINVAL;
	}
	/* A Host trap handler may have acquired FP ownership since the last exit. */
	arch_flush_local_fpu();
	if (HOST_USES_SP_EL0) {
		write_sp_el0(ctx->el1.sp_el0);
	}
	if (IS_ENABLED(CONFIG_THREAD_LOCAL_STORAGE)) {
		write_sysreg(ctx->el1.tpidr_el0, tpidr_el0);
	}
	/* SMP may keep _current in TPIDR_EL1 independently of the CPU pointer. */
	if (IS_ENABLED(CONFIG_ARCH_HAS_CUSTOM_CURRENT_IMPL)) {
		write_tpidr_el1(ctx->el1.tpidr_el1);
	}
	/* The trampoline synchronizes these writes before ERET. */
	write_tpidrro_el0(ctx->el1.tpidrro_el0);
	ret = arm64_vcpu_run(ctx, &host_fp, session->guest_cptr);
	ctx->el1.tpidrro_el0 = read_tpidrro_el0();
	write_tpidrro_el0(session->host_tpidrro_el0);
	if (IS_ENABLED(CONFIG_ARCH_HAS_CUSTOM_CURRENT_IMPL)) {
		ctx->el1.tpidr_el1 = read_tpidr_el1();
		write_tpidr_el1(session->host_tpidr_el1);
	}
	if (IS_ENABLED(CONFIG_THREAD_LOCAL_STORAGE)) {
		ctx->el1.tpidr_el0 = read_sysreg(tpidr_el0);
		write_sysreg(session->host_tpidr_el0, tpidr_el0);
	}
	if (HOST_USES_SP_EL0) {
		ctx->el1.sp_el0 = read_sp_el0();
		write_sp_el0(session->host_sp_el0);
	}
	/*
	 * The trampoline returns with TFP clear. Restore the Host controls
	 * with FP trapped until the current thread acquires ownership again.
	 */
	write_cptr_el2(session->host.cptr | CPTR_TFP_BIT);
	barrier_isync_fence_full();
	return ret;
}

int arm64_vcpu_put(struct arm64_vcpu_session *session, struct arm64_vcpu_context *ctx,
		   const struct arm64_vcpu_gic *gic, struct arm64_vcpu_gic_exit *gic_exit)
{
	int ret = 0;

	if (!IS_ENABLED(CONFIG_ARCH_HAS_CUSTOM_CURRENT_IMPL)) {
		ctx->el1.tpidr_el1 = read_tpidr_el1();
		write_tpidr_el1(session->host_tpidr_el1);
	}
	if (!IS_ENABLED(CONFIG_THREAD_LOCAL_STORAGE)) {
		ctx->el1.tpidr_el0 = read_sysreg(tpidr_el0);
		write_sysreg(session->host_tpidr_el0, tpidr_el0);
	}
	if (!HOST_USES_SP_EL0) {
		ctx->el1.sp_el0 = read_sp_el0();
		write_sp_el0(session->host_sp_el0);
	}
	guest_timer_save(ctx);
	el1_state_save(&ctx->el1);
	if (gic != NULL && gic->state != NULL) {
		ret = gicv3_virt_cpuif_save_released(
			gic->state, gic->cpu, session->host_gic,
			gic_exit != NULL ? &gic_exit->cleared_ppis : NULL,
			gic_exit != NULL ? &gic_exit->released_spis : NULL);
		__ASSERT(ret == 0, "failed to save vGIC CPU interface");
	} else {
		write_sysreg(session->host_icc_sre, ICC_SRE_EL2);
		write_sysreg(session->host_ich_hcr, ICH_HCR_EL2);
		if (gic_exit != NULL) {
			*gic_exit = (struct arm64_vcpu_gic_exit){0};
		}
	}

	el2_state_restore(&session->host);
	arch_irq_unlock(session->lock_key);
	return ret;
}

int arm64_vcpu_enter(struct arm64_vcpu_context *ctx,
		     const struct arm64_vcpu_gic *gic,
		     struct arm64_vcpu_gic_exit *gic_exit)
{
	struct arm64_vcpu_session session;
	int ret;
	int put_ret;

	if (gic_exit != NULL) {
		*gic_exit = (struct arm64_vcpu_gic_exit){0};
	}
	ret = arm64_vcpu_load(&session, ctx, gic);
	if (ret != 0) {
		return ret;
	}
	ret = arm64_vcpu_run_once(&session, ctx);
	put_ret = arm64_vcpu_put(&session, ctx, gic, gic_exit);
	if (ret != 0 || put_ret != 0) {
		return ret != 0 ? ret : put_ret;
	}

	return arm64_gic_sysreg_handle(ctx, gic);
}
