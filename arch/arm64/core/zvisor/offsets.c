/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <gen_offset.h>

#include "switch.h"

BUILD_ASSERT(sizeof(((struct arm64_guest_exit *)0)->type) == sizeof(uint32_t),
	     "ARM64 guest exit type must be 32-bit");

GEN_ABS_SYM_BEGIN(arm64_guest_ctx_offset_abs_syms)

GEN_NAMED_OFFSET_STRUCT(arm64_guest_ctx, regs, regs);
GEN_NAMED_OFFSET_STRUCT(arm64_guest_ctx, el1.sp_el1, el1_sp_el1);
GEN_NAMED_OFFSET_STRUCT(arm64_guest_ctx, pc, pc);
GEN_NAMED_OFFSET_STRUCT(arm64_guest_ctx, pstate, pstate);
GEN_NAMED_OFFSET_STRUCT(arm64_guest_ctx, exit.esr, exit_esr);
GEN_NAMED_OFFSET_STRUCT(arm64_guest_ctx, exit.far, exit_far);
GEN_NAMED_OFFSET_STRUCT(arm64_guest_ctx, exit.hpfar, exit_hpfar);
GEN_NAMED_OFFSET_STRUCT(arm64_guest_ctx, exit.type, exit_type);
GEN_NAMED_OFFSET_STRUCT(arm64_guest_ctx, host_return, host_return);
GEN_NAMED_OFFSET_STRUCT(arm64_guest_ctx, fp, fp);

GEN_ABS_SYM_END
