# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(zvisor_vm_runtime)

include(${ZEPHYR_BASE}/cmake/modules/zvisor.cmake)

set(guest_elf "${PROJECT_BINARY_DIR}/vm_runtime_guest.elf")
set(guest_bin "${PROJECT_BINARY_DIR}/vm_runtime_guest.bin")
add_custom_command(
  OUTPUT "${guest_elf}" "${guest_bin}"
  BYPRODUCTS "${PROJECT_BINARY_DIR}/vm_runtime_guest.o"
  COMMAND ${CMAKE_C_COMPILER} -c "${CMAKE_CURRENT_SOURCE_DIR}/guest/guest.S"
    -o "${PROJECT_BINARY_DIR}/vm_runtime_guest.o"
  COMMAND ${CMAKE_LINKER} -T "${CMAKE_CURRENT_SOURCE_DIR}/guest/guest.ld"
    "${PROJECT_BINARY_DIR}/vm_runtime_guest.o" -o "${guest_elf}"
  COMMAND ${CMAKE_OBJCOPY} -O binary "${guest_elf}" "${guest_bin}"
  DEPENDS guest/guest.S guest/guest.ld guest/guest_layout.h
  VERBATIM
)
zvisor_add_image(TARGET app NAME vm_runtime_guest ELF "${guest_elf}" BIN "${guest_bin}"
  ALIGNMENT 16)
zvisor_bind_vm(TARGET app VM_IDS 0 IMAGE vm_runtime_guest)

target_include_directories(
  app PRIVATE
  ${ZEPHYR_BASE}/arch/arm64/core
  ${ZEPHYR_BASE}/subsys/zvisor
  guest
)
target_sources(
  app PRIVATE
  src/test_vm_runtime.c
  src/test_wake.c
  src/test_lifecycle.c
  src/test_psci.c
)
# Count directed IPIs sent by the signaling thread; every call still reaches the arch.
target_link_options(app PUBLIC "LINKER:--wrap=arch_sched_directed_ipi")
