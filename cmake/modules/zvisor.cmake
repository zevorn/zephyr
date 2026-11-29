# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

# Host build API for ZVisor Guest images.
#
# Every enabled vm@<id> in the Host devicetree boots from one image bound with
# zvisor_bind_vm() or zvisor_bind_sysbuild_guests(). The binding defines the
# linker symbols zvisor_vm<id>_payload_{start,end,entry_gpa,boot_arg0..3}.

include_guard(GLOBAL)

function(_zvisor_check_arguments caller)
  if(DEFINED arg_UNPARSED_ARGUMENTS OR DEFINED arg_KEYWORDS_MISSING_VALUES)
    message(FATAL_ERROR
      "${caller}: unexpected arguments or missing values: "
      "${arg_UNPARSED_ARGUMENTS} ${arg_KEYWORDS_MISSING_VALUES}"
    )
  endif()
  foreach(key IN LISTS ARGN)
    # Test for an empty value, never for truthiness: VM ID 0 is valid.
    if("${arg_${key}}" STREQUAL "")
      message(FATAL_ERROR "${caller} requires ${key}")
    endif()
  endforeach()
endfunction()

function(_zvisor_check_target caller target)
  if(NOT TARGET "${target}")
    message(FATAL_ERROR "${caller}: unknown target '${target}'")
  endif()
endfunction()

# CMake regular expressions have no bounded repetition; lengths bound the digits.
function(_zvisor_is_uint out value max_hex_digits max_digits)
  string(LENGTH "${value}" length)
  if(value MATCHES "^0[xX][0-9a-fA-F]+$")
    math(EXPR length "${length} - 2")
    if(NOT length GREATER max_hex_digits)
      set(${out} TRUE PARENT_SCOPE)
      return()
    endif()
  elseif(value MATCHES "^(0|[1-9][0-9]*)$" AND NOT length GREATER max_digits)
    set(${out} TRUE PARENT_SCOPE)
    return()
  endif()
  set(${out} FALSE PARENT_SCOPE)
endfunction()

# Normalize VM IDs to decimal devicetree cell values.
function(_zvisor_vm_ids out)
  set(ids)
  foreach(value IN LISTS ARGN)
    _zvisor_is_uint(valid "${value}" 8 10)
    if(NOT valid)
      message(FATAL_ERROR "Invalid VM ID '${value}'")
    endif()
    math(EXPR id "${value}")
    if(id GREATER 4294967295)
      message(FATAL_ERROR "VM ID ${value} does not fit in a devicetree cell")
    elseif(id IN_LIST ids)
      message(FATAL_ERROR "VM ID ${id} is listed more than once")
    endif()
    list(APPEND ids "${id}")
  endforeach()
  set(${out} "${ids}" PARENT_SCOPE)
endfunction()

function(_zvisor_check_uint64 caller value)
  _zvisor_is_uint(valid "${value}" 16 20)
  string(LENGTH "${value}" length)
  if(NOT valid OR (length EQUAL 20 AND value STRGREATER "18446744073709551615"))
    message(FATAL_ERROR "${caller}: '${value}' is not a uint64 value")
  endif()
endfunction()

function(_zvisor_image_alignment out value)
  if("${value}" STREQUAL "")
    set(value 8)
  elseif(NOT value MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "ALIGNMENT must be a positive integer")
  endif()
  math(EXPR remainder "${value} & (${value} - 1)")
  if(NOT remainder EQUAL 0)
    message(FATAL_ERROR "ALIGNMENT must be a power of two")
  endif()
  set(${out} "${value}" PARENT_SCOPE)
endfunction()

function(_zvisor_resources out)
  set(resources "${ZEPHYR_BINARY_DIR}/zvisor/zvisor.json")
  if(NOT EXISTS "${resources}")
    message(FATAL_ERROR "ZVisor VM resources ${resources} are missing; enable CONFIG_ZVISOR")
  endif()
  set(${out} "${resources}" PARENT_SCOPE)
endfunction()

