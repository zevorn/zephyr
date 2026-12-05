/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/drivers/interrupt_controller/gicv3_virt.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/ztest.h>

#include "intc_gicv3_virt_priv.h"

static struct gicv3_virt_state gic;
static struct gicv3_virt_cpu_state gic_cpus[2];
static const uint64_t affinities[] = {0U, 1U};

/* Count the physical distributor register writes of one test operation. */
static atomic_t dist_write_icactiver;
static atomic_t dist_write_icpendr;

void gicv3_dist_write_hook(uint32_t offset, uint32_t value)
{
	ARG_UNUSED(value);

	if (offset == 0x388U) {
		atomic_inc(&dist_write_icactiver);
	} else if (offset == 0x288U) {
		atomic_inc(&dist_write_icpendr);
	}
}

static void reinit_gic(uint64_t deliverable_irqs)
{
	zassert_ok(gicv3_virt_init(&gic, gic_cpus, 2U, affinities, 25U,
				   deliverable_irqs));
	zassert_true(gicv3_virt_gicd_mmio_write(&gic, 0U, 4U, BIT(1)));
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);
	reinit_gic(UINT64_MAX);
}

static void wr_dist(uint32_t offset, uint32_t value)
{
	zassert_true(gicv3_virt_gicd_mmio_write(&gic, offset, 4U, value));
}

static void wr_dist8(uint32_t offset, uint8_t value)
{
	zassert_true(gicv3_virt_gicd_mmio_write(&gic, offset, 1U, value));
}

static uint32_t rd_dist(uint32_t offset)
{
	uint64_t value = 0U;

	zassert_true(gicv3_virt_gicd_mmio_read(&gic, offset, 4U, &value));
	return (uint32_t)value;
}

static void wr_irouter(uint32_t intid, uint64_t value)
{
	zassert_true(gicv3_virt_gicd_mmio_write(&gic, 0x6000U + (intid * 8U),
						8U, value));
}

static uint64_t rd_irouter(uint32_t intid)
{
	uint64_t value = 0U;

	zassert_true(gicv3_virt_gicd_mmio_read(&gic, 0x6000U + (intid * 8U),
					       8U, &value));
	return value;
}

static uint64_t rd_gicr(uint32_t cpu, uint32_t offset, size_t size)
{
	uint64_t value = 0U;

	zassert_true(gicv3_virt_gicr_mmio_read(&gic, (cpu * 0x20000U) + offset,
					       size, &value));
	return value;
}

static void wr_gicr(uint32_t cpu, uint32_t offset, uint32_t value)
{
	zassert_true(gicv3_virt_gicr_mmio_write(&gic, (cpu * 0x20000U) + offset,
						4U, value, NULL));
}

#define ICC_SYS(reg) GICV3_VIRT_SYSREG_ICC_##reg

static uint64_t sys_rd(enum gicv3_virt_sysreg reg)
{
	uint64_t value = 0U;

	zassert_ok(gicv3_virt_sysreg_read(&gic, 0U, reg, &value));
	return value;
}

static void sys_wr(enum gicv3_virt_sysreg reg, uint64_t value)
{
	zassert_ok(gicv3_virt_sysreg_write(&gic, 0U, reg, value));
}

static bool irq_active(uint32_t cpu, uint32_t intid)
{
	bool active = false;

	zassert_ok(gicv3_virt_irq_is_active(&gic, cpu, intid, &active));
	return active;
}

static uint64_t load_lr0(uint32_t cpu, struct gicv3_virt_cpuif_host_state *host)
{
	zassert_ok(gicv3_virt_cpuif_load(&gic, cpu, host));
	return read_sysreg(ICH_LR0_EL2);
}

static void save_cpuif(uint32_t cpu,
		       const struct gicv3_virt_cpuif_host_state *host)
{
	uint32_t cleared = 0U;

	zassert_ok(gicv3_virt_cpuif_save(&gic, cpu, host, &cleared));
}

static void save_released(uint32_t cpu,
			  const struct gicv3_virt_cpuif_host_state *host,
			  uint32_t *cleared_out, uint64_t *released_out)
{
	uint32_t cleared = 0U;

	zassert_ok(gicv3_virt_cpuif_save_released(&gic, cpu, host, &cleared,
						  released_out));
	if (cleared_out != NULL) {
		*cleared_out = cleared;
	}
}

static uint64_t cycle_lr0(uint32_t cpu, uint32_t *cleared_out)
{
	struct gicv3_virt_cpuif_host_state host;
	uint32_t cleared = 0U;
	uint64_t lr;
	unsigned int key = irq_lock();

	lr = load_lr0(cpu, &host);
	zassert_ok(gicv3_virt_cpuif_save(&gic, cpu, &host, &cleared));
	irq_unlock(key);
	if (cleared_out != NULL) {
		*cleared_out = cleared;
	}
	return lr;
}

static void expect_lr0(uint32_t cpu, uint32_t intid, uint64_t state)
{
	uint64_t lr = cycle_lr0(cpu, NULL);

	if ((intid == 0U) && (state == 0U)) {
		zassert_equal(lr, 0U);
		return;
	}
	zassert_equal(FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr), intid);
	zassert_equal(lr & ICH_LR_EL2_STATE_MASK, state);
}

static void ack_lr0(bool keep_pending)
{
	uint64_t lr = read_sysreg(ICH_LR0_EL2);

	write_sysreg(keep_pending ? (lr | ICH_LR_EL2_STATE_ACTIVE) :
		     ((lr & ~ICH_LR_EL2_STATE_PENDING) |
		      ICH_LR_EL2_STATE_ACTIVE), ICH_LR0_EL2);
}

static void ack_and_save(uint32_t cpu, bool keep_pending)
{
	struct gicv3_virt_cpuif_host_state host;
	unsigned int key = irq_lock();

	(void)load_lr0(cpu, &host);
	ack_lr0(keep_pending);
	save_cpuif(cpu, &host);
	irq_unlock(key);
}

static void eoi_and_save(uint32_t cpu, uint64_t *released)
{
	struct gicv3_virt_cpuif_host_state host;
	unsigned int key = irq_lock();
	uint64_t lr = load_lr0(cpu, &host);

	write_sysreg(lr & ~ICH_LR_EL2_STATE_MASK, ICH_LR0_EL2);
	save_released(cpu, &host, NULL, released);
	irq_unlock(key);
}

static void configure_spi(uint32_t host_irq, bool apply_physical)
{
	const struct gicv3_virt_spi_owner owner = {
		.host_irq = host_irq, .guest_irq = host_irq, .priority = 0xa0U,
	};
	const struct gicv3_virt_config config = {
		.spis = &owner, .spi_count = 1U,
		.phys_affinities = affinities,
		.affinity_count = ARRAY_SIZE(affinities),
		.apply_physical = apply_physical,
	};

	zassert_ok(gicv3_virt_configure(&gic, &config, 0U));
	zassert_ok(gicv3_virt_start(&gic));
	wr_dist(0U, BIT(1));
	zassert_true(gicv3_virt_irq_owned(&gic, host_irq));
}

static uint32_t phys_spi_group(uint32_t intid)
{
	size_t word = (intid - 32U) / 32U;

	return sys_read32(GIC_DIST_BASE + 0x80U + ((word + 1U) * 4U));
}

static uint64_t phys_spi_route(uint32_t intid)
{
	return sys_read64(GIC_DIST_BASE + 0x6000U + (intid * 8U));
}

static uint32_t phys_spi_enabled(uint32_t intid)
{
	size_t word = (intid - 32U) / 32U;

	return (sys_read32(GIC_DIST_BASE + 0x100U +
			   ((word + 1U) * 4U)) >> ((intid - 32U) % 32U)) & 1U;
}

struct phys_spi64_ctx {
	uint32_t original_group;
	uint64_t original_ctlr;
	unsigned int key;
};

static void phys_write32(uint32_t offset, uint32_t value)
{
	sys_write32(value, GIC_DIST_BASE + offset);
	barrier_dsync_fence_full();
	barrier_isync_fence_full();
}

static void phys_spi64_begin(struct phys_spi64_ctx *ctx, bool split_eoi)
{
	ctx->key = irq_lock();
	ctx->original_group = phys_spi_group(64U);
	ctx->original_ctlr = read_sysreg(ICC_CTLR_EL1);
	configure_spi(64U, true);
	wr_dist8(0x440U, 0U);
	wr_dist(0x108U, BIT(0));
	write_sysreg(split_eoi ? (ctx->original_ctlr | ICC_CTLR_EL1_EOI_MODE) :
				 (ctx->original_ctlr & ~ICC_CTLR_EL1_EOI_MODE),
		     ICC_CTLR_EL1);
}

static uint32_t phys_spi64_trigger_iar(bool drop_priority)
{
	uint32_t iar;

	phys_write32(0x208U, BIT(0));
	iar = (uint32_t)(read_sysreg(ICC_IAR1_EL1) & 0xffffffU);
	if ((iar == 64U) && drop_priority) {
		write_sysreg(iar, ICC_EOIR1_EL1);
	}
	return iar;
}

static uint32_t phys_spi64_enter_save(struct gicv3_virt_cpuif_host_state *host,
				      bool split_eoi, uint64_t lr_state)
{
	uint32_t iar = phys_spi64_trigger_iar(split_eoi);
	uint64_t lr;

	if (iar == 64U) {
		zassert_ok(gicv3_virt_phy_irq_enter(&gic, iar, 0U));
		lr = load_lr0(0U, host);
		zassert_not_equal(lr & ICH_LR_EL2_HW, 0U);
		if (lr_state != ICH_LR_EL2_STATE_PENDING) {
			write_sysreg((lr & ~ICH_LR_EL2_STATE_MASK) | lr_state,
				     ICH_LR0_EL2);
		}
		save_cpuif(0U, host);
	}
	return iar;
}

static void phys_spi64_end(const struct phys_spi64_ctx *ctx)
{
	zassert_ok(gicv3_virt_destroy(&gic));
	sys_write32(ctx->original_group, GIC_DIST_BASE + 0x88U);
	write_sysreg(ctx->original_ctlr, ICC_CTLR_EL1);
	irq_unlock(ctx->key);
}

struct phys_spi64_saved {
	uint32_t group;
	uint64_t route;
	uint32_t prio;
	uint32_t en;
};

