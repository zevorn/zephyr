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

* **Static CPU ownership**: Host services run on CPU0; each Guest vCPU is
  pinned to a dedicated secondary physical CPU declared in devicetree and
  backed by a Host thread.
* **Static memory partitioning**: Guest RAM comes from Host ``reserved-memory``
  regions mapped through ARM64 Stage-2 translation tables.
* **Minimal virtual platform**: ZVisor emulates an ARM64 GICv3, the
  architectural virtual timer, and a PSCI 0.2 HVC conduit.

.. note::
   ZVisor is experimental. Public symbols in :zephyr_file:`include/zephyr/zvisor/zvisor.h`
   carry ``@version 0.1.0`` and may change before stabilization.

Architecture
************

.. code-block:: text

   Host (Zephyr at EL2)
     ├── Host application                       (public <zephyr/zvisor/zvisor.h>)
     ├── ZVisor core (subsys/zvisor/)           (VM/vCPU lifecycle, vaddr, vdev)
     └── ARM64 EL2 backend (arch/arm64/core/zvisor/)
           ├── Stage-2 MMU, EL1 vCPU switch & sysreg traps
           └── Virtual GICv3, virtual timer, MMIO & PSCI 0.2
                 │
   Guest (EL1) ──┴── vCPUs (pinned threads), Stage-2 RAM, vGICv3, vTimer, PSCI 0.2

* **CPU assignment**: Host logical CPU0 is reserved for Zephyr Host services.
  Each Guest vCPU is mapped in the Host devicetree to one secondary physical
  CPU for the lifetime of the image, including periods of idle and shutdown.
* **VM resources**: the Host devicetree declares vCPU, memory and virtual
  device assignments under ``/zvisor``. Before Kconfig runs, the devicetree
  build checks these assignments against the Host EDT and writes
  ``zephyr/zvisor/zvisor.json``. When ZVisor is enabled, ``gen_defines.py``
  generates the C definitions from this file alone. Static Stage-2 page-table
  storage per VM is sized by
  :kconfig:option:`CONFIG_ZVISOR_ARM64_STAGE2_MAX_TABLES`. The generated
  assignments are checked again in three later stages:

  * During compilation, ``BUILD_ASSERT`` checks the per-VM vCPU count against
    :kconfig:option:`CONFIG_MP_MAX_NUM_CPUS`, the per-VM vCPU and emulated
    interrupt counts against the virtual GICv3 driver limits, the Host GICv3
    maintenance interrupt, the Stage-2 table count, and the alignment of each
    payload load address to :kconfig:option:`CONFIG_ZVISOR_REGION_ALIGNMENT`.
  * During Host boot, ZVisor checks that every RAM region is aligned to
    :kconfig:option:`CONFIG_ZVISOR_REGION_ALIGNMENT`, that no RAM region
    overlaps the Host SRAM given by :kconfig:option:`CONFIG_SRAM_BASE_ADDRESS`
    and :kconfig:option:`CONFIG_SRAM_SIZE`, that the payload fits private Guest
    RAM at its load address, and that the boot entry lies in executable private
    Guest RAM. It then resolves the physical CPU of every vCPU to a logical
    secondary CPU and rejects assignments to CPU0 or duplicate assignments. Any
    failure rolls back the whole VM set, so no VM is initialized and
    :c:func:`zvisor_boot_status_get` reports the error.
  * When building the Stage-2 tables, :c:func:`zvisor_vm_create` checks the
    Guest physical address, Host physical address and size of every RAM region
    against :kconfig:option:`CONFIG_ARM64_PA_BITS` and returns ``-EINVAL`` for
    a region outside that range.

CPU ownership and startup
*************************

All CPUs participate in Zephyr SMP. Logical CPU0 remains available to Host
services, while vCPUs are pinned to their assigned secondary CPUs. Use
:c:func:`zvisor_host_cpu_mask_get` to inspect the set of CPUs available to Host
threads.

Exclude vCPUs from global time slicing, for example by setting
:kconfig:option:`CONFIG_TIMESLICE_SIZE` to zero or disabling
:kconfig:option:`CONFIG_TIMESLICING`. Use per-thread slices for Host workloads
that require rotation.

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

Guest memory reservations must lie outside the Host SRAM selected by
``/chosen/zephyr,sram``. Memory windows require 4 KiB alignment and must also
satisfy :kconfig:option:`CONFIG_ZVISOR_REGION_ALIGNMENT`.

