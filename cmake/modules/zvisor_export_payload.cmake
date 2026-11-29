# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

# Copy a Sysbuild Guest image's current kernel ELF and BIN artifacts to the
# deterministic zvisor_payload.{elf,bin} paths after the Guest builds.

if("${BINARY_DIR}" STREQUAL "" OR "${IMAGE}" STREQUAL "")
  message(FATAL_ERROR "zvisor_export_payload.cmake requires BINARY_DIR and IMAGE")
endif()

set(cache_file "${BINARY_DIR}/CMakeCache.txt")
if(NOT EXISTS "${cache_file}")
  message(FATAL_ERROR "Sysbuild image ${IMAGE} cache is missing: ${cache_file}")
endif()

foreach(format ELF BIN)
  file(STRINGS "${cache_file}" matches REGEX "^BYPRODUCT_KERNEL_${format}_NAME:[^=]*=")
  if("${matches}" STREQUAL "")
    message(FATAL_ERROR "Sysbuild image ${IMAGE} produces no kernel ${format}")
  endif()
  list(GET matches -1 line)
  string(REGEX REPLACE "^BYPRODUCT_KERNEL_${format}_NAME:[^=]*=" "" artifact "${line}")
  if("${artifact}" STREQUAL "" OR NOT EXISTS "${artifact}")
    message(FATAL_ERROR "Sysbuild image ${IMAGE} kernel ${format} is missing: ${artifact}")
  endif()
  string(TOLOWER "${format}" extension)
  set(output "${BINARY_DIR}/zephyr/zvisor_payload.${extension}")
  if(NOT "${artifact}" STREQUAL "${output}")
    execute_process(
      COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${artifact}" "${output}"
      COMMAND_ERROR_IS_FATAL ANY
    )
  endif()
endforeach()