static void phys_spi64_capture(struct phys_spi64_saved *s)
{
	s->group = phys_spi_group(64U);
	s->route = phys_spi_route(64U);
	s->prio = sys_read8(GIC_DIST_BASE + 0x400U + 64U);
	s->en = phys_spi_enabled(64U);
}

static void phys_spi64_assert_eq(const struct phys_spi64_saved *s)
{
	zassert_equal(phys_spi_group(64U), s->group);
	zassert_equal(phys_spi_route(64U), s->route);
	zassert_equal(sys_read8(GIC_DIST_BASE + 0x400U + 64U), s->prio);
	zassert_equal(phys_spi_enabled(64U), s->en);
}

struct route_record {
	uint32_t calls;
	uint32_t last_intid;
	uint32_t last_vcpu;
};

static void record_route_update(uint32_t intid, uint32_t vcpu, void *user_data)
{
	struct route_record *record = user_data;

	if (record != NULL) {
		record->calls++;
		record->last_intid = intid;
		record->last_vcpu = vcpu;
	}
}

/* Category 1: GICD/GICR MMIO & deliverable gating */

ZTEST(gic_virt, test_gicd_gicr_mmio_gating_and_rwp)
{
	uint64_t low = 0U;
	uint64_t high = 0U;

	/* GICR_CTLR bits are read-only status or RAZ/WI without LPIs. */
	wr_gicr(0U, 0x0U, 0xffffffffU);
	zassert_equal(rd_gicr(0U, 0x0U, 4U), 0U);
	wr_gicr(0U, 0x0U, BIT(3));
	zassert_equal(rd_gicr(0U, 0x0U, 4U) & BIT(3), 0U);

	/* SPI enable/disable does not alter the GICR PPI bank. */
	wr_gicr(0U, 0x10100U, BIT(27));
	wr_dist(0x104U, BIT(0));
	wr_dist(0x184U, BIT(0));
	zassert_equal(rd_dist(0x104U), 0U);
	zassert_equal(rd_gicr(0U, 0x10100U, 4U), BIT(27));

	/* IROUTER 32-bit halves match 64-bit access; unaligned is rejected. */
	wr_irouter(32U, UINT64_C(0x1));
	zassert_true(gicv3_virt_gicd_mmio_read(&gic, 0x6100U, 4U, &low));
	zassert_true(gicv3_virt_gicd_mmio_read(&gic, 0x6104U, 4U, &high));
	zassert_equal(rd_irouter(32U), UINT64_C(0x1));
	zassert_equal((high << 32U) | low, UINT64_C(0x1));
	zassert_false(gicv3_virt_gicd_mmio_read(&gic, 0x6102U, 4U, &low));
	wr_dist(0x6100U, 0U);
	wr_dist(0x6104U, 0U);
	zassert_equal(rd_irouter(32U), 0U);
}

ZTEST(gic_virt, test_resident_mmio_and_sysreg_access_rejected)
{
	struct gicv3_virt_cpuif_host_state host;
	uint64_t value = 0U;
	uint64_t lr;
	unsigned int key;

	wr_dist(0x104U, BIT(0));
	wr_dist(0x204U, BIT(0));
	wr_gicr(0U, 0x10100U, BIT(27));
	gicv3_virt_set_ppi_pending(&gic, 0U, 27U);

	key = irq_lock();
	lr = load_lr0(0U, &host);
	zassert_true((FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr) == 27U) ||
		     (FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr) == 32U));
	zassert_false(gicv3_virt_gicd_mmio_write(&gic, 0x0U, 4U, 0U));
	zassert_false(gicv3_virt_gicd_mmio_read(&gic, 0x204U, 4U, &value));
	zassert_false(gicv3_virt_gicd_mmio_write(&gic, 0x284U, 4U, BIT(0)));
	zassert_false(gicv3_virt_gicd_mmio_write(&gic, 0x184U, 4U, BIT(0)));
	zassert_false(gicv3_virt_gicr_mmio_write(&gic, 0x10180U, 4U, BIT(27), NULL));
	zassert_equal(gicv3_virt_sysreg_write(&gic, 0U, ICC_SYS(PMR), 0xf0U),
		      -EBUSY);
	zassert_equal(gicv3_virt_sysreg_write(&gic, 0U, ICC_SYS(CTLR),
					      ICC_CTLR_EL1_CBPR), -EBUSY);
	zassert_equal(gicv3_virt_sysreg_read(&gic, 0U, ICC_SYS(PMR), &value),
		      -EBUSY);
	save_cpuif(0U, &host);
	irq_unlock(key);
	zassert_equal(rd_dist(0x104U), BIT(0));
	zassert_equal(rd_dist(0x204U), BIT(0));
	zassert_equal(rd_gicr(0U, 0x10100U, 4U), BIT(27));
	wr_dist(0x0U, 0U);
	wr_dist(0x0U, BIT(1));
	sys_wr(ICC_SYS(PMR), 0xf0U);
	zassert_equal(sys_rd(ICC_SYS(PMR)), 0xf0U);
}

ZTEST(gic_virt, test_distributor_disable_gating)
{
	wr_dist(0x104U, BIT(0));
	wr_dist(0x204U, BIT(0));
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_PENDING);

	wr_dist(0U, 0U);
	wr_dist(0x204U, BIT(0));
	expect_lr0(0U, 0U, 0U);

	/* Re-enable, ACK with pending behind it, then disable retracts pending. */
	wr_dist(0x0U, BIT(1));
	ack_and_save(0U, true);
	wr_dist(0U, 0U);
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_ACTIVE);
	eoi_and_save(0U, NULL);
	expect_lr0(0U, 0U, 0U);
	wr_dist(0x0U, BIT(1));
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_PENDING);
}

ZTEST(gic_virt, test_aff3_and_rss_affinity_validation)
{
	static const uint64_t aff3_aff[] = {UINT64_C(0x100000000),
					    UINT64_C(0x100000001)};
	static const uint64_t bad_aff[] = {BIT64(31), 1U};
	static const uint64_t wide_aff[] = {UINT64_C(0x10), 1U};
	static const uint64_t bad_phys[] = {0U, BIT64(24)};
	static const uint64_t high_aff[] = {0U, 16U};
	const struct gicv3_virt_spi_owner owner = {64U, 64U, 0xa0U};
	const struct gicv3_virt_config incomplete = {
		.spis = &owner, .spi_count = 1U,
		.phys_affinities = affinities, .affinity_count = 1U,
		.apply_physical = true,
	};
	const struct gicv3_virt_config invalid_phys = {
		.phys_affinities = bad_phys,
		.affinity_count = ARRAY_SIZE(bad_phys), .apply_physical = true,
	};
	const struct gicv3_virt_config rss_cfg = {
		.phys_affinities = high_aff,
		.affinity_count = ARRAY_SIZE(high_aff), .apply_physical = true,
	};

	zassert_equal(gicv3_virt_init(&gic, gic_cpus, 2U, bad_aff, 25U, UINT64_MAX),
		      -EINVAL);
	zassert_equal(gicv3_virt_init(&gic, gic_cpus, 2U, wide_aff, 25U, UINT64_MAX),
		      -EINVAL);
	zassert_ok(gicv3_virt_init(&gic, gic_cpus, 2U, aff3_aff, 25U, UINT64_MAX));
	zassert_not_equal(rd_dist(0x0004U) & BIT(24), 0U);
	zassert_equal(rd_gicr(0U, 0x8U, 8U) >> 32U, UINT64_C(0x01000000));
	zassert_equal(rd_irouter(32U), UINT64_C(0x100000000));
	reinit_gic(UINT64_MAX);
	zassert_equal(gicv3_virt_configure(&gic, &incomplete, 0U), -EINVAL);
	zassert_equal(gicv3_virt_configure(&gic, &invalid_phys, 0U), -EINVAL);
	for (uint32_t mask = 0U; mask < 3U; mask++) {
		gicv3_virt_test_set_rss(&gic, (mask & 1U) != 0U, (mask & 2U) != 0U);
		zassert_equal(gicv3_virt_configure(&gic, &rss_cfg, 0U), -ENOTSUP);
	}
	gicv3_virt_test_set_rss(&gic, true, true);
	zassert_ok(gicv3_virt_configure(&gic, &rss_cfg, 0U));
}

ZTEST(gic_virt, test_redistributor_frames_and_sleep_handshake)
{
	uint64_t typer0 = rd_gicr(0U, 8U, 8U);
	uint64_t typer1 = rd_gicr(1U, 8U, 8U);

	zassert_equal(typer0 >> 32U, 0U);
	zassert_equal(typer1 >> 32U, 1U);
	zassert_equal(typer0 & BIT(4), 0U);
	zassert_not_equal(typer1 & BIT(4), 0U);

	gicv3_virt_set_ppi_pending(&gic, 0U, 27U);
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), BIT(27));
	zassert_equal(rd_gicr(1U, 0x10200U, 4U), 0U);
	zassert_equal(gicv3_virt_send_sgi(&gic, 0U, BIT64(1)), BIT64(1));
	zassert_equal(rd_gicr(1U, 0x10200U, 4U), BIT(0));
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), BIT(27));
	zassert_ok(gicv3_virt_cpu_reset(&gic, 1U));
	zassert_equal(rd_gicr(1U, 0x10200U, 4U), 0U);
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), BIT(27));
	gicv3_virt_clear_ppi_pending(&gic, 0U, 27U);

	wr_gicr(0U, 0x14U, BIT(1));
	zassert_equal(rd_gicr(0U, 0x14U, 4U), BIT(1) | BIT(2));
	wr_dist(0x104U, BIT(0));
	wr_dist(0x204U, BIT(0));
	expect_lr0(0U, 0U, 0U);
	wr_gicr(0U, 0x14U, 0U);
	zassert_equal(rd_gicr(0U, 0x14U, 4U), 0U);
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_PENDING);
}

