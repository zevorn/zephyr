.. SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
.. SPDX-License-Identifier: Apache-2.0

.. _zvisor_hypervisor:

ZVisor Hypervisor
#################

.. contents::
   :local:
   :depth: 2

Overview
********

ZVisor is an experimental static-partitioning hypervisor for Zephyr on AArch64.
A Zephyr Host image runs at Non-secure EL2 and executes statically declared
Guest virtual machines at Non-secure EL1.

ZVisor allocates all VM resources at build time from the Host devicetree:

* **Static CPU ownership**: each Guest vCPU is pinned to one physical CPU
  declared in devicetree and backed by a dedicated Host thread.
* **Static memory partitioning**: Guest RAM and shared memory come from Host
  ``reserved-memory`` regions mapped through ARM64 Stage-2 translation tables.
* **Minimal virtual platform**: ZVisor emulates an ARM64 GICv3, the
  architectural virtual timer, a PSCI 0.2 HVC conduit, and
  ``qemu,ivshmem-flat`` shared memory devices with cross-VM doorbell
  interrupts.
* **Static device passthrough**: disabled Host MMIO peripherals without DMA may
  be assigned directly to a VM with one owned level-sensitive physical SPI
  (``vINTID == pINTID``), such as a physical ``arm,pl011`` UART.

.. note::
   ZVisor is experimental. Public symbols in :zephyr_file:`include/zephyr/zvisor/zvisor.h`
   carry ``@version 0.1.0`` and may change before stabilization.

Architecture
************

.. code-block:: text

   Host (Zephyr at EL2)
     ├── Host management / shell / application  (public <zephyr/zvisor/zvisor.h>)
     ├── ZVisor core (subsys/zvisor/)           (VM/vCPU lifecycle, vaddr, vdev, ivshmem, shell)
     └── ARM64 EL2 backend (arch/arm64/core/zvisor/)
           ├── Stage-2 MMU & EL1 context switch
           ├── Virtual GICv3, virtual timer & PSCI 0.2
           └── Owned physical SPI routing & MMIO passthrough
                 │
   Guest (EL1) ──┴── vCPUs (pinned threads), Stage-2 RAM, vGICv3, vTimer, passthrough MMIO

* **Host management CPU**: CPU0 runs Host management (system workqueue, shell,
  logging) by default. VM vCPUs start on secondary CPUs unless
  :kconfig:option:`CONFIG_ZVISOR_VCPU_ON_CPU0` is enabled explicitly.
* **VM resources**: the Host devicetree declares vCPU, memory and device assignments under
  ``/zvisor``. Before Kconfig runs, the devicetree build checks these assignments against the
  Host EDT and writes ``zephyr/zvisor/zvisor.json``. When ZVisor is enabled, ``gen_defines.py``
  generates the C definitions from this file alone. Static Stage-2 page-table storage per VM is
  sized by :kconfig:option:`CONFIG_ZVISOR_ARM64_STAGE2_MAX_TABLES`. During compilation,
  ``BUILD_ASSERT`` checks the VM assignments against the Host architecture, enabled features,
  vCPU MPIDR affinities, GICv3 layout and driver limits, CPU and IRQ bounds, memory alignment,
  SRAM range and physical address width.

Devicetree and Build Integration
********************************

Host devicetree
===============

Declare VM backing memory outside Zephyr's managed SRAM and describe each VM
under a ``zephyr,zvisor`` node:

.. code-block:: devicetree

   / {
       reserved-memory {
           #address-cells = <2>;
           #size-cells = <2>;
           ranges;

           host_vm0_ram: memory@47000000 {
               reg = <0x0 0x47000000 0x0 0x00200000>;
               no-map;
           };
       };

       zvisor {
           compatible = "zephyr,zvisor";
           #address-cells = <1>;
           #size-cells = <0>;

           vm0: vm@0 {
               compatible = "zephyr,zvisor-vm";
               reg = <0>;
               #address-cells = <2>;
               #size-cells = <2>;
               zephyr,zvisor-vcpus = <&vm0_cpu0 &{/cpus/cpu@1}>;
               zephyr,zvisor-boot-cpu = <0>;
               zephyr,zvisor-memory = <&vm0_ram &host_vm0_ram>;

               config {
                   zephyr,sram = <&vm0_ram>;
               };

               cpus {
                   #address-cells = <1>;
                   #size-cells = <0>;
                   timebase-frequency = <62500000>;

                   vm0_cpu0: cpu@0 {
                       compatible = "arm,cortex-a53";
                       reg = <0>;
                       device_type = "cpu";
                       timebase-frequency = <62500000>;
                       enable-method = "psci";
                   };
               };

               vm0_ram: memory@40000000 {
                   compatible = "mmio-sram";
                   reg = <0x0 0x40000000 0x0 0x00200000>;
                   device_type = "memory";
               };
           };
       };
   };

