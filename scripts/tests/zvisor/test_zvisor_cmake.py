# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import json
import re
import shutil
import subprocess
import sys
import textwrap
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(REPO / "scripts/dts/python-devicetree/src"))
sys.path.insert(0, str(REPO / "scripts/zvisor/dts"))

import test_zvisorlib  # noqa: E402 -- Reuse Host/VM devicetree builders.
import zvisorlib  # noqa: E402
from test_gen_image_entry import (  # noqa: E402 -- Share the Guest image fixtures.
    CODE,
    GPA,
    IMAGE,
    symbols,
    write_elf,
    write_resources,
    write_sectioned_elf,
)

HOST_PROLOGUE = """
cmake_minimum_required(VERSION 3.20.0)
project(zvisor_host NONE)
set(ZEPHYR_BASE "{repo}")
set(ZEPHYR_BINARY_DIR "${{CMAKE_BINARY_DIR}}/zephyr")
set(Python3_EXECUTABLE "{python}")
list(APPEND CMAKE_MODULE_PATH "${{ZEPHYR_BASE}}/cmake/modules")
include(python)
include(extensions)
include(basic_settings)
include(zvisor)
add_custom_target(app)
"""

# The real Sysbuild functions, up to the point where Sysbuild configures images.
SYSBUILD_PROLOGUE = """
cmake_minimum_required(VERSION 3.28)
project(zvisor_sysbuild NONE)
set(ZEPHYR_BASE "{repo}")
list(APPEND CMAKE_MODULE_PATH "${{ZEPHYR_BASE}}/cmake/modules"
     "${{ZEPHYR_BASE}}/share/sysbuild/cmake/modules")
include(extensions)
include(sysbuild_extensions)
set(APP_DIR "{app}")
set(BOARD qemu_cortex_a53)
set(DEFAULT_IMAGE host)
set(SYSBUILD_CURRENT_SOURCE_DIR "${{CMAKE_CURRENT_SOURCE_DIR}}")
ExternalZephyrProject_Add(APPLICATION host SOURCE_DIR "${{APP_DIR}}" APP_TYPE MAIN)
include(zvisor_sysbuild)
"""

GUEST_SOURCE = (REPO / "samples/hello_world").as_posix()


@pytest.fixture(scope="module")
def topology(tmp_path_factory):
    """VMs 0, 1 and 7 with 8 KiB of boot RAM and a shared read-only page at 0x50000000."""
    return write_resources(tmp_path_factory.mktemp("topology"), ids=(0, 1, 7))


@pytest.fixture(scope="module")
def guest_topology(tmp_path_factory):
    """VMs 0 and 7 that expose identical Zephyr Guest hardware on different Host CPUs."""
    directory = tmp_path_factory.mktemp("guest-topology")

    def _guest_vm(vm_id, pcpu):
        return test_zvisorlib._vm(
            vm_id,
            vcpus=f"<&vm{vm_id}_cpu0 &cpu{pcpu}>",
            memory=f"<&vm{vm_id}_ram &ram{vm_id}>",
            virtual=f"<&vm{vm_id}_gic &vm{vm_id}_timer>",
            cpus=[test_zvisorlib._cpu(f"vm{vm_id}_cpu0", 0, freq=62500000, reserved=True)],
            ram=[test_zvisorlib._ram(f"vm{vm_id}_ram", 0x40000000, 0x200000)],
            nodes=[
                test_zvisorlib._gic(f"vm{vm_id}_gic", status="reserved"),
                test_zvisorlib._timer(f"vm{vm_id}_timer", f"vm{vm_id}_gic", "reserved"),
            ],
            chosen=f"chosen {{ zephyr,sram = &vm{vm_id}_ram; }};",
        )

    source = test_zvisorlib._host_dts(
        cpus=[test_zvisorlib._cpu(f"cpu{i}", i) for i in range(3)],
        memories=[
            test_zvisorlib._rsvd("ram0", 0x48000000, 0x200000),
            test_zvisorlib._rsvd("ram7", 0x48200000, 0x200000),
        ],
        host_nodes=[test_zvisorlib._gic(), test_zvisorlib._timer()],
        vms=[_guest_vm(0, 1), _guest_vm(7, 2)],
    )
    resources = test_zvisorlib.resolve_pt(directory, source)
    path = directory / "zvisor.json"
    zvisorlib.write_zvisor(resources, path)
    return path


