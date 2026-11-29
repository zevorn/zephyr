/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>

_ASM_FILE_PROLOGUE

/*
 * int arm64_test_irq_dispatch_preserves_lr(uint32_t intid)
 *
 * Call z_arm64_irq_dispatch() from assembly and compare the link register
 * after the call with the address the call must return to. A dispatch path
 * that lets a nested BL overwrite x30 is detected here, which a C caller
 * cannot observe because it spills x30 to its own stack frame.
 */
GTEXT(arm64_test_irq_dispatch_preserves_lr)
arm64_test_irq_dispatch_preserves_lr:
	stp	x29, x30, [sp, #-32]!
	mov	x29, sp
	str	x19, [sp, #16]
	adr	x19, 1f
	bl	z_arm64_irq_dispatch
1:	cmp	x30, x19
	cset	x0, ne
	ldr	x19, [sp, #16]
	ldp	x29, x30, [sp], #32
	ret