ZTEST(gic_virt, test_deliverable_irqs_gate_private_bank)
{
	zassert_equal(rd_gicr(0U, 0x10c00U, 4U), UINT32_C(0xaaaaaaaa));
	zassert_equal(rd_gicr(0U, 0x10c04U, 4U), 0U);
	reinit_gic(GENMASK64(1, 0) | BIT64(27));
	zassert_equal(rd_gicr(0U, 0x10c00U, 4U), UINT32_C(0x0000000a));
	zassert_equal(rd_gicr(0U, 0x10c04U, 4U), 0U);
	reinit_gic(GENMASK64(15, 0) | BIT64(27));
	gicv3_virt_set_ppi_pending(&gic, 0U, 26U);
	wr_gicr(0U, 0x10100U, BIT(26));
	wr_gicr(0U, 0x10200U, BIT(26));
	wr_gicr(0U, 0x10410U, UINT32_C(0x11223344));
	zassert_equal(rd_gicr(0U, 0x10200U, 4U) | rd_gicr(0U, 0x10100U, 4U) |
		      rd_gicr(0U, 0x10410U, 4U), 0U);
	gicv3_virt_clear_ppi_pending(&gic, 0U, 26U);
	wr_gicr(0U, 0x10100U, BIT(27));
	gicv3_virt_set_ppi_pending(&gic, 0U, 27U);
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), BIT(27));
	wr_gicr(0U, 0x10418U, UINT32_C(0x11223344));
	zassert_equal(rd_gicr(0U, 0x10418U, 4U), UINT32_C(0x11) << 24);
	expect_lr0(0U, 27U, ICH_LR_EL2_STATE_PENDING);
	reinit_gic(UINT64_MAX);
	zassert_equal(rd_gicr(0U, 0x10c00U, 4U), UINT32_C(0xaaaaaaaa));
}

ZTEST(gic_virt, test_unowned_spi_and_route_cb_isolation)
{
	const struct gicv3_virt_spi_owner owner = {40U, 40U, 0xa0U};
	const struct gicv3_virt_vspi vspi = {48U, 0xa0U};
	struct route_record record = {0};
	const struct gicv3_virt_config config = {
		.spis = &owner, .spi_count = 1U, .vspis = &vspi, .vspi_count = 1U,
		.phys_affinities = affinities,
		.affinity_count = ARRAY_SIZE(affinities),
		.route_cb = record_route_update, .user_data = &record,
	};

	zassert_ok(gicv3_virt_configure(&gic, &config, 0U));
	zassert_ok(gicv3_virt_start(&gic));
	wr_dist(0U, BIT(1));
	zassert_true(gicv3_virt_irq_owned(&gic, 40U));
	zassert_false(gicv3_virt_irq_owned(&gic, 48U));
	zassert_equal(record.calls, 1U);
	zassert_equal(record.last_intid, 40U);
	zassert_equal(record.last_vcpu, 0U);
	wr_dist(0x104U, BIT(0));
	wr_dist(0x204U, BIT(0));
	wr_dist(0x304U, BIT(0));
	wr_dist(0x420U, 0x11U);
	wr_irouter(32U, 1U);
	zassert_equal(rd_dist(0x104U) | rd_dist(0x204U) | rd_dist(0x304U) |
		      rd_dist(0x420U), 0U);
	zassert_equal(rd_irouter(32U), 0U);
	zassert_equal(record.calls, 1U);
	wr_dist(0x104U, BIT(16));
	wr_irouter(48U, 1U);
	zassert_equal(rd_irouter(48U), 1U);
	zassert_equal(record.calls, 1U);
	wr_dist(0x104U, BIT(8));
	wr_dist(0x204U, BIT(8));
	wr_dist(0x428U, 0x11U);
	zassert_equal(rd_dist(0x104U), BIT(8) | BIT(16));
	zassert_equal(rd_dist(0x204U), BIT(8));
	zassert_equal(rd_dist(0x428U), 0x11U);
	wr_irouter(40U, 1U);
	zassert_equal(record.calls, 2U);
	zassert_equal(record.last_intid, 40U);
	zassert_equal(record.last_vcpu, 1U);
	zassert_ok(gicv3_virt_reset(&gic));
	zassert_equal(record.calls, 3U);
	zassert_equal(record.last_intid, 40U);
	zassert_equal(record.last_vcpu, 0U);
}

/* Category 2: Software vs level vs edge SPI & PPI independence */

ZTEST(gic_virt, test_spi_level_and_software_pending)
{
	uint32_t cleared = 0U;
	uint64_t lr;

	wr_dist(0x104U, BIT(0));
	wr_dist(0x204U, BIT(0));
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, true));
	wr_dist(0x284U, BIT(0));
	zassert_equal(rd_dist(0x204U), BIT(0));
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
	zassert_equal(rd_dist(0x204U), 0U);
	wr_dist(0x204U, BIT(31));
	zassert_equal(rd_dist(0x204U), BIT(31));
	wr_dist(0x284U, BIT(31));
	zassert_equal(rd_dist(0x204U), 0U);

	/* Deasserting level after load/save does not requeue software pending. */
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, true));
	lr = cycle_lr0(0U, &cleared);
	zassert_equal(FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr), 32U);
	zassert_not_equal(lr & ICH_LR_EL2_STATE_PENDING, 0U);
	zassert_equal(cleared, 0U);
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
	zassert_equal(rd_dist(0x204U), 0U);

	/* Deasserting level retracts the saved pending half of ACTIVE|PENDING. */
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, true));
	ack_and_save(0U, true);
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_ACTIVE);
	eoi_and_save(0U, NULL);
	expect_lr0(0U, 0U, 0U);
	zassert_equal(rd_dist(0x204U), 0U);
}

ZTEST(gic_virt, test_spi_level_software_pending_survival_and_no_dup)
{
	struct gicv3_virt_cpuif_host_state host;
	uint64_t lr;
	unsigned int key;

	/* Software pending injected while active survives level deassertion. */
	wr_dist(0x104U, BIT(0));
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, true));
	ack_and_save(0U, false);
	wr_dist(0x204U, BIT(0));
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
	zassert_equal(rd_dist(0x204U), BIT(0));
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_ACTIVE | ICH_LR_EL2_STATE_PENDING);

	/* Software re-arm over saved ACTIVE|PENDING does not duplicate delivery. */
	reinit_gic(UINT64_MAX);
	wr_dist(0x104U, BIT(0));
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, true));
	ack_and_save(0U, true);
	wr_dist(0x204U, BIT(0));
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
	zassert_equal(rd_dist(0x204U), BIT(0));

	key = irq_lock();
	lr = load_lr0(0U, &host);
	zassert_equal(lr & ICH_LR_EL2_STATE_MASK,
		      ICH_LR_EL2_STATE_ACTIVE | ICH_LR_EL2_STATE_PENDING);
	write_sysreg(lr & ~ICH_LR_EL2_STATE_ACTIVE, ICH_LR0_EL2);
	save_cpuif(0U, &host);
	irq_unlock(key);
	zassert_equal(rd_dist(0x204U), BIT(0));

	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_PENDING);
	ack_and_save(0U, false);
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_ACTIVE);
	eoi_and_save(0U, NULL);
	expect_lr0(0U, 0U, 0U);
	zassert_equal(rd_dist(0x204U), 0U);
}

ZTEST(gic_virt, test_level_ppi_lifecycle_and_resident_deassert)
{
	struct gicv3_virt_cpuif_host_state host;
	uint32_t cleared = 0U;
	uint64_t released = 0U;
	unsigned int key;

	wr_gicr(0U, 0x10100U, BIT(27));
	zassert_equal(gicv3_virt_set_ppi_level(&gic, 0U, 32U, true), -EINVAL);
	zassert_equal(gicv3_virt_set_ppi_level(&gic, 2U, 27U, true), -EINVAL);

	zassert_ok(gicv3_virt_set_ppi_level(&gic, 0U, 27U, true));
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), BIT(27));
	expect_lr0(0U, 27U, ICH_LR_EL2_STATE_PENDING);
	zassert_ok(gicv3_virt_set_ppi_level(&gic, 0U, 27U, false));
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), 0U);
	expect_lr0(0U, 0U, 0U);

	gicv3_virt_set_ppi_pending(&gic, 0U, 27U);
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), BIT(27));
	gicv3_virt_clear_ppi_pending(&gic, 0U, 27U);
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), 0U);

	/* Resident deassert while PENDING drops without leaking SW pending. */
	zassert_ok(gicv3_virt_set_ppi_level(&gic, 0U, 27U, true));
	key = irq_lock();
	zassert_equal(load_lr0(0U, &host) & ICH_LR_EL2_STATE_MASK,
		      ICH_LR_EL2_STATE_PENDING);
	zassert_ok(gicv3_virt_set_ppi_level(&gic, 0U, 27U, false));
	save_released(0U, &host, &cleared, &released);
	irq_unlock(key);
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), 0U);
	zassert_equal(cleared & BIT(27), 0U);
	expect_lr0(0U, 0U, 0U);

	/* Ack does not report cleared; resident deassert drops phantom pending. */
	zassert_ok(gicv3_virt_set_ppi_level(&gic, 0U, 27U, true));
	key = irq_lock();
	(void)load_lr0(0U, &host);
	ack_lr0(false);
	save_released(0U, &host, &cleared, &released);
	zassert_equal(cleared & BIT(27), 0U);
	zassert_equal(load_lr0(0U, &host) & ICH_LR_EL2_STATE_MASK,
		      ICH_LR_EL2_STATE_MASK);
	zassert_ok(gicv3_virt_set_ppi_level(&gic, 0U, 27U, false));
	save_released(0U, &host, &cleared, &released);
	irq_unlock(key);
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), 0U);
	zassert_equal(cleared & BIT(27), 0U);
	expect_lr0(0U, 27U, ICH_LR_EL2_STATE_ACTIVE);
	eoi_and_save(0U, &released);
	expect_lr0(0U, 0U, 0U);
}

ZTEST(gic_virt, test_level_ppi_software_pending_survives_deassert)
{
	wr_gicr(0U, 0x10100U, BIT(27));
	zassert_ok(gicv3_virt_set_ppi_level(&gic, 0U, 27U, true));
	ack_and_save(0U, false);
	wr_gicr(0U, 0x10200U, BIT(27));
	zassert_ok(gicv3_virt_set_ppi_level(&gic, 0U, 27U, false));
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), BIT(27));
	expect_lr0(0U, 27U, ICH_LR_EL2_STATE_ACTIVE | ICH_LR_EL2_STATE_PENDING);
}