def run(*command):
    return subprocess.run(
        [str(item) for item in command], capture_output=True, text=True, check=False
    )


def configure(source, build, *args, ok=True):
    result = run("cmake", "-GNinja", "-S", source, "-B", build, *args)
    assert (result.returncode == 0) == ok, result.stdout + result.stderr
    return result


def build_target(build, target, ok=True):
    result = run("cmake", "--build", build, "--target", target)
    assert (result.returncode == 0) == ok, result.stdout + result.stderr
    return result


def messages(result):
    # CMake wraps long messages; compare them with single spaces.
    return " ".join((result.stdout + result.stderr).split())


def write_project(directory, prologue, body, **fields):
    directory.mkdir(parents=True, exist_ok=True)
    text = prologue.format(repo=REPO.as_posix(), python=Path(sys.executable).as_posix(), **fields)
    (directory / "CMakeLists.txt").write_text(text + textwrap.dedent(body), encoding="utf-8")
    return directory


def host_project(tmp_path, body, resources=None):
    source = write_project(tmp_path / "host", HOST_PROLOGUE, body)
    build = tmp_path / "host-build"
    if resources is not None:
        (build / "zephyr/zvisor").mkdir(parents=True)
        shutil.copyfile(resources, build / "zephyr/zvisor/zvisor.json")
    return source, build


def sysbuild_project(tmp_path, body):
    app = tmp_path / "app"
    app.mkdir(exist_ok=True)
    (app / "guest_extra.conf").write_text("CONFIG_PRINTK=y\n", encoding="utf-8")
    (app / "guest_extra.overlay").write_text("/ { };\n", encoding="utf-8")
    source = write_project(tmp_path / "sysbuild", SYSBUILD_PROLOGUE, body, app=app.as_posix())
    return app, source, tmp_path / "sysbuild-build"


def cache(build):
    entries = {}
    for line in (build / "CMakeCache.txt").read_text(encoding="utf-8").splitlines():
        match = re.match(r"([^#/][^:]*):[A-Z]+=(.*)", line)
        if match:
            entries[match[1]] = match[2]
    return entries


def test_bound_images_share_one_translation_unit(tmp_path, topology):
    elf, shared, raw = tmp_path / "guest.elf", tmp_path / "guest.bin", tmp_path / "raw.bin"
    write_elf(elf)
    shared.write_bytes(IMAGE)
    raw.write_bytes(CODE)
    source, build = host_project(
        tmp_path,
        f"""
        zvisor_add_image(TARGET app NAME shared ELF "{elf}" BIN "{shared}")
        zvisor_add_image(TARGET app NAME raw BIN "{raw}" ENTRY_OFFSET 0x4 ALIGNMENT 4096
          SECTION .rodata.raw_guest)
        zvisor_add_image(TARGET app NAME unused BIN "{raw}")
        zvisor_bind_vm(TARGET app VM_IDS 7 0x0 IMAGE shared)
        zvisor_bind_vm(TARGET app VM_IDS 1 IMAGE raw BOOT_ARGS 1 0x2 3 18446744073709551615)
        """,
        topology,
    )
    configure(source, build)
    images = build / "zephyr/zvisor/images/app"
    assert sorted(path.name for path in images.iterdir()) == [
        "zvisor_image_raw.S",
        "zvisor_image_shared.S",
    ]

    # One .incbin carries the bytes; every bound VM labels them in the same unit.
    text = (images / "zvisor_image_shared.S").read_text(encoding="utf-8")
    assert '.section .rodata.zvisor_image.shared, "a"\n.balign 8\n' in text
    assert text.count(".incbin") == 1 and f'.incbin "{shared.as_posix()}"' in text
    assert ".set" not in text
    before, after = text.split(".incbin")
    for label in ("zvisor_image_shared", "zvisor_vm7_payload", "zvisor_vm0_payload"):
        assert f".global {label}_start\n" in before and f"\n{label}_start:\n" in before
        assert f".global {label}_end\n" in after and f"\n{label}_end:\n" in after
    raw_text = (images / "zvisor_image_raw.S").read_text(encoding="utf-8")
    assert '.section .rodata.raw_guest, "a"\n.balign 4096\n' in raw_text
    assert "\nzvisor_vm1_payload_start:\n" in raw_text and "zvisor_vm0" not in raw_text

    build_target(build, "app")
    for vm in (0, 7):
        prefix = f"zvisor_vm{vm}_payload"
        assert symbols(images / f"vm{vm}_entry.S") == {
            f"{prefix}_entry_gpa": GPA + 4,
            **{f"{prefix}_boot_arg{index}": 0 for index in range(4)},
        }
    assert symbols(images / "vm1_entry.S") == {
        "zvisor_vm1_payload_entry_gpa": GPA + 4,
        "zvisor_vm1_payload_boot_arg0": 1,
        "zvisor_vm1_payload_boot_arg1": 2,
        "zvisor_vm1_payload_boot_arg2": 3,
        "zvisor_vm1_payload_boot_arg3": 2**64 - 1,
    }


