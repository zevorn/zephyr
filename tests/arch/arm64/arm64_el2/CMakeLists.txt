# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
get_filename_component(zephyr_base ${CMAKE_CURRENT_SOURCE_DIR}/../../../.. ABSOLUTE)
set(DTC_OVERLAY_FILE ${zephyr_base}/boards/qemu/cortex_a53/qemu_cortex_a53_el2.overlay)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(arm64_el2)

target_include_directories(app PRIVATE
  ${ZEPHYR_BASE}/kernel/include
  ${ZEPHYR_BASE}/arch/${ARCH}/include
  )

target_sources(app PRIVATE src/main.c)
