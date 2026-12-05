# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import re

from twister_harness import DeviceAdapter, Shell


def test_multi_vm(dut: DeviceAdapter):
    dut.readlines_until(regex=r"ZVisor SMP sample ready: 2 VMs, 4 vCPUs", timeout=30)
    host = Shell(dut, timeout=20)
    assert host.wait_for_prompt()

    status = host.exec_command("zvisor status")
    assert any(re.search(r"\bvm0\s+RUNNING\b", line) for line in status)
    assert any(re.search(r"\bvm1\s+RUNNING\b", line) for line in status)

    assert any("stopped: vm0" in line for line in host.exec_command("zvisor stop vm0"))
    status = host.exec_command("zvisor status")
    assert any(re.search(r"\bvm0\s+STOPPED\b", line) for line in status)
    assert any(re.search(r"\bvm1\s+RUNNING\b", line) for line in status)