def test_build_rejects_image_that_breaks_vm_contract(tmp_path, topology):
    raw = tmp_path / "raw.bin"
    raw.write_bytes(CODE)
    source, build = host_project(
        tmp_path,
        f"""
        zvisor_add_image(TARGET app NAME raw BIN "{raw}" ENTRY_OFFSET 6)
        zvisor_bind_vm(TARGET app VM_IDS 0 1 7 IMAGE raw)
        """,
        topology,
    )
    configure(source, build)
    result = build_target(build, "app", ok=False)
    assert "entry GPA 0x40000006 is not 4-byte aligned" in messages(result)


def test_direct_contract_embeds_without_vm_checks(tmp_path, topology):
    raw = tmp_path / "raw.bin"
    raw.write_bytes(CODE)
    # No VM binding: the enabled VMs keep their own payload symbols.
    source, build = host_project(
        tmp_path,
        f'zvisor_embed_image(TARGET app BIN "{raw}" SYMBOLS direct_guest ALIGNMENT 16)\n',
        topology,
    )
    configure(source, build)
    text = (build / "zephyr/zvisor/images/app/direct_guest.S").read_text(encoding="utf-8")
    assert '.section .rodata.direct_guest, "a"\n.balign 16\n' in text
    assert "\ndirect_guest_start:\n" in text and "\ndirect_guest_end:\n" in text


