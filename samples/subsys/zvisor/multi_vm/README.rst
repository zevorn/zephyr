.. SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:code-sample:: zvisor-multi-vm
   :name: ZVisor Multi-VM Host Management
   :relevant-api: zvisor_apis

   Run two dual-vCPU AArch64 EL1 Zephyr Guests under a ZVisor Host shell.

Overview
********

This sample runs two statically partitioned 2-vCPU Zephyr Guests (VM0 on
CPU1–2, VM1 on CPU3–4) under a Zephyr Host on CPU0. Sysbuild compiles one
``zvisor_vm`` Guest image and binds it to both VMs via
``zvisor_sysbuild_add_guest(... VM_IDS 0 1)``. Each Guest verifies both of its
vCPUs and publishes readiness in a shared-RAM status page; the Host uses
:zephyr_file:`include/zephyr/zvisor/zvisor.h` to discover the VMs, wait for
readiness, and start the ``zvisor`` management shell on ``uart0``.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/zvisor/multi_vm
   :board: qemu_cortex_a53/qemu_cortex_a53/smp_el2
   :gen-args: --sysbuild
   :goals: build

Run the built Host image in QEMU:

.. code-block:: console

   west build -d build/multi_vm -t run

Sample Output
*************

.. code-block:: console

   VM0: ZVisor Guest ready: 2 CPUs
   VM1: ZVisor Guest ready: 2 CPUs
   ZVisor SMP sample ready: 2 VMs, 4 vCPUs
   uart:~$ zvisor status
   shell CPU: 0
   vm0 RUNNING  vcpus=2
   vm1 RUNNING  vcpus=2
   uart:~$ zvisor stop vm0
   stopped: vm0
   uart:~$ zvisor status
   shell CPU: 0
   vm0 STOPPED  vcpus=2
   vm1 RUNNING  vcpus=2