Guest memory reservations must lie outside the Host SRAM selected by ``/chosen/zephyr,sram``.
Memory and passthrough windows require 4 KiB alignment and must also satisfy
:kconfig:option:`CONFIG_ZVISOR_REGION_ALIGNMENT`.

The ``zephyr,zvisor`` container is split from the preprocessed Host devicetree
before Host EDT evaluation, so Guest hardware nodes inside each VM use native
Zephyr compatibles and standard Devicetree ``status`` semantics (omitted or
``"okay"`` for enabled nodes) without leaking into the Host build. The
``zephyr,zvisor-*`` properties on the VM node bind vCPUs, memory, virtual
devices, and passthrough devices. To share memory with cross-VM doorbell
interrupts, declare a ``qemu,ivshmem-flat`` node with
``reg-names = "mmr", "shmem"``, an optional edge-triggered virtual SPI, and
list the node in both ``zephyr,zvisor-virtual`` and ``zephyr,zvisor-memory``
(backing the ``shmem`` window with a shared Host ``reserved-memory`` region).
To assign a physical peripheral directly to a VM, disable the Host node, add
the native Guest node (including any Guest-side ``fixed-clock`` provider
required by its driver), and pair them in ``zephyr,zvisor-passthrough`` (DMA
peripherals are rejected). Full schema and validation rules are documented in
:zephyr_file:`scripts/zvisor/README.rst`.

Sysbuild and Guest packaging
============================

Build the Guest application for :zephyr:board:`zvisor_vm`. Describe differences from the board
in ``boards/zvisor_vm.overlay`` and configure the Guest kernel and drivers in ``prj.conf``.
Sysbuild checks the compiled Guest device addresses, interrupts, CPU IDs, SMP settings and
interrupt capacity against the VM assignment before embedding the image.

.. code-block:: cmake

   # sysbuild.cmake
   include(${ZEPHYR_BASE}/cmake/modules/zvisor_sysbuild.cmake)
   zvisor_sysbuild_add_guest(
     APPLICATION zvisor_guest
     SOURCE_DIR ${APP_DIR}/guest
     BOARD zvisor_vm
     VM_IDS 0
   )

   # Host CMakeLists.txt
   include(${ZEPHYR_BASE}/cmake/modules/zvisor.cmake)
   zvisor_bind_sysbuild_guests(TARGET app)

See :zephyr:code-sample:`zvisor-passthrough-uart`,
:zephyr:code-sample:`zvisor-multi-vm`, and :zephyr:code-sample:`zvisor-lifecycle`
for complete Sysbuild sample configurations.

VM Lifecycle and Runtime Control
********************************

Initialization and state machine
================================

ZVisor registers its initialization hook unconditionally at the ``SMP`` init
level (:kconfig:option:`CONFIG_ZVISOR_SYS_INIT_PRIORITY`, default ``999``).
Accepted VMs enter ``ZVISOR_VM_DEFINED``. When
:kconfig:option:`CONFIG_ZVISOR_AUTO_START` is enabled (the default), ZVisor
automatically calls :c:func:`zvisor_vm_create` and :c:func:`zvisor_vm_start`
for every accepted VM during boot.

.. code-block:: text

   DEFINED ──create──► READY ──start──► RUNNING ──stop──► STOPPED
      ▲                  ▲                 │                 │
      │                  │       fault     ▼       start     │
      └─────destroy──────┴─────reset─── FAULTED ◄────────────┘
                                        (start from STOPPED rebuilds RAM & resets state)

* :c:func:`zvisor_vm_reset` restores private RAM, reloads the embedded payload,
  clears latched faults, and returns the VM to ``ZVISOR_VM_READY``.