ZTEST(gic_virt, test_edge_spi_trigger_pulse_and_held_high)
{
	wr_dist(0xc08U, 2U);
	zassert_equal(rd_dist(0xc08U), 2U);
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, true));
	zassert_equal(rd_dist(0x204U), BIT(0));
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
	zassert_equal(rd_dist(0x204U), BIT(0));
	wr_dist(0x284U, BIT(0));
	zassert_equal(rd_dist(0x204U), 0U);

	/* Pulse low->high->low before load, then held-high: each delivers once. */
	wr_dist(0x104U, BIT(0));
	for (uint32_t held = 0U; held < 2U; held++) {
		zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, true));
		if (held == 0U) {
			zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
		}
		expect_lr0(0U, 32U, ICH_LR_EL2_STATE_PENDING);
		ack_and_save(0U, false);
		expect_lr0(0U, 32U, ICH_LR_EL2_STATE_ACTIVE);
		eoi_and_save(0U, NULL);
		expect_lr0(0U, 0U, 0U);
		zassert_equal(rd_dist(0x204U), 0U);
	}

	wr_dist(0x284U, BIT(0));
	zassert_equal(rd_dist(0x204U), 0U);
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, true));
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_PENDING);
	wr_dist(0x284U, BIT(0));
	expect_lr0(0U, 0U, 0U);
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
	wr_dist(0xc08U, 0U);
	zassert_equal(rd_dist(0xc08U), 0U);
}

static void edge_spi_setup_high(void)
{
	reinit_gic(UINT64_MAX);
	wr_dist(0xc08U, 2U);
	wr_dist(0x104U, BIT(0));
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, true));
}

ZTEST(gic_virt, test_edge_spi_resident_coalescing_and_retrigger)
{
	struct gicv3_virt_cpuif_host_state host;
	uint64_t lr;
	unsigned int key;

	/* Edge #2 arriving after live ACK survives into shadow ISPENDR. */
	edge_spi_setup_high();
	key = irq_lock();
	lr = load_lr0(0U, &host);
	zassert_equal(FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr), 32U);
	zassert_equal(lr & ICH_LR_EL2_STATE_MASK, ICH_LR_EL2_STATE_PENDING);
	ack_lr0(false);
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, true));
	save_cpuif(0U, &host);
	irq_unlock(key);
	zassert_equal(rd_dist(0x204U), BIT(0));
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_ACTIVE | ICH_LR_EL2_STATE_PENDING);

	/* Edge #2 arriving before live ACK coalesces without redelivery. */
	edge_spi_setup_high();
	key = irq_lock();
	lr = load_lr0(0U, &host);
	zassert_equal(FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr), 32U);
	zassert_equal(lr & ICH_LR_EL2_STATE_MASK, ICH_LR_EL2_STATE_PENDING);
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, true));
	write_sysreg((lr & ~ICH_LR_EL2_STATE_MASK) | ICH_LR_EL2_STATE_ACTIVE,
		     ICH_LR0_EL2);
	save_cpuif(0U, &host);
	irq_unlock(key);
	zassert_equal(rd_dist(0x204U), 0U);
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_ACTIVE);

	/* Edge #2 arriving after live ACK+EOI completion is injected. */
	edge_spi_setup_high();
	key = irq_lock();
	lr = load_lr0(0U, &host);
	zassert_equal(FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr), 32U);
	zassert_equal(lr & ICH_LR_EL2_STATE_MASK, ICH_LR_EL2_STATE_PENDING);
	ack_lr0(false);
	write_sysreg(lr & ~ICH_LR_EL2_STATE_MASK, ICH_LR0_EL2);
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, true));
	save_cpuif(0U, &host);
	irq_unlock(key);
	zassert_equal(rd_dist(0x204U), BIT(0));
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_PENDING);
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
}

ZTEST(gic_virt, test_spi_set_pending_before_trigger_config)
{
	const struct gicv3_virt_spi_owner owner = {40U, 40U, 0xa0U};
	const struct gicv3_virt_vspi vspi = {48U, 0xa0U};
	const struct gicv3_virt_config config = {
		.spis = &owner, .spi_count = 1U, .vspis = &vspi, .vspi_count = 1U,
		.phys_affinities = affinities,
		.affinity_count = ARRAY_SIZE(affinities),
	};

	/*
	 * An edge latched while the SPI is still disabled with the reset
	 * level configuration is delivered once after the Guest programs
	 * GICD_ICFGR as edge and enables the SPI.
	 */
	zassert_equal(rd_dist(0xc08U), 0U);
	zassert_ok(gicv3_virt_irq_set_pending(&gic, 32U));
	zassert_ok(gicv3_virt_irq_set_pending(&gic, 32U));
	zassert_equal(rd_dist(0x204U), BIT(0));
	expect_lr0(0U, 0U, 0U);
	wr_dist(0xc08U, 2U);
	zassert_equal(rd_dist(0x204U), BIT(0));
	wr_dist(0x104U, BIT(0));
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_PENDING);
	ack_and_save(0U, false);
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_ACTIVE);
	eoi_and_save(0U, NULL);
	expect_lr0(0U, 0U, 0U);
	zassert_equal(rd_dist(0x204U), 0U);

	/* A latch on an enabled level SPI is not retracted by a deassert. */
	wr_dist(0xc08U, 0U);
	zassert_ok(gicv3_virt_irq_set_pending(&gic, 32U));
	zassert_ok(gicv3_virt_irq_set_level(&gic, 32U, false));
	zassert_equal(rd_dist(0x204U), BIT(0));
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_PENDING);
	ack_and_save(0U, false);
	eoi_and_save(0U, NULL);
	expect_lr0(0U, 0U, 0U);
	zassert_equal(rd_dist(0x204U), 0U);

	/* Only virtual SPIs of the VM can be latched. */
	zassert_equal(gicv3_virt_irq_set_pending(NULL, 32U), -EINVAL);
	zassert_equal(gicv3_virt_irq_set_pending(&gic, 31U), -EINVAL);
	zassert_ok(gicv3_virt_configure(&gic, &config, 0U));
	zassert_equal(gicv3_virt_irq_set_pending(&gic, 40U), -EINVAL);
	zassert_equal(gicv3_virt_irq_set_pending(&gic, 47U), -EINVAL);
	zassert_ok(gicv3_virt_irq_set_pending(&gic, 48U));
}

ZTEST(gic_virt, test_active_register_and_cpuif_deactivation)
{
	wr_dist(0x304U, BIT(0));
	zassert_equal(rd_dist(0x304U), BIT(0));
	wr_dist(0x104U, BIT(0));
	wr_dist(0x204U, BIT(0));
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_MASK);
	zassert_equal(rd_dist(0x304U), BIT(0));
	zassert_equal(rd_dist(0x204U), BIT(0));

	wr_dist(0x384U, BIT(0));
	zassert_equal(rd_dist(0x304U), 0U);
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_PENDING);

	wr_dist(0x284U, BIT(0));
	wr_dist(0x304U, BIT(0));
	expect_lr0(0U, 32U, ICH_LR_EL2_STATE_ACTIVE);
	eoi_and_save(0U, NULL);
	zassert_equal(rd_dist(0x304U), 0U);
}

ZTEST(gic_virt, test_disable_active_pending_unqueues_pending)
{
	wr_dist(0x104U, BIT(16));
	wr_dist(0x204U, BIT(16));
	ack_and_save(0U, true);
	wr_dist(0x184U, BIT(16));
	zassert_equal(rd_dist(0x204U), BIT(16));
	expect_lr0(0U, 48U, ICH_LR_EL2_STATE_ACTIVE);
	eoi_and_save(0U, NULL);

	wr_gicr(0U, 0x10100U, BIT(27));
	gicv3_virt_set_ppi_pending(&gic, 0U, 27U);
	ack_and_save(0U, true);
	wr_gicr(0U, 0x10180U, BIT(27));
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), BIT(27));
	expect_lr0(0U, 27U, ICH_LR_EL2_STATE_ACTIVE);
	eoi_and_save(0U, NULL);
}

/* Category 3: CPU interface & List Register boundaries */

ZTEST(gic_virt, test_cpuif_hcr_tc_and_sre_el2_trapping)
{
	const struct gicv3_virt_config config = {
		.phys_affinities = affinities,
		.affinity_count = ARRAY_SIZE(affinities),
	};
	struct gicv3_virt_cpuif_host_state host;
	uint64_t host_sre_el2 = read_sysreg(ICC_SRE_EL2);
	bool en_read_only;
	unsigned int key;

	write_sysreg(host_sre_el2 & ~ICC_SRE_ELx_EN_BIT, ICC_SRE_EL2);
	en_read_only = (read_sysreg(ICC_SRE_EL2) & ICC_SRE_ELx_EN_BIT) != 0U;
	write_sysreg(host_sre_el2, ICC_SRE_EL2);

	key = irq_lock();
	zassert_ok(gicv3_virt_cpuif_load(&gic, 0U, &host));
	zassert_equal(read_sysreg(ICH_HCR_EL2) & ICH_HCR_EL2_TC_BIT, 0U);
	zassert_not_equal(read_sysreg(ICC_SRE_EL2) & ICC_SRE_ELx_EN_BIT, 0U);
	save_cpuif(0U, &host);
	irq_unlock(key);

	zassert_ok(gicv3_virt_configure(&gic, &config, 0U));
	key = irq_lock();
	zassert_ok(gicv3_virt_cpuif_load(&gic, 0U, &host));
	zassert_not_equal(read_sysreg(ICH_HCR_EL2) & ICH_HCR_EL2_TC_BIT, 0U);
	zassert_equal((read_sysreg(ICC_SRE_EL2) & ICC_SRE_ELx_EN_BIT) != 0U,
		      en_read_only);
	zassert_not_equal(read_sysreg(ICC_SRE_EL2) & ICC_SRE_ELx_SRE_BIT, 0U);
	save_cpuif(0U, &host);
	irq_unlock(key);

	sys_wr(ICC_SYS(SRE), ICC_SRE_ELx_DIB_BIT);
	(void)cycle_lr0(0U, NULL);
	zassert_equal(sys_rd(ICC_SYS(SRE)), ICC_SRE_ELx_DIB_BIT);
}

