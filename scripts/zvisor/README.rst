.. SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
.. SPDX-License-Identifier: Apache-2.0

ZVisor Devicetree Tooling
#########################

The Host devicetree is the single source of truth for ZVisor VM topology. The
tools in ``scripts/zvisor/`` validate the Host ``/zvisor`` subtree, generate
static Host VM definitions, and export standalone Guest devicetrees and
configuration fragments.

Layout and Pipeline
*******************

.. code-block:: text

   cmake/modules/zvisor.cmake          Guest export, image embedding, VM binding
   cmake/modules/zvisor_sysbuild.cmake Sysbuild Guest projects and Host bindings
   scripts/zvisor/
   ├── image/
   │   └── gen_image_entry.py          Guest ELF/BIN entry GPA and boot args
   └── dts/
       ├── arch/
       │   ├── __init__.py             Architecture backend interface and registry
       │   └── arm64.py                ARM64 GICv3, vtimer, PSCI, and Stage-2 backend
       ├── gen_defines.py              Host zvisor.json, zvisor_generated.h, zvisor_vms.inc
       ├── gen_dts.py                  Guest guest.dts, guest.json, guest.conf exporter
       ├── check_guest.py              Built Guest EDT consistency checker
       ├── zvisorlib.py                Shared resource model, bindings, and atomic I/O
       ├── extract.py                  Host EDT extraction and passthrough projection
       └── validate.py                 Architecture-neutral resource and ownership checks

The build pipeline runs in three stages:

#. Zephyr's normal devicetree pipeline preprocesses the Host board DTS and
   overlays into ``edt.pickle``.
#. When ``CONFIG_ZVISOR=y``, ``subsys/zvisor/CMakeLists.txt`` invokes
   ``gen_defines.py`` on ``edt.pickle`` and ``.config`` to emit checked
   resources (``zvisor.json``), preprocessor sizing macros
   (``zvisor_generated.h``), and declarative VM descriptors
   (``zvisor_vms.inc``).
#. ``gen_dts.py`` consumes ``zvisor.json`` and exports a self-contained Guest
   package (``guest.dts``, ``guest.json``, and ``guest.conf`` when ``--board``
   is given). ``check_guest.py`` verifies the compiled Guest EDT against the
   exported manifest, and ``gen_image_entry.py`` validates the Guest ELF/BIN
   against the VM's boot RAM.

DTS Input Rules
***************

Within the enabled ``zephyr,zvisor`` node (``#address-cells = <1>``,
``#size-cells = <0>``), each ``zephyr,zvisor-vm`` node uses a unique numeric
``reg`` as its VM identifier (``vm@<id>``). Guest hardware nodes inside the VM
reuse native Zephyr compatibles and bindings with ``status = "reserved"`` (or
``"disabled"``) so Host drivers ignore them while ``edtlib`` validates their
upstream bindings. Mapping properties on the VM node bind them:

* **vCPUs** (``zephyr,zvisor-vcpus`` / ``zephyr,zvisor-boot-cpu``): native CPU
  nodes (``reg``, ``device_type = "cpu"``, ``timebase-frequency``,
  ``status = "reserved"``) paired as ``<&guest_cpu &host_cpu>`` in
  ``zephyr,zvisor-vcpus``. Each physical CPU may be assigned to at most one
  vCPU. ``zephyr,zvisor-boot-cpu`` selects the boot vCPU ``reg`` value
  (defaults to ``0``).
* **Memory** (``zephyr,zvisor-memory``): native ``mmio-sram`` /
  ``device_type = "memory"`` nodes paired as ``<&guest_mem &host_resmem>`` in
  ``zephyr,zvisor-memory``, referencing a Host ``reserved-memory`` node outside
  Zephyr's managed SRAM. ``config/zephyr,sram`` selects private boot RAM;
  non-boot windows may be shared across VMs.
* **Virtual devices** (``zephyr,zvisor-virtual``): native Guest virtual
  devices listed in ``zephyr,zvisor-virtual`` (such as
  ``"arm,gic-v3", "arm,gic"`` with a 64 KiB distributor and 128 KiB per-vCPU
  redistributor, ``"arm,armv8-timer"``, ``"arm,psci-0.2"``, or
  ``"qemu,ivshmem-flat"``). A ``qemu,ivshmem-flat`` node appears in both
  ``zephyr,zvisor-virtual`` (trapped ``mmr`` registers and optional edge SPI
  doorbell) and ``zephyr,zvisor-memory`` (shared ``shmem`` backing window in
  Host ``reserved-memory``).
* **Passthrough devices** (``zephyr,zvisor-passthrough``): native Guest
  peripheral nodes paired with disabled Host peripherals as
  ``<&guest_dev &host_dev>`` in ``zephyr,zvisor-passthrough``. Host peripherals
  with ``dmas``, ``dma-ranges``, or ``iommus`` are rejected. Register windows
  must be page-aligned with matching sizes; interrupts must be a single level
  SPI with ``vINTID == pINTID``.
* **Guest UART**: a passthrough ``arm,pl011`` or ``ns16550`` device selected by
  ``config/zephyr,console`` and ``config/zephyr,shell-uart``.

Use symbolic node labels rather than literal phandles. Labels are global in the
Host DTS; use distinct labels per VM. Cross-VM references are rejected.

CMake and Standalone Export
***************************

Embed and bind a prebuilt Guest image explicitly:

.. code-block:: cmake

   include(${ZEPHYR_BASE}/cmake/modules/zvisor.cmake)

   zvisor_add_image(TARGET app NAME guest0
     ELF "${guest_elf}" BIN "${guest_bin}" ALIGNMENT 16)
   zvisor_bind_vm(TARGET app VM_IDS 0 IMAGE guest0)

For Zephyr Guests built together with the Host via Sysbuild:

.. code-block:: cmake

   # sysbuild.cmake
   include(${ZEPHYR_BASE}/cmake/modules/zvisor_sysbuild.cmake)
   zvisor_sysbuild_watch_dts(INPUTS "${APP_DIR}/boards/board.overlay")
   zvisor_sysbuild_add_guest(
     APPLICATION zvisor_guest
     SOURCE_DIR ${APP_DIR}/guest
     BOARD zvisor_vm
     VM_IDS 0
   )

   # Host CMakeLists.txt
   include(${ZEPHYR_BASE}/cmake/modules/zvisor.cmake)
   zvisor_bind_sysbuild_guests(TARGET app)

Export and verify a Guest package standalone from the command line:

.. code-block:: console

   python scripts/zvisor/dts/gen_dts.py \
     --zvisor build/host/zephyr/zvisor/zvisor.json --vm-id 0 \
     --board zvisor_vm --zephyr-base /path/to/guest-zephyr \
     --output-dir /path/to/guest-package --verify

Pass ``--shared-vm-id`` (or ``SHARED_VM_IDS`` in CMake) when multiple VMs share
one Guest image to verify identical Guest-visible memory maps, devices, and
boot vCPU configuration. ``gen_dts.py`` validates ``guest.dts`` with ``dtlib``
and writes output files atomically, preserving timestamps of unchanged files.
``--verify`` runs the target tree's ``gen_edt.py``, ``gen_defines.py``, and
``check_guest.py`` on a staged copy before publishing.