@pytest.mark.parametrize(
    ("body", "error"),
    [
        ("zvisor_bind_vm(TARGET app VM_IDS 0 IMAGE missing)", "unknown image 'missing' on app"),
        ("zvisor_bind_vm(TARGET nowhere VM_IDS 0 IMAGE guest)", "unknown target 'nowhere'"),
        ("zvisor_bind_vm(TARGET app IMAGE guest)", "zvisor_bind_vm requires VM_IDS"),
        ("zvisor_bind_vm(TARGET app VM_IDS IMAGE guest)", "missing values: VM_IDS"),
        ("zvisor_bind_vm(TARGET app VM_IDS 0 0x0 IMAGE guest)", "VM ID 0 is listed more than once"),
        ("zvisor_bind_vm(TARGET app VM_IDS 07 IMAGE guest)", "Invalid VM ID '07'"),
        ("zvisor_bind_vm(TARGET app VM_IDS 0x100000000 IMAGE guest)", "Invalid VM ID"),
        ("zvisor_bind_vm(TARGET app VM_IDS 4294967296 IMAGE guest)", "does not fit"),
        (
            "zvisor_bind_vm(TARGET app VM_IDS 0 1 IMAGE guest)\n"
            "zvisor_bind_vm(TARGET app VM_IDS 7 1 IMAGE guest)",
            "VM 1 is already bound on app",
        ),
        (
            "zvisor_bind_vm(TARGET app VM_IDS 0 1 IMAGE guest)",
            "Enabled ZVisor VM 7 has no Guest image",
        ),
        (
            "zvisor_bind_vm(TARGET app VM_IDS 0 1 7 3 IMAGE guest)",
            "ZVisor VM 3 has an image binding but is not enabled",
        ),
        (
            "zvisor_bind_vm(TARGET app VM_IDS 0 1 7 IMAGE guest BOOT_ARGS 1 2 3 4 5)",
            "BOOT_ARGS accepts up to four uint64 values",
        ),
        (
            "zvisor_bind_vm(TARGET app VM_IDS 0 1 7 IMAGE guest BOOT_ARGS 18446744073709551616)",
            "'18446744073709551616' is not a uint64 value",
        ),
        (
            "zvisor_bind_vm(TARGET app VM_IDS 0 1 7 IMAGE guest BOOT_ARGS 0x10000000000000000)",
            "is not a uint64 value",
        ),
        (
            "zvisor_bind_vm(TARGET app VM_IDS 0 1 7 IMAGE guest GUEST_MANIFEST_DIR guests)",
            "GUEST_MANIFEST_DIR requires GUEST_EDT",
        ),
        (
            "zvisor_bind_vm(TARGET app VM_IDS 0 1 7 IMAGE guest GUEST_ZEPHYR_BASE ${ZEPHYR_BASE})",
            "GUEST_ZEPHYR_BASE requires GUEST_EDT",
        ),
        (
            "add_custom_target(other)\nzvisor_add_image(TARGET other NAME guest BIN raw.bin)",
            "image 'guest' already exists on app",
        ),
        (
            "zvisor_embed_image(TARGET app BIN raw.bin SYMBOLS zvisor_vm1_payload)\n"
            "zvisor_bind_vm(TARGET app VM_IDS 0 1 7 IMAGE guest)",
            "zvisor_vm1_payload is already embedded in app",
        ),
        ("zvisor_add_image(TARGET app NAME guest BIN raw.bin)", "image 'guest' already exists"),
        ("zvisor_add_image(TARGET app NAME bad-name BIN raw.bin)", "valid C identifier"),
        ("zvisor_add_image(TARGET app NAME raw)", "requires ELF or BIN"),
        (
            "zvisor_add_image(TARGET app NAME raw ELF raw.elf ENTRY_OFFSET 0)",
            "ENTRY_OFFSET requires a BIN-only image",
        ),
        (
            "zvisor_add_image(TARGET app NAME raw BIN raw.bin ENTRY_OFFSET -4)",
            "'-4' is not a uint64 value",
        ),
        ("zvisor_add_image(TARGET app NAME raw BIN raw.bin ALIGNMENT 12)", "power of two"),
        ("zvisor_add_image(TARGET app NAME raw BIN raw.bin ALIGNMENT 0)", "positive integer"),
        ('zvisor_add_image(TARGET app NAME raw BIN raw.bin SECTION "a b")', "invalid SECTION"),
        (
            "set(CMAKE_OBJCOPY ${CMAKE_BINARY_DIR}/no-objcopy)\n"
            "zvisor_add_image(TARGET app NAME elf_only ELF raw.elf)",
            "needs a toolchain that converts ELF to binary",
        ),
        ("zvisor_export_guest(VM_ID 3 OUTPUT_DIR vm3)", "VM 3 does not exist"),
        (
            "zvisor_export_guest(VM_ID 0 OUTPUT_DIR vm0 ZEPHYR_BASE ${ZEPHYR_BASE})",
            "ZEPHYR_BASE requires BOARD",
        ),
    ],
)
def test_rejects_invalid_images_and_bindings(tmp_path, topology, body, error):
    elf, binary = tmp_path / "guest.elf", tmp_path / "guest.bin"
    write_elf(elf)
    binary.write_bytes(IMAGE)
    source, build = host_project(
        tmp_path,
        f'zvisor_add_image(TARGET app NAME guest ELF "{elf}" BIN "{binary}")\n{body}\n',
        topology,
    )
    assert error in messages(configure(source, build, ok=False))