ZTEST(gic_virt, test_group1_and_eoi_mode_fixed_zero)
{
	struct gicv3_virt_cpuif_host_state host;
	uint64_t original_ctlr = read_sysreg(ICC_CTLR_EL1);
	uint64_t lr;
	unsigned int key;

	wr_dist(0U, BIT(0));
	zassert_equal(rd_dist(0U) & BIT(1), 0U);
	zassert_not_equal(rd_dist(0U) & BIT(4), 0U);
	wr_dist(0x104U, BIT(0));
	wr_dist(0x204U, BIT(0));
	expect_lr0(0U, 0U, 0U);
	wr_dist(0U, BIT(1));
	zassert_equal(rd_dist(0U) & BIT(1), BIT(1));

	wr_dist(0x084U, 0U);
	wr_dist(0xd04U, UINT32_MAX);
	zassert_equal(rd_dist(0x084U), UINT32_MAX);
	zassert_equal(rd_dist(0xd04U), 0U);
	wr_gicr(0U, 0x10080U, 0U);
	wr_gicr(0U, 0x10d00U, UINT32_MAX);
	zassert_equal(rd_gicr(0U, 0x10080U, 4U), UINT32_MAX);
	zassert_equal(rd_gicr(0U, 0x10d00U, 4U), 0U);

	sys_wr(ICC_SYS(IGRPEN0), 1U);
	zassert_equal(sys_rd(ICC_SYS(IGRPEN0)), 0U);
	sys_wr(ICC_SYS(IGRPEN1), 1U);
	zassert_equal(sys_rd(ICC_SYS(IGRPEN1)), 1U);
	sys_wr(ICC_SYS(CTLR), ICC_CTLR_EL1_EOI_MODE);
	zassert_equal(sys_rd(ICC_SYS(CTLR)) & ICC_CTLR_EL1_EOI_MODE, 0U);
	sys_wr(ICC_SYS(DIR), 32U);
	zassert_equal(sys_rd(ICC_SYS(DIR)), 0U);

	key = irq_lock();
	write_sysreg(original_ctlr | ICC_CTLR_EL1_EOI_MODE, ICC_CTLR_EL1);
	lr = load_lr0(0U, &host);
	zassert_not_equal(lr & ICH_LR_EL2_GROUP1, 0U);
	zassert_not_equal(lr & ICH_LR_EL2_EOI, 0U);
	zassert_equal(read_sysreg(ICH_VMCR_EL2) & ICH_VMCR_EL2_VEOIMODE, 0U);
	zassert_not_equal(read_sysreg(ICH_VMCR_EL2) & ICH_VMCR_EL2_VENG1, 0U);
	save_cpuif(0U, &host);
	write_sysreg(original_ctlr, ICC_CTLR_EL1);

	(void)load_lr0(0U, &host);
	zassert_equal(read_sysreg(ICC_CTLR_EL1) & ICC_CTLR_EL1_EOI_MODE, 0U);
	write_sysreg(read_sysreg(ICC_CTLR_EL1) | ICC_CTLR_EL1_EOI_MODE,
		     ICC_CTLR_EL1);
	save_cpuif(0U, &host);
	(void)load_lr0(0U, &host);
	zassert_equal(read_sysreg(ICC_CTLR_EL1) & ICC_CTLR_EL1_EOI_MODE, 0U);
	save_cpuif(0U, &host);
	irq_unlock(key);
}

ZTEST(gic_virt, test_icc_ctlr_pmr_and_bpr1_cbpr)
{
	struct gicv3_virt_cpuif_host_state host;
	uint64_t original_ctlr = read_sysreg(ICC_CTLR_EL1);
	uint64_t vtr = read_sysreg(ICH_VTR_EL2);
	uint64_t caps = (FIELD_GET(ICH_VTR_EL2_PRIBITS_MASK, vtr) <<
			 ICC_CTLR_EL1_PRIBITS_SHIFT) |
			(FIELD_GET(ICH_VTR_EL2_IDBITS_MASK, vtr) <<
			 ICC_CTLR_EL1_IDBITS_SHIFT) |
			(((vtr & ICH_VTR_EL2_SEIS_BIT) != 0U) ?
			 BIT(ICC_CTLR_EL1_SEIS_SHIFT) : 0U) |
			(((vtr & ICH_VTR_EL2_A3V_BIT) != 0U) ?
			 BIT(ICC_CTLR_EL1_A3V_SHIFT) : 0U);
	uint64_t value = 0U;
	unsigned int key = irq_lock();

	zassert_ok(gicv3_virt_cpuif_load(&gic, 0U, &host));
	write_sysreg((read_sysreg(ICH_VMCR_EL2) & ~ICH_VMCR_EL2_VPMR_MASK) |
		     (UINT64_C(0x40) << ICH_VMCR_EL2_VPMR_SHIFT), ICH_VMCR_EL2);
	save_cpuif(0U, &host);
	zassert_ok(gicv3_virt_cpuif_load(&gic, 0U, &host));
	zassert_equal(FIELD_GET(ICH_VMCR_EL2_VPMR_MASK,
				read_sysreg(ICH_VMCR_EL2)), 0x40U);
	zassert_equal(gicv3_virt_sysreg_read(&gic, 0U, ICC_SYS(CTLR), &value),
		      -EBUSY);
	save_cpuif(0U, &host);
	irq_unlock(key);
	zassert_equal(sys_rd(ICC_SYS(CTLR)), caps);
	for (uint32_t step = 0U; step < 2U; step++) {
		uint64_t wr = (step == 0U) ? UINT64_MAX : 0U;

		sys_wr(ICC_SYS(CTLR), wr);
		zassert_equal(sys_rd(ICC_SYS(CTLR)),
			      (step == 0U) ? (caps | ICC_CTLR_EL1_CBPR) : caps);
		key = irq_lock();
		zassert_ok(gicv3_virt_cpuif_load(&gic, 0U, &host));
		zassert_equal((read_sysreg(ICH_VMCR_EL2) &
			       ICH_VMCR_EL2_VCBPR) != 0U, step == 0U);
		save_cpuif(0U, &host);
		irq_unlock(key);
	}
	write_sysreg(original_ctlr, ICC_CTLR_EL1);
	sys_wr(ICC_SYS(BPR0), 3U);
	sys_wr(ICC_SYS(BPR1), 5U);
	zassert_equal(sys_rd(ICC_SYS(BPR0)), 3U);
	zassert_equal(sys_rd(ICC_SYS(BPR1)), 5U);
	sys_wr(ICC_SYS(CTLR), ICC_CTLR_EL1_CBPR);
	zassert_equal(sys_rd(ICC_SYS(BPR1)), 4U);
	sys_wr(ICC_SYS(BPR1), 2U);
	zassert_equal(sys_rd(ICC_SYS(BPR1)), 4U);
	sys_wr(ICC_SYS(BPR0), 7U);
	zassert_equal(sys_rd(ICC_SYS(BPR1)), 7U);
	sys_wr(ICC_SYS(CTLR), 0U);
	zassert_equal(sys_rd(ICC_SYS(BPR1)), 5U);
}

ZTEST(gic_virt, test_icc_rpr_and_apr_tracking)
{
	uint32_t pre_bits = FIELD_GET(ICH_VTR_EL2_PREBITS_MASK,
				      read_sysreg(ICH_VTR_EL2)) + 1U;
	uint32_t apr_count = MIN(BIT(MAX(pre_bits, 5U) - 5U), 4U);
	uint32_t shift = 8U - pre_bits;

	zassert_equal(sys_rd(ICC_SYS(RPR)), 0xffU);
	sys_wr(ICC_SYS(AP0R0), BIT(4));
	zassert_equal(sys_rd(ICC_SYS(RPR)), (uint64_t)(4U << shift));
	sys_wr(ICC_SYS(AP1R0), BIT(0));
	zassert_equal(sys_rd(ICC_SYS(RPR)), 0U);
	sys_wr(ICC_SYS(AP0R0), 0U);
	sys_wr(ICC_SYS(AP1R0), 0U);
	zassert_equal(sys_rd(ICC_SYS(RPR)), 0xffU);
	if (apr_count < 4U) {
		sys_wr(ICC_SYS(AP0R3), BIT(4));
		zassert_equal(sys_rd(ICC_SYS(RPR)), 0xffU);
		sys_wr(ICC_SYS(AP0R3), 0U);
	}
}

ZTEST(gic_virt, test_lr_overflow_maintenance_and_cpu_has_pending)
{
	struct gicv3_virt_cpuif_host_state host;
	uint64_t hcr;
	unsigned int key;

	wr_dist(0x104U, UINT32_MAX);
	wr_dist(0x204U, UINT32_MAX);
	key = irq_lock();
	zassert_ok(gicv3_virt_cpuif_load(&gic, 0U, &host));
	hcr = read_sysreg(ICH_HCR_EL2);
	zassert_not_equal(hcr & ICH_HCR_EL2_UIE_BIT, 0U);
	zassert_not_equal(hcr & ICH_HCR_EL2_LRENPIE_BIT, 0U);
	zassert_equal(hcr & ICH_HCR_EL2_NPIE_BIT, 0U);
	save_cpuif(0U, &host);
	irq_unlock(key);

	reinit_gic(UINT64_MAX);
	zassert_false(gicv3_virt_cpu_has_pending(NULL, 0U));
	zassert_false(gicv3_virt_cpu_has_pending(&gic, 2U));
	wr_dist(0x0U, 0U);
	gicv3_virt_set_ppi_pending(&gic, 0U, 1U);
	zassert_false(gicv3_virt_cpu_has_pending(&gic, 0U));
	wr_dist(0x0U, BIT(1));
	wr_gicr(0U, 0x10100U, BIT(1));
	zassert_true(gicv3_virt_cpu_has_pending(&gic, 0U));
	gicv3_virt_clear_ppi_pending(&gic, 0U, 1U);
	zassert_false(gicv3_virt_cpu_has_pending(&gic, 0U));
	gicv3_virt_set_ppi_pending(&gic, 0U, 1U);
	expect_lr0(0U, 1U, ICH_LR_EL2_STATE_PENDING);
	zassert_true(gicv3_virt_cpu_has_pending(&gic, 0U));
	ack_and_save(0U, false);
	zassert_false(gicv3_virt_cpu_has_pending(&gic, 0U));
	gicv3_virt_set_ppi_pending(&gic, 0U, 1U);
	wr_gicr(0U, 0x14U, BIT(1));
	zassert_false(gicv3_virt_cpu_has_pending(&gic, 0U));
	wr_gicr(0U, 0x14U, 0U);
	zassert_true(gicv3_virt_cpu_has_pending(&gic, 0U));
	reinit_gic(BIT64(27));
	wr_gicr(0U, 0x10100U, BIT(1));
	zassert_false(gicv3_virt_cpu_has_pending(&gic, 0U));
}