The ``zephyr,zvisor`` container is split from the preprocessed Host devicetree
before Host EDT evaluation, so Guest hardware nodes inside each VM use native
Zephyr compatibles and standard Devicetree ``status`` semantics (omitted or
``"okay"`` for enabled nodes) without leaking into the Host build. The
``zephyr,zvisor-*`` properties on the VM node bind vCPUs, memory, and virtual
devices. Full schema and validation rules are documented in
:zephyr_file:`scripts/zvisor/README.rst`.

Sysbuild and Guest packaging
============================

Build the Guest application for :zephyr:board:`zvisor_vm`. Describe differences
from the board in ``boards/zvisor_vm.overlay`` and configure the Guest kernel
and drivers in ``prj.conf``. Sysbuild checks the compiled Guest device
addresses, interrupts, CPU IDs, SMP settings and interrupt capacity against the
VM assignment before embedding the image.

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

See :zephyr:code-sample:`zvisor-lifecycle` for a complete Sysbuild sample
configuration.

VM Lifecycle and Runtime Control
********************************

Initialization and state machine
================================

ZVisor registers its initialization hook unconditionally at the ``SMP`` init
level (:kconfig:option:`CONFIG_ZVISOR_SYS_INIT_PRIORITY`, default ``999``).
Once initialization succeeds, accepted VMs enter ``ZVISOR_VM_DEFINED`` and
become discoverable through :c:func:`zvisor_vm_get_by_id` and
:c:func:`zvisor_vm_foreach` (querying an uninitialized handle with
:c:func:`zvisor_vm_status_get` returns ``-ENODEV``). When
:kconfig:option:`CONFIG_ZVISOR_AUTO_START` is enabled (the default), ZVisor
automatically creates and starts every accepted VM during boot.

.. mermaid::
   :caption: ZVisor VM lifecycle states
   :alt: VM lifecycle state diagram. create moves DEFINED to READY, start moves READY or
         STOPPED to RUNNING, stop moves RUNNING to STOPPED, a fault moves RUNNING to FAULTED,
         reset moves READY, RUNNING, STOPPED or FAULTED to READY, and destroy moves every state
         to DEFINED.

   stateDiagram-v2
       [*] --> DEFINED
       DEFINED --> READY : create
       READY --> RUNNING : start
       STOPPED --> RUNNING : start
       RUNNING --> STOPPED : stop
       RUNNING --> FAULTED : fault
       READY --> READY : reset
       RUNNING --> READY : reset
       STOPPED --> READY : reset
       FAULTED --> READY : reset
       READY --> DEFINED : destroy
       RUNNING --> DEFINED : destroy
       STOPPED --> DEFINED : destroy
       FAULTED --> DEFINED : destroy
       DEFINED --> DEFINED : destroy

* :c:func:`zvisor_vm_start` on a ``ZVISOR_VM_STOPPED`` VM restores private RAM,
  reloads the embedded payload, and resets architecture, device, and vCPU state
  before booting the Guest again.
* :c:func:`zvisor_vm_reset` stops a ``ZVISOR_VM_READY``,
  ``ZVISOR_VM_RUNNING``, ``ZVISOR_VM_STOPPED``, or ``ZVISOR_VM_FAULTED`` VM if
  needed, restores private RAM, reloads the embedded payload, clears latched
  faults, and returns the VM to ``ZVISOR_VM_READY``.
* :c:func:`zvisor_vm_destroy` stops a ``ZVISOR_VM_READY``,
  ``ZVISOR_VM_RUNNING``, ``ZVISOR_VM_STOPPED``, or ``ZVISOR_VM_FAULTED`` VM if
  needed, releases its runtime resources, and returns it to
  ``ZVISOR_VM_DEFINED``. Destroying a ``ZVISOR_VM_DEFINED`` VM returns ``0``
  without changes. The static handle remains valid for a later
  :c:func:`zvisor_vm_create`.
* A failure while rolling back :c:func:`zvisor_vm_create`, rebuilding the VM
  during :c:func:`zvisor_vm_reset`, or releasing architecture resources during
  :c:func:`zvisor_vm_destroy` leaves the VM in ``ZVISOR_VM_FAULTED``. Call
  :c:func:`zvisor_vm_destroy` to release any remaining resources.