def test_bindings_require_vm_resources(tmp_path):
    binary = tmp_path / "guest.bin"
    binary.write_bytes(CODE)
    source, build = host_project(
        tmp_path,
        f"""
        zvisor_add_image(TARGET app NAME guest BIN "{binary}")
        zvisor_bind_vm(TARGET app VM_IDS 0 IMAGE guest)
        """,
    )
    assert "enable CONFIG_ZVISOR" in messages(configure(source, build, ok=False))


@pytest.fixture(scope="module")
def objcopy():
    for name in ("objcopy", "llvm-objcopy", "gobjcopy", "aarch64-zephyr-elf-objcopy"):
        if path := shutil.which(name):
            return Path(path).as_posix()
    # Use the Zephyr SDK that twister would select; CMake prints the result on stderr.
    result = run("cmake", "-DFORMAT=json", "-P", REPO / "cmake/verify-toolchain.cmake")
    try:
        sdk = Path(json.loads(result.stderr)["ZEPHYR_SDK_INSTALL_DIR"])
    except (KeyError, TypeError, ValueError):
        sdk = None
    if result.returncode == 0 and sdk is not None:
        for directory in ("gnu/aarch64-zephyr-elf/bin", "aarch64-zephyr-elf/bin"):
            tool = sdk / directory / "aarch64-zephyr-elf-objcopy"
            if tool.is_file():
                return tool.as_posix()
    pytest.skip("no objcopy converts ELF to binary")


@pytest.mark.parametrize("bintools", [True, False])
def test_elf_only_image_is_converted_and_checked(tmp_path, topology, objcopy, bintools):
    elf = tmp_path / "guest.elf"
    write_sectioned_elf(elf)
    toolchain = (
        "add_custom_target(bintools)\n"
        "include(${ZEPHYR_BASE}/cmake/bintools/gnu/target_bintools.cmake)\n"
        if bintools
        else ""
    )
    source, build = host_project(
        tmp_path,
        f"""
        set(CMAKE_OBJCOPY "{objcopy}")
        {toolchain}
        zvisor_add_image(TARGET app NAME guest ELF "{elf}")
        zvisor_bind_vm(TARGET app VM_IDS 0 1 7 IMAGE guest)
        """,
        topology,
    )
    configure(source, build)
    build_target(build, "app")
    images = build / "zephyr/zvisor/images/app"
    assert (images / "guest.bin").read_bytes() == IMAGE
    assert f'.incbin "{(images / "guest.bin").as_posix()}"' in (
        images / "zvisor_image_guest.S"
    ).read_text(encoding="utf-8")
    for vm in (0, 1, 7):
        assert symbols(images / f"vm{vm}_entry.S")[f"zvisor_vm{vm}_payload_entry_gpa"] == GPA + 4


SYSBUILD_GUEST = """
if(NOT ZVISOR_TEST_NO_GUEST)
  zvisor_sysbuild_add_guest(
    APPLICATION guest
    SOURCE_DIR "{guest}"
    BOARD zvisor_vm
    VM_IDS 0x7 0
    CONF_FILES guest_extra.conf
    OVERLAY_FILES guest_extra.overlay
    ALIGNMENT 16
  )
  # Sysbuild loads the image cache after configuring the image.
  load_cache(IMAGE guest BINARY_DIR "${{CMAKE_BINARY_DIR}}/guest")
endif()
sysbuild_cache(CREATE APPLICATION host)
get_property(images GLOBAL PROPERTY sysbuild_images)
sysbuild_images_order(order CONFIGURE IMAGES ${{images}})
message(STATUS "ORDER:${{order}}")
if(TARGET guest)
  get_target_property(config guest CONFIG)
  string(REPLACE "\\n" ";" config "${{config}}")
  message(STATUS "GUEST_CONFIG:${{config}}")
endif()
"""