ZTEST(gic_virt, test_resident_ppi_cancel_rearm_and_coalescing)
{
	struct gicv3_virt_cpuif_host_state host;
	unsigned int key;

	wr_gicr(0U, 0x10100U, BIT(27));

	/* Cancelling pending while resident drops it without resurrecting. */
	gicv3_virt_set_ppi_pending(&gic, 0U, 27U);
	key = irq_lock();
	zassert_equal(load_lr0(0U, &host) & ICH_LR_EL2_STATE_MASK,
		      ICH_LR_EL2_STATE_PENDING);
	gicv3_virt_clear_ppi_pending(&gic, 0U, 27U);
	zassert_false(gicv3_virt_gicr_mmio_write(&gic, 0x10200U, 4U, BIT(27), NULL));
	save_released(0U, &host, NULL, NULL);
	irq_unlock(key);
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), 0U);
	expect_lr0(0U, 0U, 0U);

	/* Cancelling ACTIVE|PENDING preserves ACTIVE; duplicate pending coalesces. */
	gicv3_virt_set_ppi_pending(&gic, 0U, 27U);
	key = irq_lock();
	(void)load_lr0(0U, &host);
	ack_lr0(true);
	gicv3_virt_clear_ppi_pending(&gic, 0U, 27U);
	save_released(0U, &host, NULL, NULL);
	irq_unlock(key);
	expect_lr0(0U, 27U, ICH_LR_EL2_STATE_ACTIVE);
	eoi_and_save(0U, NULL);

	wr_gicr(0U, 0x10200U, BIT(27));
	key = irq_lock();
	(void)load_lr0(0U, &host);
	gicv3_virt_set_ppi_pending(&gic, 0U, 27U);
	ack_lr0(false);
	save_released(0U, &host, NULL, NULL);
	irq_unlock(key);
	expect_lr0(0U, 27U, ICH_LR_EL2_STATE_ACTIVE);
	eoi_and_save(0U, NULL);

	/* Clear then re-arm while live LR exists keeps re-armed PPI on save. */
	gicv3_virt_set_ppi_pending(&gic, 0U, 27U);
	key = irq_lock();
	(void)load_lr0(0U, &host);
	gicv3_virt_clear_ppi_pending(&gic, 0U, 27U);
	gicv3_virt_set_ppi_pending(&gic, 0U, 27U);
	save_released(0U, &host, NULL, NULL);
	irq_unlock(key);
	zassert_equal(rd_gicr(0U, 0x10200U, 4U), BIT(27));
	expect_lr0(0U, 27U, ICH_LR_EL2_STATE_PENDING);
}

ZTEST(gic_virt, test_sgi_coalescing)
{
	struct gicv3_virt_cpuif_host_state host;
	uint64_t lr;
	unsigned int key;

	wr_gicr(0U, 0x10100U, BIT(0));
	zassert_not_equal(gicv3_virt_send_sgi(&gic, 1U, BIT64(40)) & BIT64(0), 0U);
	key = irq_lock();
	lr = load_lr0(0U, &host);
	zassert_equal(FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr), 0U);
	zassert_equal(lr & ICH_LR_EL2_STATE_MASK, ICH_LR_EL2_STATE_PENDING);
	(void)gicv3_virt_send_sgi(&gic, 1U, BIT64(40));
	ack_lr0(false);
	save_released(0U, &host, NULL, NULL);
	irq_unlock(key);
	expect_lr0(0U, 0U, ICH_LR_EL2_STATE_ACTIVE);
}

/* Category 4: Physical SPI passthrough & Split EOI */

ZTEST(gic_virt, test_physical_spi_hw_vs_sw_lr_and_host_iar)
{
	struct gicv3_virt_cpuif_host_state host;
	struct phys_spi64_ctx ctx;
	uint64_t released = 0U;
	uint64_t lr;
	uint32_t iar;

	/* Owned SPI without apply_physical asserted via ISPENDR uses SW LR. */
	configure_spi(64U, false);
	wr_dist(0x108U, BIT(0));
	wr_dist(0x208U, BIT(0));
	lr = cycle_lr0(0U, NULL);
	zassert_equal(FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr), 64U);
	zassert_equal(lr & ICH_LR_EL2_HW, 0U);
	zassert_not_equal(lr & ICH_LR_EL2_EOI, 0U);
	zassert_equal(lr & ICH_LR_EL2_STATE_MASK, ICH_LR_EL2_STATE_PENDING);

	/* Owned SPI entered via phy_irq_enter uses HW LR and retires on EOI. */
	reinit_gic(UINT64_MAX);
	configure_spi(40U, false);
	wr_dist(0x104U, BIT(8));
	zassert_ok(gicv3_virt_phy_irq_enter(&gic, 40U, 0U));
	zassert_equal(rd_dist(0x204U), BIT(8));
	zassert_equal(rd_dist(0x304U), 0U);

	lr = cycle_lr0(0U, NULL);
	zassert_equal(FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr), 40U);
	zassert_equal(FIELD_GET(ICH_LR_EL2_PINTID_MASK, lr), 40U);
	zassert_not_equal(lr & ICH_LR_EL2_HW, 0U);
	zassert_not_equal(lr & ICH_LR_EL2_GROUP1, 0U);
	zassert_equal(lr & ICH_LR_EL2_STATE_MASK, ICH_LR_EL2_STATE_PENDING);
	ack_and_save(0U, false);
	zassert_equal(rd_dist(0x304U), BIT(8));
	expect_lr0(0U, 40U, ICH_LR_EL2_STATE_ACTIVE);
	eoi_and_save(0U, &released);
	zassert_not_equal(released & BIT64(40), 0U);
	zassert_false(irq_active(0U, 40U));

	/* Passthrough SPI software ISPENDR waits for Host IAR before HW LR. */
	reinit_gic(UINT64_MAX);
	phys_spi64_begin(&ctx, true);
	wr_dist(0x208U, BIT(0));
	zassert_not_equal(sys_read32(GIC_DIST_BASE + 0x208U) & BIT(0), 0U);
	zassert_equal(rd_dist(0x208U), BIT(0));
	zassert_equal(load_lr0(0U, &host), 0U);
	save_cpuif(0U, &host);

	iar = (uint32_t)(read_sysreg(ICC_IAR1_EL1) & 0xffffffU);
	if (iar == 64U) {
		zassert_ok(gicv3_virt_phy_irq_enter(&gic, iar, 0U));
		lr = load_lr0(0U, &host);
		zassert_equal(FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr), 64U);
		zassert_not_equal(lr & ICH_LR_EL2_HW, 0U);
		zassert_equal(lr & ICH_LR_EL2_STATE_MASK,
			      ICH_LR_EL2_STATE_PENDING);
		save_cpuif(0U, &host);
		write_sysreg(64U, ICC_EOIR1_EL1);
		write_sysreg(64U, ICC_DIR_EL1);
	}
	phys_spi64_end(&ctx);
	zassert_equal(iar, 64U);
}

ZTEST(gic_virt, test_phy_irq_enter_routing_and_active_owner)
{
	uint32_t target = 0U;

	configure_spi(40U, false);
	wr_dist(0x104U, BIT(8));
	zassert_equal(gicv3_virt_phy_irq_enter(&gic, 40U, 1U), -EINVAL);
	wr_irouter(40U, 1U);
	zassert_equal(gicv3_virt_phy_irq_enter(&gic, 40U, 0U), -EINVAL);
	zassert_equal(gicv3_virt_phy_irq_enter_routed(&gic, 41U, &target),
		      -EINVAL);

	zassert_ok(gicv3_virt_phy_irq_enter_routed(&gic, 40U, &target));
	zassert_equal(target, 1U);
	expect_lr0(1U, 40U, ICH_LR_EL2_STATE_PENDING);
	expect_lr0(0U, 0U, 0U);

	/* Active SPI retains original owner across route change until cleared. */
	reinit_gic(UINT64_MAX);
	wr_dist(0x104U, 1U);
	wr_dist(0x204U, 1U);
	ack_and_save(0U, false);
	wr_irouter(32U, 1U);
	wr_dist(0x204U, 1U);
	expect_lr0(1U, 0U, 0U);
	wr_dist(0x384U, 1U);
	expect_lr0(1U, 32U, ICH_LR_EL2_STATE_PENDING);
}

ZTEST(gic_virt, test_stale_hw_lr_does_not_deactivate_new_physical)
{
	struct gicv3_virt_cpuif_host_state host;
	struct phys_spi64_ctx ctx;
	uint64_t released = 0U;
	uint64_t lr;
	uint32_t iar;
	uint32_t active_old = 0U;
	uint32_t active_new = 0U;

	/* 1. New phy_irq_enter before save_released survives stale EOI. */
	phys_spi64_begin(&ctx, true);
	iar = phys_spi64_enter_save(&host, true, ICH_LR_EL2_STATE_ACTIVE);
	if (iar == 64U) {
		(void)load_lr0(0U, &host);
		write_sysreg(0U, ICH_LR0_EL2);
		zassert_ok(gicv3_virt_phy_irq_enter(&gic, iar, 0U));
		save_released(0U, &host, NULL, &released);
		active_old = sys_read32(GIC_DIST_BASE + 0x308U);
		zassert_equal(rd_dist(0x208U), BIT(0));
		lr = load_lr0(0U, &host);
		zassert_equal(FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr), 64U);
		zassert_equal(lr & ICH_LR_EL2_STATE_MASK,
			      ICH_LR_EL2_STATE_PENDING);
		save_cpuif(0U, &host);
	}
	phys_spi64_end(&ctx);
	zassert_equal(iar, 64U);
	zassert_not_equal(released & BIT64(0), 0U);
	zassert_not_equal(active_old & BIT(0), 0U);

	/* 2. Concurrent physical ISACTIVER before save_released survives. */
	reinit_gic(UINT64_MAX);
	released = 0U;
	phys_spi64_begin(&ctx, true);
	iar = phys_spi64_enter_save(&host, true, ICH_LR_EL2_STATE_ACTIVE);
	if (iar == 64U) {
		(void)load_lr0(0U, &host);
		write_sysreg(0U, ICH_LR0_EL2);
		phys_write32(0x308U, BIT(0));
		save_released(0U, &host, NULL, &released);
		active_new = sys_read32(GIC_DIST_BASE + 0x308U);
		phys_write32(0x388U, BIT(0));
	}
	phys_spi64_end(&ctx);
	zassert_equal(iar, 64U);
	zassert_not_equal(released & BIT64(0), 0U);
	zassert_not_equal(active_new & BIT(0), 0U);
}