.. list-table:: ZVisor VM lifecycle transition matrix
   :header-rows: 1

   * - Current state
     - ``create()``
     - ``start()``
     - ``stop()``
     - ``reset()``
     - ``destroy()``
   * - ``DEFINED``
     - ``READY`` (``0``)
     - ``-EPERM``
     - ``DEFINED`` (``0``)
     - ``-EPERM``
     - ``DEFINED`` (``0``)
   * - ``READY``
     - ``-EALREADY``
     - ``RUNNING`` (``0``)
     - ``READY`` (``0``)
     - ``READY`` (``0``)
     - ``DEFINED`` (``0``)
   * - ``RUNNING``
     - ``-EALREADY``
     - ``-EALREADY`` (``-EIO`` if fault latched)
     - ``STOPPED`` (``0``; ``-EIO`` if faulted)
     - ``READY`` (``0``)
     - ``DEFINED`` (``0``)
   * - ``STOPPED``
     - ``-EALREADY``
     - ``RUNNING`` (``0``, rebuilds)
     - ``STOPPED`` (``0``)
     - ``READY`` (``0``)
     - ``DEFINED`` (``0``)
   * - ``FAULTED``
     - ``-EALREADY``
     - ``-EIO``
     - ``-EIO``
     - ``READY`` (``0``, clears fault)
     - ``DEFINED`` (``0``)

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
           if (ret != 0) {
                   struct zvisor_vm_status status;

                   if (ret != -EALREADY &&
                       zvisor_vm_status_get(vm, &status) == 0 &&
                       status.state == ZVISOR_VM_FAULTED) {
                           int cleanup = zvisor_vm_destroy(vm);

                           return (cleanup != 0) ? cleanup : ret;
                   }
                   return ret;
           }

           ret = zvisor_vm_start(vm);
           if (ret != 0) {
                   int cleanup = zvisor_vm_destroy(vm);

                   return (cleanup != 0) ? cleanup : ret;
           }

           ret = zvisor_vm_fault_wait(vm, K_SECONDS(10));
           if (ret == -ETIMEDOUT) {
                   return 0;
           }
           if (ret != 0) {
                   return ret;
           }

           return zvisor_vm_reset(vm);
   }

Configuration
*************

:kconfig:option:`CONFIG_ZVISOR` depends on the following Host configuration:

* :kconfig:option:`CONFIG_ARM64_KERNEL_EL2`, :kconfig:option:`CONFIG_GIC_V3`,
  and :kconfig:option:`CONFIG_GEN_SW_ISR_TABLE`.
* :kconfig:option:`CONFIG_SMP`, :kconfig:option:`CONFIG_SCHED_CPU_MASK`,
  :kconfig:option:`CONFIG_SCHED_CPU_MASK_PIN_ONLY`, and
  :kconfig:option:`CONFIG_TIMEOUT_64BIT`, with preemptible thread priorities
  (:kconfig:option:`CONFIG_NUM_PREEMPT_PRIORITIES` greater than ``0``).
* :kconfig:option:`CONFIG_FPU_SHARING` enabled, and
  :kconfig:option:`CONFIG_ARM64_SVE`, :kconfig:option:`CONFIG_USERSPACE`,
  :kconfig:option:`CONFIG_ARM_PAC`, and :kconfig:option:`CONFIG_ARM_BTI`
  disabled.

:c:func:`zvisor_vm_create` maintains Stage-2 translation table coherency with
the hardware table walker through architectural cache maintenance, which
requires :kconfig:option:`CONFIG_CACHE_MANAGEMENT` and
:kconfig:option:`CONFIG_DCACHE`. Without cache management enabled,
:c:func:`zvisor_vm_create` returns ``-ENOTSUP``.

Key Kconfig options for the Host image:

* :kconfig:option:`CONFIG_ZVISOR`: enable the ZVisor subsystem.
* :kconfig:option:`CONFIG_ZVISOR_AUTO_START`: automatically create and start
  all declared VMs during ``SYS_INIT`` (enabled by default). A VM that fails to
  be created or started is destroyed and skipped, and the remaining VMs
  continue. If :c:func:`zvisor_vm_destroy` fails for such a VM, the remaining
  VMs are not started and :c:func:`zvisor_boot_status_get` reports the
  :c:func:`zvisor_vm_destroy` error. If every VM fails to start,
  :c:func:`zvisor_boot_status_get` reports the first create or start error.
  Disable this option to control startup order and failure policy from
  application code.
* :kconfig:option:`CONFIG_ZVISOR_VCPU_THREAD_PRIORITY` and
  :kconfig:option:`CONFIG_ZVISOR_VCPU_STACK_SIZE`: control vCPU thread priority
  and stack size.

Limitations
***********

* Only AArch64 Non-secure EL2 Hosts and EL1 Guests are supported.
* VM topology, memory reservations, and virtual device assignments are fixed at
  build time; dynamic VM creation and memory ballooning are not supported.
* Host logical CPU0 is reserved for Host services and cannot be assigned to a
  Guest vCPU.
* Device passthrough, VirtIO, MSI, storage emulation, and emulated UART
  consoles are not provided.

API Reference
*************

.. doxygengroup:: zvisor_apis