def write_guest_cache(build, kernel="kernel"):
    """Write the cache entries of a configured Guest whose kernel is not named zephyr."""
    guest = build / "guest"
    (guest / "zephyr").mkdir(parents=True, exist_ok=True)
    (guest / "CMakeCache.txt").write_text(
        f"BYPRODUCT_KERNEL_ELF_NAME:FILEPATH={(guest / 'zephyr' / kernel).as_posix()}.elf\n"
        f"BYPRODUCT_KERNEL_BIN_NAME:FILEPATH={(guest / 'zephyr' / kernel).as_posix()}.bin\n",
        encoding="utf-8",
    )
    return guest


def test_sysbuild_guest_keeps_generated_files_first_across_reconfigures(tmp_path):
    app, source, build = sysbuild_project(tmp_path, SYSBUILD_GUEST.format(guest=GUEST_SOURCE))
    guest = write_guest_cache(build)
    export = build / "host/zephyr/zvisor/guests/vm7"
    generated_conf = [(export / "guest.conf").as_posix(), (app / "guest_extra.conf").as_posix()]
    user_conf = (tmp_path / "user.conf").as_posix()

    result = configure(source, build)
    entries = cache(build)
    assert entries["guest_DTS_SOURCE"] == (export / "guest.dts").as_posix()
    assert entries["guest_EXTRA_CONF_FILE"].split(";") == generated_conf
    assert entries["guest_EXTRA_DTC_OVERLAY_FILE"] == (app / "guest_extra.overlay").as_posix()
    record = f"guest|zvisor_vm|7,0|{(guest / 'zephyr').as_posix()}|16"
    assert entries["host_ZVISOR_SYSBUILD_GUESTS"] == record
    host_cache = (build / "host_sysbuild_cache.txt").read_text(encoding="utf-8")
    assert f"host_ZVISOR_SYSBUILD_GUESTS:INTERNAL={record}\n" in host_cache
    assert "ORDER:host;guest" in result.stdout
    assert "CONFIG_BUILD_OUTPUT_BIN=y" in result.stdout

    # The Guest kernel is exported dynamically at build time, after Guest and before Host.
    ninja = (build / "build.ninja").read_text(encoding="utf-8")
    assert "zvisor_export_payload.cmake" in ninja
    query = run("ninja", "-C", build, "-t", "query", "host").stdout
    assert "guest_zvisor_payload" in query
    assert "    guest\n" in run("ninja", "-C", build, "-t", "query", "guest_zvisor_payload").stdout

    # Changing CONFIG_KERNEL_BIN_NAME inside the Guest updates the exported payload at build time.
    for kernel_name, payload in (("kernel", b"old"), ("renamed", b"new")):
        write_guest_cache(build, kernel=kernel_name)
        for extension in ("elf", "bin"):
            (guest / "zephyr" / f"{kernel_name}.{extension}").write_bytes(payload)
        export_run = run(
            "cmake",
            f"-DBINARY_DIR={guest.as_posix()}",
            "-DIMAGE=guest",
            "-P",
            REPO / "cmake/modules/zvisor_export_payload.cmake",
        )
        assert export_run.returncode == 0, export_run.stdout + export_run.stderr
        for extension in ("elf", "bin"):
            assert (guest / "zephyr" / f"zvisor_payload.{extension}").read_bytes() == payload

    for args, expected in (
        ((f"-Dguest_EXTRA_CONF_FILE={user_conf}",), [*generated_conf, user_conf]),
        ((), [*generated_conf, user_conf]),
        (("-Uguest_EXTRA_CONF_FILE",), generated_conf),
        ((), generated_conf),
    ):
        configure(source, build, *args)
        assert cache(build)["guest_EXTRA_CONF_FILE"].split(";") == expected, args
        assert cache(build)["host_ZVISOR_SYSBUILD_GUESTS"] == record

    # Removing the last Guest clears the Host list and restores managed cache overrides.
    configure(source, build, "-DZVISOR_TEST_NO_GUEST=ON")
    after_remove = cache(build)
    assert after_remove["host_ZVISOR_SYSBUILD_GUESTS"] == ""
    assert "guest_DTS_SOURCE" not in after_remove
    assert "guest_EXTRA_CONF_FILE" not in after_remove
    assert "guest_EXTRA_DTC_OVERLAY_FILE" not in after_remove
    host_cache = (build / "host_sysbuild_cache.txt").read_text(encoding="utf-8")
    assert "host_ZVISOR_SYSBUILD_GUESTS:INTERNAL=\n" in host_cache


