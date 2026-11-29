# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_include_directories(
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_BINARY_DIR}"
)

set(zvisor_generator "${ZEPHYR_BASE}/scripts/zvisor/dts/gen_defines.py")
set(zvisor_output_dir "${ZEPHYR_BINARY_DIR}/zvisor")
set(zvisor_header "${ZEPHYR_BINARY_DIR}/include/generated/zephyr/zvisor_generated.h")
set(zvisor_vms_inc "${CMAKE_CURRENT_BINARY_DIR}/zvisor_vms.inc")
file(MAKE_DIRECTORY "${zvisor_output_dir}" "${ZEPHYR_BINARY_DIR}/include/generated/zephyr")

execute_process(
  COMMAND ${PYTHON_EXECUTABLE} "${zvisor_generator}"
    --edt-pickle "${ZEPHYR_BINARY_DIR}/edt.pickle"
    --host-config "${ZEPHYR_BINARY_DIR}/.config"
    --header-out "${zvisor_header}"
    --vms-out "${zvisor_vms_inc}"
    --zvisor-out "${zvisor_output_dir}/zvisor.json"
  COMMAND_ERROR_IS_FATAL ANY
)

zephyr_library_sources(
    vaddr.c
    payload.c
    vcpu.c
    vcpu_thread.c
    vdev.c
    vm.c
    vm_dt.c
    zvisor.c
)

file(GLOB zvisor_arch_scripts CONFIGURE_DEPENDS
  "${ZEPHYR_BASE}/scripts/zvisor/dts/arch/*.py"
)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${zvisor_generator}"
  "${ZEPHYR_BASE}/scripts/zvisor/dts/zvisorlib.py"
  "${ZEPHYR_BASE}/scripts/zvisor/dts/extract.py"
  "${ZEPHYR_BASE}/scripts/zvisor/dts/validate.py"
  ${zvisor_arch_scripts}
  "${ZEPHYR_BINARY_DIR}/edt.pickle"
  "${ZEPHYR_BINARY_DIR}/.config"
)

add_subdirectory_ifdef(CONFIG_ZVISOR_IVSHMEM_FLAT ivshmem)
add_subdirectory_ifdef(CONFIG_ZVISOR_SHELL shell)