ZTEST(gic_virt, test_save_released_ignores_restored_host_lr)
{
	struct gicv3_virt_cpuif_host_state host;
	const uint64_t host_lr = 40U | ICH_LR_EL2_EOI | ICH_LR_EL2_GROUP1 |
				 ICH_LR_EL2_STATE_ACTIVE;
	uint64_t released = 0U;
	uint64_t lr;
	unsigned int key;

	configure_spi(40U, false);
	wr_dist(0x104U, BIT(8));
	zassert_ok(gicv3_virt_phy_irq_enter(&gic, 40U, 0U));

	key = irq_lock();
	write_sysreg(host_lr, ICH_LR1_EL2);
	lr = load_lr0(0U, &host);
	zassert_equal(FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr), 40U);
	zassert_not_equal(lr & ICH_LR_EL2_HW, 0U);
	ack_lr0(false);
	save_cpuif(0U, &host);
	irq_unlock(key);

	eoi_and_save(0U, &released);
	zassert_not_equal(released & BIT64(40), 0U);
	zassert_false(irq_active(0U, 40U));

	wr_dist(0x204U, BIT(8));
	lr = cycle_lr0(0U, NULL);
	zassert_equal(FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr), 40U);
	zassert_equal(lr & ICH_LR_EL2_HW, 0U);
	write_sysreg(0U, ICH_LR1_EL2);
}

ZTEST(gic_virt, test_physical_distributor_registers_and_edge_rejection)
{
	const struct gicv3_virt_spi_owner owner = {64U, 64U, 0xa0U};
	const struct gicv3_virt_config cfg = {
		.spis = &owner, .spi_count = 1U,
		.phys_affinities = affinities,
		.affinity_count = ARRAY_SIZE(affinities), .apply_physical = true,
	};
	uintptr_t icfgr_reg = GIC_DIST_BASE + 0xc10U;
	uint32_t orig_icfgr = sys_read32(icfgr_reg);
	uint32_t orig_group64 = phys_spi_group(64U);
	uint32_t orig_group65;
	uint32_t actual_group;
	uint32_t actual_icfgr;
	uint32_t actual_pend;

	sys_write32((orig_icfgr & ~3U) | 2U, icfgr_reg);
	zassert_equal(gicv3_virt_configure(&gic, &cfg, 0U), -EINVAL);
	sys_write32(orig_icfgr, icfgr_reg);
	configure_spi(64U, true);
	actual_group = phys_spi_group(64U);
	wr_dist(0xc10U, 2U);
	zassert_equal(rd_dist(0xc10U) & 3U, 0U);
	actual_icfgr = sys_read32(icfgr_reg);
	zassert_equal(actual_icfgr & 3U, 0U);
	zassert_equal(actual_icfgr & ~3U, orig_icfgr & ~3U);
	zassert_ok(gicv3_virt_destroy(&gic));
	sys_write32(orig_group64, GIC_DIST_BASE + 0x88U);
	zassert_equal(sys_read32(icfgr_reg), orig_icfgr);
	zassert_equal(actual_group & ~BIT(0), orig_group64 & ~BIT(0));
	reinit_gic(UINT64_MAX);
	orig_group65 = phys_spi_group(65U);
	configure_spi(65U, true);
	wr_dist(0x208U, BIT(1));
	actual_pend = sys_read32(GIC_DIST_BASE + 0x208U);
	sys_write32(BIT(1), GIC_DIST_BASE + 0x288U);
	zassert_ok(gicv3_virt_destroy(&gic));
	sys_write32(orig_group65, GIC_DIST_BASE + 0x88U);
	zassert_not_equal(actual_pend & BIT(1), 0U);
}

ZTEST(gic_virt, test_hw_lr_cancel_and_clear_pending_active_interactions)
{
	struct gicv3_virt_cpuif_host_state host;
	struct phys_spi64_ctx ctx;
	uint64_t released = 0U;
	uint64_t lr;
	uint32_t iar;
	uint32_t active_mid = 0U;
	uint32_t active_end = 0U;

	/* 1. Cancelling saved pending HW LR deactivates physical SPI. */
	phys_spi64_begin(&ctx, true);
	iar = phys_spi64_enter_save(&host, true, ICH_LR_EL2_STATE_PENDING);
	if (iar == 64U) {
		wr_dist(0x288U, BIT(0));
	}
	active_end = sys_read32(GIC_DIST_BASE + 0x308U);
	phys_spi64_end(&ctx);
	zassert_equal(iar, 64U);
	zassert_equal(active_end & BIT(0), 0U);

	/* 2. ICPENDR on ACTIVE|PENDING HW LR preserves active until EOI. */
	reinit_gic(UINT64_MAX);
	phys_spi64_begin(&ctx, true);
	iar = phys_spi64_enter_save(&host, true, ICH_LR_EL2_STATE_MASK);
	if (iar == 64U) {
		wr_dist(0x288U, BIT(0));
		active_mid = sys_read32(GIC_DIST_BASE + 0x308U);
		zassert_true(irq_active(0U, 64U));
		lr = load_lr0(0U, &host);
		zassert_not_equal(lr & ICH_LR_EL2_HW, 0U);
		zassert_equal(lr & ICH_LR_EL2_STATE_MASK,
			      ICH_LR_EL2_STATE_ACTIVE);
		write_sysreg(0U, ICH_LR0_EL2);
		phys_write32(0x388U, BIT(0));
		save_released(0U, &host, NULL, &released);
		active_end = sys_read32(GIC_DIST_BASE + 0x308U);
	}
	phys_spi64_end(&ctx);
	zassert_equal(iar, 64U);
	zassert_not_equal(active_mid & BIT(0), 0U);
	zassert_not_equal(released, 0U);
	zassert_equal(active_end & BIT(0), 0U);

	/* 3. ICACTIVER on ACTIVE|PENDING HW LR preserves until ICPENDR. */
	reinit_gic(UINT64_MAX);
	phys_spi64_begin(&ctx, true);
	iar = phys_spi64_enter_save(&host, true, ICH_LR_EL2_STATE_MASK);
	if (iar == 64U) {
		wr_dist(0x388U, BIT(0));
		active_mid = sys_read32(GIC_DIST_BASE + 0x308U);
		zassert_false(irq_active(0U, 64U));
		wr_dist(0x288U, BIT(0));
		active_end = sys_read32(GIC_DIST_BASE + 0x308U);
	}
	phys_spi64_end(&ctx);
	zassert_equal(iar, 64U);
	zassert_not_equal(active_mid & BIT(0), 0U);
	zassert_equal(active_end & BIT(0), 0U);
}

static void verify_physical_deactivate(bool split_eoi)
{
	struct gicv3_virt_cpuif_host_state host;
	struct phys_spi64_ctx ctx;
	uint32_t exp_icactiver = split_eoi ? 0U : 1U;
	uint32_t iar;

	phys_spi64_begin(&ctx, split_eoi);
	iar = phys_spi64_enter_save(&host, split_eoi, ICH_LR_EL2_STATE_PENDING);
	if (iar == 64U) {
		for (uint32_t phase = 0U; phase < 2U; phase++) {
			if (phase == 1U) {
				zassert_equal(phys_spi64_enter_save(&host,
					split_eoi, ICH_LR_EL2_STATE_ACTIVE), 64U);
			}
			atomic_clear(&dist_write_icactiver);
			atomic_clear(&dist_write_icpendr);
			wr_dist((phase == 0U) ? 0x288U : 0x388U, BIT(0));
			zassert_equal(atomic_get(&dist_write_icactiver),
				      exp_icactiver);
			zassert_equal(atomic_get(&dist_write_icpendr),
				      (phase == 0U) ? 1 : 0);
			zassert_equal(sys_read32(GIC_DIST_BASE + 0x308U) &
				      BIT(0), 0U);
			if (!split_eoi) {
				write_sysreg(64U, ICC_EOIR1_EL1);
			} else if (phase == 1U) {
				zassert_equal(phys_spi64_trigger_iar(true), 64U);
				write_sysreg(64U, ICC_DIR_EL1);
			}
		}
	}
	phys_spi64_end(&ctx);
	zassert_equal(iar, 64U);
}

ZTEST(gic_virt, test_physical_deactivate_split_eoi_clears_active)
{
	verify_physical_deactivate(true);
}

ZTEST(gic_virt, test_physical_deactivate_direct_eoi_clears_active)
{
	verify_physical_deactivate(false);
}

/* Category 5: Concurrency, residency & lifecycle */

ZTEST(gic_virt, test_cpuif_pe_exclusivity_and_sync_blocking)
{
	static struct gicv3_virt_state other;
	static struct gicv3_virt_cpu_state other_cpus[1];
	struct gicv3_virt_cpuif_host_state host;
	struct gicv3_virt_cpuif_host_state alt_host;
	unsigned int key;

	zassert_ok(gicv3_virt_init(&other, other_cpus, 1U, affinities, 25U,
				   UINT64_MAX));
	zassert_true(gicv3_virt_gicd_mmio_write(&other, 0x0U, 4U, BIT(1)));

	key = irq_lock();
	zassert_ok(gicv3_virt_cpuif_load(&gic, 0U, &host));
	zassert_equal(gicv3_virt_cpuif_load(&gic, 1U, &alt_host), -EBUSY);
	zassert_equal(gicv3_virt_cpuif_load(&other, 0U, &alt_host), -EBUSY);
	zassert_equal(gicv3_virt_sync_begin(&gic, 1U), -EAGAIN);
	zassert_equal(gicv3_virt_cpuif_load(&gic, 1U, &alt_host), -EAGAIN);
	save_cpuif(0U, &host);

	zassert_ok(gicv3_virt_sync_begin(&gic, 1U));
	zassert_equal(gicv3_virt_reset(&gic), -EBUSY);
	gicv3_virt_sync_end(&gic, 1U);

	zassert_ok(gicv3_virt_cpuif_load(&gic, 1U, &alt_host));
	save_cpuif(1U, &alt_host);
	zassert_ok(gicv3_virt_cpuif_load(&other, 0U, &alt_host));
	zassert_ok(gicv3_virt_cpuif_save(&other, 0U, &alt_host, NULL));
	irq_unlock(key);

	zassert_ok(gicv3_virt_destroy(&other));
	zassert_ok(gicv3_virt_reset(&gic));
}