@pytest.mark.parametrize(
    ("body", "error"),
    [
        (
            "zvisor_sysbuild_add_guest(APPLICATION guest SOURCE_DIR {guest} BOARD zvisor_vm "
            "VM_IDS 0 0)",
            "VM ID 0 is listed more than once",
        ),
        (
            "zvisor_sysbuild_add_guest(APPLICATION guest SOURCE_DIR {guest} VM_IDS 0)",
            "zvisor_sysbuild_add_guest requires BOARD",
        ),
        (
            "zvisor_sysbuild_add_guest(APPLICATION a SOURCE_DIR {guest} BOARD zvisor_vm "
            "VM_IDS 0 7)\n"
            "zvisor_sysbuild_add_guest(APPLICATION b SOURCE_DIR {guest} BOARD zvisor_vm "
            "VM_IDS 7)",
            "VM 7 already has a Guest",
        ),
        ("zvisor_sysbuild_export_payload(APPLICATION missing)", "unknown image 'missing'"),
    ],
)
def test_sysbuild_rejects_invalid_guests(tmp_path, body, error):
    _, source, build = sysbuild_project(tmp_path, body.format(guest=GUEST_SOURCE) + "\n")
    assert error in messages(configure(source, build, ok=False))


def test_sysbuild_module_requires_sysbuild(tmp_path):
    source = write_project(
        tmp_path / "project",
        HOST_PROLOGUE,
        'list(APPEND CMAKE_MODULE_PATH "${ZEPHYR_BASE}/share/sysbuild/cmake/modules")\n'
        "include(zvisor_sysbuild)\n",
    )
    result = configure(source, tmp_path / "build", ok=False)
    assert "must be included from a Sysbuild sysbuild.cmake" in messages(result)


def test_sysbuild_watches_host_devicetree_inputs(tmp_path):
    app, source, build = sysbuild_project(
        tmp_path,
        """
        set(DTC_OVERLAY_FILE ignored.overlay)
        set(host_DTC_OVERLAY_FILE "first.overlay second.overlay")
        set(EXTRA_DTC_OVERLAY_FILE extra.overlay)
        zvisor_sysbuild_watch_dts(INPUTS input.dtsi)
        foreach(name first.overlay resources.dtsi)
          file(READ "${APP_DIR}/${name}" content)
          file(WRITE "${CMAKE_BINARY_DIR}/${name}.seen" "${content}")
        endforeach()
        cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _zvisor_test_record)
        function(_zvisor_test_record)
          get_property(inputs DIRECTORY PROPERTY CMAKE_CONFIGURE_DEPENDS)
          file(WRITE "${CMAKE_BINARY_DIR}/watched.txt" "${inputs}")
        endfunction()
        """,
    )
    for name in ("first.overlay", "second.overlay", "extra.overlay", "input.dtsi"):
        (app / name).write_text("before", encoding="utf-8")
    nested = app / "resources.dtsi"
    nested.write_text("before", encoding="utf-8")
    # The Host devicetree preprocessor lists its includes relative to APP_DIR.
    depfile = build / "host/zephyr/zephyr.dts.d"
    depfile.parent.mkdir(parents=True)
    depfile.write_text(f"zephyr.dts.pre: \\\n {nested.name}\n", encoding="utf-8")

    configure(source, build)
    watched = (build / "watched.txt").read_text(encoding="utf-8").split(";")
    for path in (
        *(app / name for name in ("first.overlay", "second.overlay", "extra.overlay")),
        app / "input.dtsi",
        nested,
        REPO / "scripts/zvisor/dts/gen_dts.py",
        REPO / "dts/bindings/zvisor/zephyr,zvisor-vm.yaml",
    ):
        assert path.as_posix() in watched
    assert not any(path.endswith("ignored.overlay") for path in watched)

    # A changed Host input reruns Sysbuild, which configures the Host before the Guests.
    for path in (app / "first.overlay", nested):
        path.write_text("after", encoding="utf-8")
        build_target(build, "help")
        assert (build / f"{path.name}.seen").read_text(encoding="utf-8") == "after"