# Usage:
#   zvisor_export_guest(VM_ID <id> OUTPUT_DIR <dir> [BOARD <board>]
#                       [ZEPHYR_BASE <dir>] [SHARED_VM_IDS <id>...])
#
# Write the Guest view of VM <id> to <dir> at configure time: guest.dts and
# guest.json. BOARD also writes the Kconfig fragment guest.conf for that board,
# adapted to the target Zephyr tree (ZEPHYR_BASE, default ${ZEPHYR_BASE}).
# SHARED_VM_IDS names the other VMs booting the same Guest image; their Guest
# hardware must match VM <id>.
function(zvisor_export_guest)
  cmake_parse_arguments(PARSE_ARGV 0 arg "" "VM_ID;OUTPUT_DIR;BOARD;ZEPHYR_BASE" "SHARED_VM_IDS")
  _zvisor_check_arguments(zvisor_export_guest VM_ID OUTPUT_DIR)
  _zvisor_vm_ids(vm_id ${arg_VM_ID})
  list(LENGTH vm_id count)
  if(NOT count EQUAL 1)
    message(FATAL_ERROR "zvisor_export_guest: VM_ID takes one VM ID")
  endif()
  _zvisor_vm_ids(shared_ids ${arg_SHARED_VM_IDS})
  _zvisor_resources(resources)
  cmake_path(ABSOLUTE_PATH arg_OUTPUT_DIR BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" NORMALIZE)
  set(scripts "${ZEPHYR_BASE}/scripts/zvisor/dts")
  set(options)
  set(inputs)
  if(NOT "${arg_BOARD}" STREQUAL "")
    if("${arg_ZEPHYR_BASE}" STREQUAL "")
      set(arg_ZEPHYR_BASE "${ZEPHYR_BASE}")
    endif()
    cmake_path(ABSOLUTE_PATH arg_ZEPHYR_BASE NORMALIZE)
    list(APPEND options --board "${arg_BOARD}" --zephyr-base "${arg_ZEPHYR_BASE}")
    # The target architecture Kconfig shapes guest.conf.
    file(GLOB arch_kconfigs CONFIGURE_DEPENDS "${arg_ZEPHYR_BASE}/arch/*/core/Kconfig")
    list(APPEND inputs ${arch_kconfigs})
  elseif(NOT "${arg_ZEPHYR_BASE}" STREQUAL "")
    message(FATAL_ERROR "zvisor_export_guest: ZEPHYR_BASE requires BOARD")
  endif()
  foreach(id IN LISTS shared_ids)
    list(APPEND options --shared-vm-id "${id}")
  endforeach()
  execute_process(
    COMMAND "${PYTHON_EXECUTABLE}" "${scripts}/gen_dts.py" --zvisor "${resources}"
            --vm-id "${vm_id}" --output-dir "${arg_OUTPUT_DIR}" ${options}
    COMMAND_ERROR_IS_FATAL ANY
  )
  file(GLOB bindings CONFIGURE_DEPENDS "${ZEPHYR_BASE}/dts/bindings/zvisor/*.yaml")
  file(GLOB arch_scripts CONFIGURE_DEPENDS "${scripts}/arch/*.py")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${resources}"
    "${scripts}/gen_dts.py"
    "${scripts}/check_guest.py"
    "${scripts}/extract.py"
    "${scripts}/validate.py"
    "${scripts}/zvisorlib.py"
    ${arch_scripts}
    ${bindings}
    ${inputs}
  )
endfunction()