ZTEST(gic_virt, test_irq_is_active_live_local_and_remote_busy)
{
	struct gicv3_virt_cpuif_host_state host;
	bool active = true;
	unsigned int key;

	wr_gicr(0U, 0x10100U, BIT(27));
	gicv3_virt_set_ppi_pending(&gic, 0U, 27U);

	key = irq_lock();
	zassert_equal(load_lr0(0U, &host) & ICH_LR_EL2_STATE_MASK,
		      ICH_LR_EL2_STATE_PENDING);
	zassert_ok(gicv3_virt_irq_is_active(&gic, 0U, 27U, &active));
	zassert_false(active);
	ack_lr0(false);
	zassert_ok(gicv3_virt_irq_is_active(&gic, 0U, 27U, &active));
	zassert_true(active);
	write_sysreg(0U, ICH_LR0_EL2);
	zassert_ok(gicv3_virt_irq_is_active(&gic, 0U, 27U, &active));
	zassert_false(active);
	save_released(0U, &host, NULL, NULL);
	irq_unlock(key);

	zassert_equal(gicv3_virt_irq_is_active(&gic, 0U, GICV3_VIRT_MAX_INTID,
					       &active), -EINVAL);
	active = false;
	gicv3_virt_test_set_residency(&gic, 1U, true, read_mpidr_el1() + 1U);
	zassert_equal(gicv3_virt_irq_is_active(&gic, 1U, 27U, &active), -EBUSY);
	zassert_false(active);
	zassert_equal(gicv3_virt_irq_is_active(&gic, 0U, 32U, &active), -EBUSY);

	gicv3_virt_test_set_residency(&gic, 1U, true, read_mpidr_el1());
	zassert_ok(gicv3_virt_irq_is_active(&gic, 1U, 27U, &active));
	zassert_false(active);
	gicv3_virt_test_set_residency(&gic, 1U, false, 0U);
}

ZTEST(gic_virt, test_cpu_reset_retires_or_preserves_hw_spi)
{
	struct gicv3_virt_cpuif_host_state host;
	struct phys_spi64_ctx ctx;
	uint64_t lr;
	uint32_t iar;
	uint32_t active_after_reset = 0U;

	phys_spi64_begin(&ctx, true);
	iar = phys_spi64_enter_save(&host, true, ICH_LR_EL2_STATE_ACTIVE);
	if (iar == 64U) {
		zassert_true(irq_active(0U, 64U));
		gicv3_virt_test_set_residency(&gic, 1U, true,
					      read_mpidr_el1() + 1U);
		zassert_equal(gicv3_virt_cpu_reset(&gic, 0U), -EBUSY);
		lr = load_lr0(0U, &host);
		zassert_not_equal(lr & ICH_LR_EL2_HW, 0U);
		zassert_equal(FIELD_GET(ICH_LR_EL2_VINTID_MASK, lr), 64U);
		zassert_equal(lr & ICH_LR_EL2_STATE_MASK,
			      ICH_LR_EL2_STATE_ACTIVE);
		save_cpuif(0U, &host);

		gicv3_virt_test_set_residency(&gic, 1U, false, 0U);
		zassert_ok(gicv3_virt_cpu_reset(&gic, 0U));
		active_after_reset = sys_read32(GIC_DIST_BASE + 0x308U);
		zassert_equal(phys_spi64_trigger_iar(true), 64U);
		write_sysreg(64U, ICC_DIR_EL1);
	}
	phys_spi64_end(&ctx);
	zassert_equal(iar, 64U);
	zassert_equal(active_after_reset & BIT(0), 0U);
}

static void dirty_spi64_cfg(void)
{
	wr_dist8(0x440U, 0x11U);
	wr_irouter(64U, 1U);
	wr_dist(0x108U, BIT(0));
}

ZTEST(gic_virt, test_reconfigure_drops_hw_lr_and_restores_physical)
{
	const struct gicv3_virt_spi_owner owner = {
		.host_irq = 64U, .guest_irq = 64U, .priority = 0xa0U,
	};
	const struct gicv3_virt_config physical_cfg = {
		.spis = &owner, .spi_count = 1U,
		.phys_affinities = affinities,
		.affinity_count = ARRAY_SIZE(affinities), .apply_physical = true,
	};
	const struct gicv3_virt_config virtual_only = {
		.phys_affinities = affinities,
		.affinity_count = ARRAY_SIZE(affinities),
	};
	struct gicv3_virt_cpuif_host_state host;
	struct phys_spi64_ctx ctx;
	struct phys_spi64_saved orig;
	uint32_t iar;

	phys_spi64_capture(&orig);
	phys_spi64_begin(&ctx, true);
	iar = phys_spi64_trigger_iar(true);
	if (iar == 64U) {
		zassert_ok(gicv3_virt_phy_irq_enter(&gic, iar, 0U));
		(void)load_lr0(0U, &host);
		zassert_equal(gicv3_virt_configure(&gic, &physical_cfg, 0U),
			      -EBUSY);
		ack_lr0(false);
		save_cpuif(0U, &host);
		zassert_true(irq_active(0U, 64U));

		zassert_ok(gicv3_virt_configure(&gic, &physical_cfg, 0U));
		zassert_ok(gicv3_virt_start(&gic));
		wr_dist(0U, BIT(1));
		zassert_false(irq_active(0U, 64U));
		zassert_equal(load_lr0(0U, &host), 0U);
		save_cpuif(0U, &host);
	}
	phys_spi64_end(&ctx);
	zassert_equal(iar, 64U);

	reinit_gic(UINT64_MAX);
	zassert_ok(gicv3_virt_configure(&gic, &physical_cfg, 0U));
	zassert_ok(gicv3_virt_start(&gic));
	dirty_spi64_cfg();
	zassert_ok(gicv3_virt_configure(&gic, &virtual_only, 0U));
	phys_spi64_assert_eq(&orig);
	zassert_ok(gicv3_virt_destroy(&gic));
}

ZTEST(gic_virt, test_stop_start_lifecycle_and_phy_irq_gating)
{
	configure_spi(64U, true);
	wr_dist(0x108U, BIT(0));
	zassert_equal(phys_spi_enabled(64U), 1U);
	zassert_ok(gicv3_virt_stop(&gic));
	zassert_equal(phys_spi_enabled(64U), 0U);
	zassert_equal(rd_dist(0x108U), BIT(0));
	zassert_equal(gicv3_virt_irq_vcpu(&gic, 64U), 0);
	zassert_equal(gicv3_virt_phy_irq_enter(&gic, 64U, 0U), -EAGAIN);
	zassert_ok(gicv3_virt_start(&gic));
	zassert_equal(phys_spi_enabled(64U), 1U);
	zassert_ok(gicv3_virt_destroy(&gic));
}

ZTEST(gic_virt, test_reset_and_destroy_restore_configuration)
{
	const struct gicv3_virt_spi_owner owner = {
		.host_irq = 40U, .guest_irq = 40U, .priority = 0x40U,
	};
	const struct gicv3_virt_vspi vspi = {.intid = 48U, .priority = 0x30U};
	const struct gicv3_virt_config prio_cfg = {
		.spis = &owner, .spi_count = 1U, .vspis = &vspi, .vspi_count = 1U,
		.phys_affinities = affinities,
		.affinity_count = ARRAY_SIZE(affinities),
	};
	struct phys_spi64_saved orig;

	phys_spi64_capture(&orig);
	zassert_ok(gicv3_virt_configure(&gic, &prio_cfg, 0U));
	wr_dist(0U, BIT(1));
	wr_dist(0x428U, 0x11U);
	wr_dist(0x430U, 0x12U);
	zassert_ok(gicv3_virt_reset(&gic));
	zassert_equal(rd_dist(0x428U), 0x40U);
	zassert_equal(rd_dist(0x430U), 0x30U);
	zassert_ok(gicv3_virt_destroy(&gic));

	reinit_gic(UINT64_MAX);
	configure_spi(64U, true);
	dirty_spi64_cfg();
	zassert_ok(gicv3_virt_reset(&gic));
	zassert_equal(phys_spi_route(64U), 0U);
	dirty_spi64_cfg();
	zassert_ok(gicv3_virt_destroy(&gic));
	phys_spi64_assert_eq(&orig);
}

ZTEST(gic_virt, test_virtual_spi_capacity_boundary)
{
	static struct gicv3_virt_vspi vspis[GICV3_VIRT_VIRTUAL_SPI_MAX + 1U];
	const struct gicv3_virt_config ok_cfg = {
		.vspis = vspis,
		.vspi_count = GICV3_VIRT_VIRTUAL_SPI_MAX,
		.phys_affinities = affinities,
		.affinity_count = ARRAY_SIZE(affinities),
	};
	const struct gicv3_virt_config over_cfg = {
		.vspis = vspis,
		.vspi_count = GICV3_VIRT_VIRTUAL_SPI_MAX + 1U,
		.phys_affinities = affinities,
		.affinity_count = ARRAY_SIZE(affinities),
	};
	uint32_t last_vspi = 32U + GICV3_VIRT_VIRTUAL_SPI_MAX - 1U;

	for (size_t i = 0U; i < ARRAY_SIZE(vspis); i++) {
		vspis[i].intid = 32U + (uint32_t)i;
		vspis[i].priority = 0xa0U;
	}

	zassert_ok(gicv3_virt_configure(&gic, &ok_cfg, 0U));
	zassert_ok(gicv3_virt_irq_set_level(&gic, last_vspi, true));
	zassert_ok(gicv3_virt_irq_set_level(&gic, last_vspi, false));
	zassert_equal(gicv3_virt_irq_set_level(&gic, last_vspi + 1U, true), -EINVAL);
	zassert_ok(gicv3_virt_destroy(&gic));

	reinit_gic(UINT64_MAX);
	zassert_equal(gicv3_virt_configure(&gic, &over_cfg, 0U), -EINVAL);
}

ZTEST_SUITE(gic_virt, NULL, NULL, before, NULL, NULL);