def _guest_artifacts(guest_dir, guest_dts, ram_size=None):
    """Write the outputs of a Guest build configured from <guest_dts>."""
    write_elf(guest_dir / "zvisor_payload.elf", data_addr=GPA + 16)
    (guest_dir / "zvisor_payload.bin").write_bytes(IMAGE)
    source = guest_dts.read_text(encoding="utf-8")
    if ram_size is not None:
        source, count = re.subn(r"0x200000>", f"{ram_size:#x}>", source)
        assert count == 1
    built = guest_dir / "zephyr.dts"
    built.write_text(source, encoding="utf-8")
    result = run(
        sys.executable,
        REPO / "scripts/dts/gen_edt.py",
        "--dts",
        built,
        "--dtc-flags",
        "",
        "--bindings-dirs",
        REPO / "dts/bindings",
        "--dts-out",
        guest_dir / "zephyr.dts.checked",
        "--edt-pickle-out",
        guest_dir / "edt.pickle",
    )
    assert result.returncode == 0, result.stderr


def test_host_binds_sysbuild_guest_and_checks_every_vm(tmp_path, guest_topology):
    _, sysbuild_source, sysbuild_build = sysbuild_project(
        tmp_path, SYSBUILD_GUEST.format(guest=GUEST_SOURCE)
    )
    guest = write_guest_cache(sysbuild_build) / "zephyr"
    configure(sysbuild_source, sysbuild_build)

    source, build = host_project(
        tmp_path, "zvisor_bind_sysbuild_guests(TARGET app)\n", guest_topology
    )
    sysbuild_cache = sysbuild_build / "host_sysbuild_cache.txt"
    configure(source, build, "-DSYSBUILD=ON", f"-DSYSBUILD_CACHE={sysbuild_cache}")
    guests = build / "zephyr/zvisor/guests"
    for vm in (7, 0):
        assert sorted(path.name for path in (guests / f"vm{vm}").iterdir()) == [
            "guest.conf",
            "guest.dts",
            "guest.json",
        ]
    images = build / "zephyr/zvisor/images/app"
    text = (images / "zvisor_image_guest.S").read_text(encoding="utf-8")
    assert f'.incbin "{(guest / "zvisor_payload.bin").as_posix()}"' in text
    assert ".balign 16\n" in text
    for label in ("zvisor_image_guest", "zvisor_vm7_payload", "zvisor_vm0_payload"):
        assert f"\n{label}_start:\n" in text and f"\n{label}_end:\n" in text

    # The Guest was configured from the first VM's export; both VMs must accept it.
    _guest_artifacts(guest, guests / "vm7/guest.dts")
    result = build_target(build, "app")
    assert messages(result).count("Guest DTS matches the assigned VM resources") == 2
    for vm in (0, 7):
        assert symbols(images / f"vm{vm}_entry.S")[f"zvisor_vm{vm}_payload_entry_gpa"] == GPA + 4

    _guest_artifacts(guest, guests / "vm7/guest.dts", ram_size=0x100000)
    result = build_target(build, "app", ok=False)
    assert "Guest resource check failed: compiled Guest resources differ" in messages(result)