* :c:func:`zvisor_vm_destroy` releases runtime resources and returns the VM to
  ``ZVISOR_VM_DEFINED``; the static handle remains valid for a later
  :c:func:`zvisor_vm_create`.

Application control example
===========================

When :kconfig:option:`CONFIG_ZVISOR_AUTO_START` is disabled, Host application
code manages VM startup and fault recovery through
:zephyr_file:`include/zephyr/zvisor/zvisor.h`:

.. code-block:: c

   #include <zephyr/kernel.h>
   #include <zephyr/zvisor/zvisor.h>

   int start_and_watch_vm0(void)
   {
           const struct zvisor_vm *vm;
           struct zvisor_vm_status status;
           int ret;

           ret = zvisor_boot_status_get();
           if (ret != 0) {
                   return ret;
           }

           vm = zvisor_vm_get_by_id(0U);
           if (vm == NULL) {
                   return -ENOENT;
           }

           ret = zvisor_vm_create(vm);
           if (ret == 0) {
                   ret = zvisor_vm_start(vm);
           }
           if (ret != 0) {
                   return ret;
           }

           if (zvisor_vm_fault_wait(vm, K_SECONDS(10)) == 0) {
                   (void)zvisor_vm_status_get(vm, &status);
                   (void)zvisor_vm_reset(vm);
           }
           return 0;
   }

Host shell commands
===================

Enable :kconfig:option:`CONFIG_ZVISOR_SHELL` to inspect and control VMs from
the Host shell:

.. list-table::
   :header-rows: 1

   * - Command
     - Action
   * - ``zvisor architecture``
     - Show the ZVisor architecture backend
   * - ``zvisor status``
     - Show the state and vCPU count of every VM and the CPU running the shell
   * - ``zvisor minfo [vm]``
     - Show Guest memory regions and permissions
   * - ``zvisor devinfo [vm]``
     - Show vCPU assignments, emulated devices, and passthrough devices
   * - ``zvisor create <vm>`` / ``zvisor destroy <vm>``
     - Allocate or release runtime resources (``DEFINED`` ↔ ``READY``)
   * - ``zvisor start <vm>`` / ``zvisor stop <vm>`` / ``zvisor reset <vm>``
     - Boot, stop, or reset a VM
   * - ``zvisor wake <vm> [vcpu]``
     - Wake one waiting vCPU, or every vCPU of the VM when ``vcpu`` is omitted

Set :kconfig:option:`CONFIG_ZVISOR_SHELL_THREAD_CPU` to pin the UART shell
thread, and with it every ``zvisor`` command, to one logical CPU at boot.

Configuration
*************

Key Kconfig options for the Host image:

* :kconfig:option:`CONFIG_ZVISOR`: enable the ZVisor subsystem (requires SMP
  and ARM64 EL2 support).
* :kconfig:option:`CONFIG_ZVISOR_AUTO_START`: automatically create and start
  all declared VMs during ``SYS_INIT`` (enabled by default; failing VMs are
  cleaned up and skipped while remaining VMs continue). Disable it to control
  startup order and failure policy from application code.
* :kconfig:option:`CONFIG_ZVISOR_VCPU_ON_CPU0`: allow assigning a Guest vCPU to
  logical CPU0 alongside Host management.
* :kconfig:option:`CONFIG_ZVISOR_VCPU_THREAD_PRIORITY` and
  :kconfig:option:`CONFIG_ZVISOR_VCPU_STACK_SIZE`: control vCPU thread priority
  and stack size.
* :kconfig:option:`CONFIG_ZVISOR_IVSHMEM_FLAT`: enable the
  ``qemu,ivshmem-flat`` shared memory and cross-VM doorbell virtual device
  backend (enabled by default).
* :kconfig:option:`CONFIG_ZVISOR_SHELL`: enable the ``zvisor`` Host shell
  commands.

Limitations
***********

* Only AArch64 Non-secure EL2 Hosts and EL1 Guests are supported.
* VM topology, memory reservations, and device assignments are fixed at build
  time; dynamic VM creation and memory ballooning are not supported.
* Passthrough devices must not use DMA or IOMMUs; VirtIO, MSI, storage
  emulation, and emulated UART consoles are not provided.

API Reference
*************

.. doxygengroup:: zvisor_apis