# Usage:
#   zvisor_embed_image(TARGET <target> BIN <file> SYMBOLS <symbol>...
#                      [ALIGNMENT <pow2>] [SECTION <section>])
#
# Embed <file> once in <target>. Each <symbol> gets the global labels
# <symbol>_start and <symbol>_end around the same bytes in one assembly file.
# zvisor_bind_vm() embeds VM images with it; a boot contract without a Host VM
# description can call it directly. SECTION defaults to .rodata.<first symbol>.
function(zvisor_embed_image)
  cmake_parse_arguments(PARSE_ARGV 0 arg "" "TARGET;BIN;ALIGNMENT;SECTION" "SYMBOLS")
  _zvisor_check_arguments(zvisor_embed_image TARGET BIN SYMBOLS)
  _zvisor_check_target(zvisor_embed_image "${arg_TARGET}")
  _zvisor_image_alignment(alignment "${arg_ALIGNMENT}")
  get_property(embedded TARGET "${arg_TARGET}" PROPERTY ZVISOR_EMBEDDED_SYMBOLS)
  set(start_labels "")
  set(end_labels "")
  foreach(symbol IN LISTS arg_SYMBOLS)
    if(NOT symbol MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
      message(FATAL_ERROR "zvisor_embed_image: invalid symbol '${symbol}'")
    elseif(symbol IN_LIST embedded)
      message(FATAL_ERROR "zvisor_embed_image: ${symbol} is already embedded in ${arg_TARGET}")
    endif()
    list(APPEND embedded "${symbol}")
    foreach(edge start end)
      string(APPEND ${edge}_labels
        ".global ${symbol}_${edge}\n.type ${symbol}_${edge}, %object\n${symbol}_${edge}:\n"
      )
    endforeach()
  endforeach()
  set_property(TARGET "${arg_TARGET}" PROPERTY ZVISOR_EMBEDDED_SYMBOLS "${embedded}")

  list(GET arg_SYMBOLS 0 name)
  if("${arg_SECTION}" STREQUAL "")
    set(section ".rodata.${name}")
  elseif(arg_SECTION MATCHES "^[A-Za-z0-9_.-]+$")
    set(section "${arg_SECTION}")
  else()
    message(FATAL_ERROR "zvisor_embed_image: invalid SECTION '${arg_SECTION}'")
  endif()
  cmake_path(ABSOLUTE_PATH arg_BIN BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
  string(REPLACE "\\" "\\\\" incbin_path "${arg_BIN}")
  string(REPLACE "\"" "\\\"" incbin_path "${incbin_path}")
  set(source "${ZEPHYR_BINARY_DIR}/zvisor/images/${arg_TARGET}/${name}.S")
  configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/zvisor_image.S.in" "${source}" @ONLY)
  set_property(SOURCE "${source}" TARGET_DIRECTORY "${arg_TARGET}"
               PROPERTY OBJECT_DEPENDS "${arg_BIN}"
  )
  target_sources("${arg_TARGET}" PRIVATE "${source}")
endfunction()

# Usage:
#   zvisor_add_image(TARGET <target> NAME <name> [ELF <file>] [BIN <file>]
#                    [ENTRY_OFFSET <offset>] [ALIGNMENT <pow2>]
#                    [SECTION <section>] [DEPENDS <target-or-file>...])
#
# Register Guest image <name> on <target> for zvisor_bind_vm(). ELF and BIN
# describe the same image and are checked against each other; an ELF-only image
# is converted to BIN, a BIN-only image is a raw binary entered ENTRY_OFFSET
# bytes (default 0) into boot RAM. DEPENDS names the targets or files that
# produce the image. The bytes go to SECTION, default .rodata.zvisor_image.<name>.
function(zvisor_add_image)
  cmake_parse_arguments(PARSE_ARGV 0 arg ""
    "TARGET;NAME;ELF;BIN;ENTRY_OFFSET;ALIGNMENT;SECTION" "DEPENDS"
  )
  _zvisor_check_arguments(zvisor_add_image TARGET NAME)
  _zvisor_check_target(zvisor_add_image "${arg_TARGET}")
  if(NOT arg_NAME MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
    message(FATAL_ERROR "zvisor_add_image NAME must be a valid C identifier: ${arg_NAME}")
  endif()
  get_property(owner GLOBAL PROPERTY ZVISOR_IMAGE_OWNER_${arg_NAME})
  if(NOT "${owner}" STREQUAL "")
    message(FATAL_ERROR "zvisor_add_image: image '${arg_NAME}' already exists on ${owner}")
  endif()
  if("${arg_ELF}${arg_BIN}" STREQUAL "")
    message(FATAL_ERROR "zvisor_add_image requires ELF or BIN")
  endif()
  if(NOT "${arg_ENTRY_OFFSET}" STREQUAL "")
    if(NOT "${arg_ELF}" STREQUAL "")
      message(FATAL_ERROR "zvisor_add_image: ENTRY_OFFSET requires a BIN-only image")
    endif()
    _zvisor_check_uint64(zvisor_add_image "${arg_ENTRY_OFFSET}")
  endif()
  _zvisor_image_alignment(alignment "${arg_ALIGNMENT}")
  if("${arg_SECTION}" STREQUAL "")
    set(arg_SECTION ".rodata.zvisor_image.${arg_NAME}")
  elseif(NOT arg_SECTION MATCHES "^[A-Za-z0-9_.-]+$")
    message(FATAL_ERROR "zvisor_add_image: invalid SECTION '${arg_SECTION}'")
  endif()

  set(file_deps)
  set(target_deps)
  foreach(dep IN LISTS arg_DEPENDS)
    if(TARGET "${dep}")
      list(APPEND target_deps "${dep}")
    else()
      cmake_path(ABSOLUTE_PATH dep BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
      list(APPEND file_deps "${dep}")
    endif()
  endforeach()
  if(NOT "${arg_ELF}" STREQUAL "")
    cmake_path(ABSOLUTE_PATH arg_ELF BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
  endif()
  if(NOT "${arg_BIN}" STREQUAL "")
    cmake_path(ABSOLUTE_PATH arg_BIN BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
  else()
    set(image_dir "${ZEPHYR_BINARY_DIR}/zvisor/images/${arg_TARGET}")
    set(arg_BIN "${image_dir}/${arg_NAME}.bin")
    file(MAKE_DIRECTORY "${image_dir}")
    if(TARGET bintools)
      get_property(formats TARGET bintools PROPERTY elfconvert_formats)
    endif()
    if("binary" IN_LIST formats)
      # Convert like the Zephyr kernel binary, without its gap fill.
      set(command
        $<TARGET_PROPERTY:bintools,elfconvert_command>
        $<TARGET_PROPERTY:bintools,elfconvert_flag>
        $<TARGET_PROPERTY:bintools,elfconvert_flag_outtarget>binary
        $<TARGET_PROPERTY:bintools,elfconvert_flag_infile>${arg_ELF}
        $<TARGET_PROPERTY:bintools,elfconvert_flag_outfile>${arg_BIN}
        $<TARGET_PROPERTY:bintools,elfconvert_flag_final>
      )
    elseif(EXISTS "${CMAKE_OBJCOPY}")
      set(command "${CMAKE_OBJCOPY}" -O binary "${arg_ELF}" "${arg_BIN}")
    else()
      message(FATAL_ERROR
        "zvisor_add_image: ELF-only image '${arg_NAME}' needs a toolchain that converts "
        "ELF to binary"
      )
    endif()
    add_custom_command(OUTPUT "${arg_BIN}"
      COMMAND ${command}
      DEPENDS "${arg_ELF}" ${file_deps} ${target_deps}
      COMMENT "Converting ZVisor Guest image ${arg_NAME} to binary"
      COMMAND_EXPAND_LISTS VERBATIM
    )
  endif()

  # Bring the image up to date in the directory that declares its producers.
  set(inputs "${arg_TARGET}_zvisor_image_${arg_NAME}")
  add_custom_target("${inputs}" DEPENDS "${arg_BIN}" ${arg_ELF} ${file_deps})
  if(NOT "${target_deps}" STREQUAL "")
    add_dependencies("${inputs}" ${target_deps})
  endif()
  set_property(GLOBAL PROPERTY ZVISOR_IMAGE_OWNER_${arg_NAME} "${arg_TARGET}")
  set_property(TARGET "${arg_TARGET}" APPEND PROPERTY ZVISOR_IMAGES "${arg_NAME}")
  set_target_properties("${arg_TARGET}" PROPERTIES
    ZVISOR_IMAGE_${arg_NAME}_ELF "${arg_ELF}"
    ZVISOR_IMAGE_${arg_NAME}_BIN "${arg_BIN}"
    ZVISOR_IMAGE_${arg_NAME}_ENTRY_OFFSET "${arg_ENTRY_OFFSET}"
    ZVISOR_IMAGE_${arg_NAME}_ALIGNMENT "${alignment}"
    ZVISOR_IMAGE_${arg_NAME}_SECTION "${arg_SECTION}"
  )
endfunction()

function(_zvisor_defer_finalize)
  get_property(scheduled GLOBAL PROPERTY ZVISOR_FINALIZE_SCHEDULED)
  if(NOT scheduled)
    set_property(GLOBAL PROPERTY ZVISOR_FINALIZE_SCHEDULED TRUE)
    # Application subdirectories may still add bindings until the top level ends.
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _zvisor_finalize_vm_images)
  endif()
endfunction()

# Usage:
#   zvisor_bind_vm(TARGET <target> VM_IDS <id>... IMAGE <name>
#                  [BOOT_ARGS <arg>...] [GUEST_EDT <edt.pickle>]
#                  [GUEST_MANIFEST_DIR <dir>] [GUEST_ZEPHYR_BASE <dir>])
#
# Boot VMs <id>... from image <name> registered on <target>. Up to four
# BOOT_ARGS (default 0) are passed to each VM. With GUEST_EDT, the build checks
# the compiled Guest devicetree against the guest.json and guest.dts that
# zvisor_export_guest() wrote to GUEST_MANIFEST_DIR, by default
# ${ZEPHYR_BINARY_DIR}/zvisor/guests/vm<id>, using GUEST_ZEPHYR_BASE (default
# ${ZEPHYR_BASE}).
function(zvisor_bind_vm)
  cmake_parse_arguments(PARSE_ARGV 0 arg ""
    "TARGET;IMAGE;GUEST_EDT;GUEST_MANIFEST_DIR;GUEST_ZEPHYR_BASE" "VM_IDS;BOOT_ARGS"
  )
  _zvisor_check_arguments(zvisor_bind_vm TARGET IMAGE VM_IDS)
  _zvisor_check_target(zvisor_bind_vm "${arg_TARGET}")
  get_property(images TARGET "${arg_TARGET}" PROPERTY ZVISOR_IMAGES)
  if(NOT arg_IMAGE IN_LIST images)
    message(FATAL_ERROR "zvisor_bind_vm: unknown image '${arg_IMAGE}' on ${arg_TARGET}")
  endif()
  list(LENGTH arg_BOOT_ARGS count)
  if(count GREATER 4)
    message(FATAL_ERROR "zvisor_bind_vm: BOOT_ARGS accepts up to four uint64 values")
  endif()
  foreach(value IN LISTS arg_BOOT_ARGS)
    _zvisor_check_uint64(zvisor_bind_vm "${value}")
  endforeach()
  if(NOT "${arg_GUEST_EDT}" STREQUAL "")
    cmake_path(ABSOLUTE_PATH arg_GUEST_EDT BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" NORMALIZE)
    if("${arg_GUEST_ZEPHYR_BASE}" STREQUAL "")
      set(arg_GUEST_ZEPHYR_BASE "${ZEPHYR_BASE}")
    else()
      cmake_path(ABSOLUTE_PATH arg_GUEST_ZEPHYR_BASE NORMALIZE)
    endif()
  elseif(NOT "${arg_GUEST_MANIFEST_DIR}" STREQUAL "")
    message(FATAL_ERROR "zvisor_bind_vm: GUEST_MANIFEST_DIR requires GUEST_EDT")
  elseif(NOT "${arg_GUEST_ZEPHYR_BASE}" STREQUAL "")
    message(FATAL_ERROR "zvisor_bind_vm: GUEST_ZEPHYR_BASE requires GUEST_EDT")
  endif()
  _zvisor_vm_ids(ids ${arg_VM_IDS})

  get_property(bound GLOBAL PROPERTY ZVISOR_BOUND_VMS)
  foreach(id IN LISTS ids)
    if(id IN_LIST bound)
      get_property(owner GLOBAL PROPERTY ZVISOR_VM_${id}_TARGET)
      message(FATAL_ERROR "zvisor_bind_vm: VM ${id} is already bound on ${owner}")
    endif()
    set(manifest_dir "${arg_GUEST_MANIFEST_DIR}")
    if(NOT "${arg_GUEST_EDT}" STREQUAL "" AND "${manifest_dir}" STREQUAL "")
      set(manifest_dir "${ZEPHYR_BINARY_DIR}/zvisor/guests/vm${id}")
    elseif(NOT "${manifest_dir}" STREQUAL "")
      cmake_path(ABSOLUTE_PATH manifest_dir BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" NORMALIZE)
    endif()
    set_property(GLOBAL PROPERTY ZVISOR_VM_${id}_TARGET "${arg_TARGET}")
    set_property(GLOBAL PROPERTY ZVISOR_VM_${id}_BOOT_ARGS "${arg_BOOT_ARGS}")
    set_property(GLOBAL PROPERTY ZVISOR_VM_${id}_GUEST_EDT "${arg_GUEST_EDT}")
    set_property(GLOBAL PROPERTY ZVISOR_VM_${id}_MANIFEST_DIR "${manifest_dir}")
    set_property(GLOBAL PROPERTY ZVISOR_VM_${id}_GUEST_ZEPHYR_BASE "${arg_GUEST_ZEPHYR_BASE}")
    set_property(TARGET "${arg_TARGET}" APPEND PROPERTY ZVISOR_IMAGE_${arg_IMAGE}_VMS "${id}")
  endforeach()
  set_property(GLOBAL APPEND PROPERTY ZVISOR_BOUND_VMS ${ids})
  get_property(targets GLOBAL PROPERTY ZVISOR_BOUND_TARGETS)
  if(NOT arg_TARGET IN_LIST targets)
    set_property(GLOBAL APPEND PROPERTY ZVISOR_BOUND_TARGETS "${arg_TARGET}")
  endif()
  _zvisor_defer_finalize()
endfunction()

# Usage:
#   zvisor_bind_sysbuild_guests(TARGET <target>)
#
# Bind every Guest that the Sysbuild sysbuild.cmake added with
# zvisor_sysbuild_add_guest(). Each VM of a Guest gets its exported Guest view,
# and the build checks the compiled Guest devicetree against each view and the
# Guest ELF against each VM's memory before embedding the Guest image once.
function(zvisor_bind_sysbuild_guests)
  cmake_parse_arguments(PARSE_ARGV 0 arg "" "TARGET" "")
  _zvisor_check_arguments(zvisor_bind_sysbuild_guests TARGET)
  _zvisor_check_target(zvisor_bind_sysbuild_guests "${arg_TARGET}")
  if(NOT SYSBUILD)
    message(FATAL_ERROR "zvisor_bind_sysbuild_guests requires a Sysbuild build")
  endif()
  zephyr_get(ZVISOR_SYSBUILD_GUESTS SYSBUILD LOCAL)
  foreach(guest IN LISTS ZVISOR_SYSBUILD_GUESTS)
    string(REPLACE "|" ";" fields "${guest}")
    list(LENGTH fields count)
    if(NOT count EQUAL 5)
      message(FATAL_ERROR "Malformed ZVisor Sysbuild Guest record '${guest}'")
    endif()
    list(GET fields 0 app)
    list(GET fields 1 board)
    list(GET fields 2 csv_ids)
    list(GET fields 3 guest_dir)
    list(GET fields 4 alignment)
    string(REPLACE "," ";" ids "${csv_ids}")
    string(MAKE_C_IDENTIFIER "${app}" image)
    zvisor_add_image(TARGET "${arg_TARGET}" NAME "${image}" ALIGNMENT "${alignment}"
      ELF "${guest_dir}/zvisor_payload.elf"
      BIN "${guest_dir}/zvisor_payload.bin"
    )
    # The Guest was configured from the first VM's export; the others must match it.
    list(GET ids 0 primary)
    set(shared ${ids})
    list(REMOVE_AT shared 0)
    foreach(id IN LISTS ids)
      set(dir "${ZEPHYR_BINARY_DIR}/zvisor/guests/vm${id}")
      set(options)
      if("${id}" STREQUAL "${primary}" AND NOT "${shared}" STREQUAL "")
        set(options SHARED_VM_IDS ${shared})
      endif()
      zvisor_export_guest(VM_ID "${id}" BOARD "${board}" OUTPUT_DIR "${dir}" ${options})
      zvisor_bind_vm(TARGET "${arg_TARGET}" VM_IDS "${id}" IMAGE "${image}"
        GUEST_EDT "${guest_dir}/edt.pickle" GUEST_MANIFEST_DIR "${dir}"
      )
    endforeach()
  endforeach()
  # An enabled VM without a Guest fails here, also when no Guest is registered.
  _zvisor_defer_finalize()
endfunction()

function(_zvisor_finalize_vm_images)
  _zvisor_resources(resources)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${resources}")
  file(READ "${resources}" topology)
  string(JSON count LENGTH "${topology}" vms)
  set(enabled)
  if(count GREATER 0)
    math(EXPR last "${count} - 1")
    foreach(index RANGE ${last})
      string(JSON id GET "${topology}" vms ${index} id)
      list(APPEND enabled "${id}")
    endforeach()
  endif()
  get_property(bound GLOBAL PROPERTY ZVISOR_BOUND_VMS)
  foreach(id IN LISTS enabled)
    if(NOT id IN_LIST bound)
      message(FATAL_ERROR "Enabled ZVisor VM ${id} has no Guest image; bind one with "
                          "zvisor_bind_vm() or zvisor_sysbuild_add_guest()")
    endif()
  endforeach()
  foreach(id IN LISTS bound)
    if(NOT id IN_LIST enabled)
      message(FATAL_ERROR "ZVisor VM ${id} has an image binding but is not enabled in ${resources}")
    endif()
  endforeach()

  get_property(targets GLOBAL PROPERTY ZVISOR_BOUND_TARGETS)
  foreach(target IN LISTS targets)
    _zvisor_embed_vm_images("${target}" "${resources}")
  endforeach()
endfunction()

function(_zvisor_embed_vm_images target resources)
  set(dir "${ZEPHYR_BINARY_DIR}/zvisor/images/${target}")
  set(scripts "${ZEPHYR_BASE}/scripts/zvisor")
  set(generator "${scripts}/image/gen_image_entry.py")
  set(checker "${scripts}/dts/check_guest.py")
  file(GLOB arch_scripts CONFIGURE_DEPENDS "${scripts}/dts/arch/*.py")
  set(entries)
  set(inputs)
  get_property(images TARGET "${target}" PROPERTY ZVISOR_IMAGES)
  foreach(image IN LISTS images)
    get_property(ids TARGET "${target}" PROPERTY ZVISOR_IMAGE_${image}_VMS)
    if("${ids}" STREQUAL "")
      continue()
    endif()
    foreach(key ELF BIN ENTRY_OFFSET ALIGNMENT SECTION)
      string(TOLOWER "${key}" var)
      get_property(${var} TARGET "${target}" PROPERTY ZVISOR_IMAGE_${image}_${key})
    endforeach()
    list(APPEND inputs "${target}_zvisor_image_${image}")

    set(symbols "zvisor_image_${image}")
    foreach(id IN LISTS ids)
      list(APPEND symbols "zvisor_vm${id}_payload")
      set(image_args --bin "${bin}")
      if(NOT "${elf}" STREQUAL "")
        list(APPEND image_args --elf "${elf}")
      elseif(NOT "${entry_offset}" STREQUAL "")
        list(APPEND image_args --entry-offset "${entry_offset}")
      endif()
      get_property(boot_args GLOBAL PROPERTY ZVISOR_VM_${id}_BOOT_ARGS)
      if(NOT "${boot_args}" STREQUAL "")
        list(APPEND image_args --boot-args ${boot_args})
      endif()

      set(check)
      set(check_deps)
      get_property(edt GLOBAL PROPERTY ZVISOR_VM_${id}_GUEST_EDT)
      if(NOT "${edt}" STREQUAL "")
        get_property(manifest_dir GLOBAL PROPERTY ZVISOR_VM_${id}_MANIFEST_DIR)
        get_property(guest_zephyr_base GLOBAL PROPERTY ZVISOR_VM_${id}_GUEST_ZEPHYR_BASE)
        set(check COMMAND "${PYTHON_EXECUTABLE}" "${checker}" --zephyr-base "${guest_zephyr_base}"
                  --edt-pickle "${edt}" --manifest "${manifest_dir}/guest.json"
        )
        set(check_deps "${checker}" "${edt}" "${manifest_dir}/guest.json"
                       "${manifest_dir}/guest.dts"
        )
      endif()

      set(entry "${dir}/vm${id}_entry.S")
      add_custom_command(OUTPUT "${entry}"
        ${check}
        COMMAND "${PYTHON_EXECUTABLE}" "${generator}" --zvisor "${resources}" --vm-id "${id}"
                ${image_args} --output "${entry}"
        DEPENDS "${resources}" "${bin}" ${elf} ${check_deps} "${generator}"
                "${scripts}/dts/extract.py" "${scripts}/dts/validate.py"
                "${scripts}/dts/zvisorlib.py" ${arch_scripts}
        COMMENT "Checking ZVisor VM ${id} image ${image}"
        VERBATIM
      )
      list(APPEND entries "${entry}")
    endforeach()
    # One translation unit holds the bytes and every VM label for them.
    zvisor_embed_image(TARGET "${target}" BIN "${bin}" SYMBOLS ${symbols}
      ALIGNMENT "${alignment}" SECTION "${section}"
    )
  endforeach()

  # The entry rules live in this directory, which may differ from the target's.
  add_custom_target("${target}_zvisor_vm_entries" DEPENDS ${entries})
  add_dependencies("${target}_zvisor_vm_entries" ${inputs})
  add_dependencies("${target}" "${target}_zvisor_vm_entries")
  target_sources("${target}" PRIVATE ${entries})
endfunction()
