#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""HSM ioctl 模糊测试：Service VM 里跑 /hsm_fuzz（固定种子），再查有没有留下东西。

镜像与 hypervisor 与 make test-linux 相同（run-qemu.sh 环境变量），initramfs 里须有
/hsm_fuzz（tests/guest/hsm_fuzz）。检查：内核日志无 KASAN / lockdep / BUG / WARNING，
pin 住的页数回到基线，kmemleak（有则查）无新泄漏，定向用例通过，hsm.ko 能卸载且
卸载无 "kept" 告警，重新加载后 DM 能正常拉起 VM2。随机运行之前先查：DM 被杀时持有的请求，
在 hsm.ko 卸载再加载之后由新 DM 服务。任何一项不过即非零退出。
"""
import argparse
import re
import sys
import time
import traceback

from run_linux_xvm_test import (HSM_FUZZ_BAD, PROBE_RC, Qemu, VM2_ARGS, hsm_fuzz_round,
                                probe_served, vm2_shell)


def reload_held(q):
    """A request a killed DM held survives an unload and a reload of
    hsm.ko: the old module keeps the page with the slot PROCESSING, the
    next DM's consumer serves it and VM1's probe is answered."""
    q.focus(0)
    q.command("(/hyper-dm --vmid 1 --test-dev --hold > /tmp/hdm.out 2>&1 &)")
    q.focus(1)
    mark = len(q.transcript)
    q.send("sleep 1; /hsm_test 1 probe\n")
    q.focus(0)
    held = q.command("sleep 3; cat /tmp/hdm.out").strip().splitlines()
    if len(held) != 3 or not held[2].startswith("dm: vm1 holding slot"):
        return f"no slot held: {held}"
    q.command("killall -KILL hyper-dm; sleep 1")
    un = q.command("rmmod hsm && dmesg | grep 'hsm: vm1: unload with an io_req outstanding'; "
                   "insmod /hsm.ko; dmesg -c > /dev/null; true")
    if "page kept" not in un:
        return f"unload did not keep the page: {un}"
    q.command("(/hyper-dm --vmid 1 --test-dev > /tmp/hdm.out 2>&1 &)")
    end = time.monotonic() + 20
    while not (m := PROBE_RC.search(q.transcript, mark)) and time.monotonic() < end:
        q.read(0.2)
    q.command("killall -TERM hyper-dm; while pidof hyper-dm > /dev/null; do sleep 1; done")
    if m is None:
        return "VM1's probe not answered after the reload"
    return None if m.group(1) == "0" else f"probe rc {m.group(1)}"


def run(log, seed, secs):
    failures = []

    def check(name, ok, detail=""):
        print(f"hsm-fuzz: {name} {'ok' if ok else 'FAIL'}{': ' + detail if detail and not ok else ''}",
              flush=True)
        if not ok:
            failures.append(name)

    q = Qemu(log)
    try:
        q.wait(r"^\[hv\] vuart: .* registered\n", 20)
        q.wait(r"vm0 interactive shell", 600)      # a debug kernel boots slowly
        q.topology()
        q.focus(1)
        assert "hv.vm=1" in q.reach_shell().split(), "wrong console focus"
        q.focus(0)
        assert "hv.vm=0" in q.reach_shell().split(), "wrong console focus"
        why = reload_held(q)
        check("a held request survives a reload", why is None, why or "")
        out, rc = probe_served(q, "/hsm_fuzz case wait-fault; true")
        print(out.strip(), flush=True)
        check("case wait-fault", "case wait-fault PASS" in out and rc == "0", f"{out.strip()[-200:]} probe {rc}")
        failures += hsm_fuzz_round(q, seed, secs)

        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz "
                  f"--bootargs '{VM2_ARGS}' --vcon > /tmp/dm2.log 2>&1 & echo $! > /tmp/dm2.pid")
        vm2_shell(q)
        check("VM2 launches after the run", True)
        q.focus(0)
        q.command("kill $(cat /tmp/dm2.pid); i=0; while kill -0 $(cat /tmp/dm2.pid) 2>/dev/null && "
                  "[ $i -lt 30 ]; do sleep 1; i=$((i+1)); done; /hsm_fuzz clean", timeout=60)
    finally:
        q.close()
    if failures:
        print(f"hsm-fuzz: FAIL ({len(failures)}): " + ", ".join(failures), flush=True)
        return 1
    print("hsm-fuzz: all checks ok", flush=True)
    return 0


def scan(lines):
    return [l for l in lines if HSM_FUZZ_BAD.search(l)]


def self_test():
    assert scan(["BUG: KASAN: slab-use-after-free in hsm_ioctl"]) != []
    assert scan(["hsm: vm0 still exists; its page at 0x0 kept"]) != []
    assert scan(["WARNING: possible circular locking dependency detected"]) != []
    assert scan(["hsm: vm2 irqfd line 40 injected 3", "hsm: trace/log buffers on 4 pCPUs"]) == []
    print("hsm-fuzz self-test ok")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--self-test", action="store_true")
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--seconds", type=int, default=60)
    p.add_argument("--log", default="/tmp/hsm-fuzz.log")
    a = p.parse_args()
    if a.self_test:
        self_test()
        return 0
    try:
        return run(a.log, a.seed, a.seconds)
    except Exception:
        traceback.print_exc()
        print(f"hsm-fuzz: FAIL, console log {a.log}", flush=True)
        return 1


if __name__ == "__main__":
    sys.exit(main())
