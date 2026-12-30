#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Service VM 同时拉起两个 VM（VM2、VM3，各一个 DM），以及一个 VM 两块盘的门禁；镜像与 QEMU 参数同 make test-linux。"""
import argparse
import re
import time

from run_linux_soak import VM2_DEVICES
from run_linux_xvm_test import PANIC, VM2_ARGS, Qemu, blocked_io, dm_says, hv_sched, table_pages

RT = "--cpu_affinity 3,2 --rtvm"
EMULATED = "--vcon --vblk /tmp/disk{0}.img --vnet tap{0} --vrnd"
# ten beats a second: their count, and the longest gap between two (1/100 s)
# since ran() last asked; a reboot loses the file.
BEAT = ("( (n=0; m=0; p=; while :; do rm /tmp/new && m=0; read c x </proc/uptime; c=$((100*${c%.*}+1${c#*.}-100)); p=${p:-$c}; "
        "[ $((c-p)) -gt $m ] && m=$((c-p)); p=$c; n=$((n+1)); echo $n $m >/tmp/beat; sleep 0.1; done) "
        ">/dev/null 2>&1 &)")
# a round: 256 KB to the disk and back past the page cache, 4 KB of hwrng, a ping
IO = ("( (r=0; while [ ! -e /tmp/stop ]; do head -c 262144 /dev/urandom >/tmp/s && cp /tmp/s /mnt/s && fsync /mnt/s && "
      "echo 3 >/proc/sys/vm/drop_caches && cmp /tmp/s /mnt/s && [ $(head -c 4096 /dev/hwrng | wc -c) = 4096 ] && "
      "ping -c 1 -W 5 10.0.{0}.1 || echo round $r failed >>/tmp/io.err; r=$((r+1)); echo $r >/tmp/io; done; "
      "echo end >>/tmp/io) >/dev/null 2>&1 &)")
NET = ("insmod /failover.ko && insmod /net_failover.ko && insmod /virtio_net.ko && ip addr add 10.0.{0}.2/24 dev eth0 && "
       "ip link set eth0 up && cat /sys/class/net/eth0/address")
# every device with a queue on an ioeventfd: they fill the eight the HSM has per VM
TWO_DISKS = "--vcon --vblk /tmp/disk2.img --vblk /tmp/disk3.img --vnet tap2,vhost --vsock 3 --vrnd"
MSIX = "$(awk '/MSIX/{n+=$2} END{print n+0}' /proc/interrupts)"


class TwoDm(Qemu):
    def vm0(self, command, timeout=60):
        self.focus(0)
        return self.command(command, timeout)

    def states(self):
        """VM2's and VM3's lifecycle states: 0 EMPTY, 1 CREATED, 2 STARTED."""
        out = self.vm0("/hsm_test 0 lc 2; /hsm_test 0 lc 3")
        return [int(s) for s in re.findall(r"^HSM: vm0 lc [23] (\d+)$", out, re.M)]

    def huge(self, what="Free"):
        return int(re.search(rf"HugePages_{what}: +(\d+)", self.vm0("cat /proc/meminfo"))[1])

    def pages(self):
        self.enter_shell()
        return table_pages(self)

    def ran(self, vm, gap_max=100):
        """VM `vm` went on since the last call: no reboot, no stall."""
        self.focus(vm)
        out = self.command("b=; for i in 1 2 3; do b=${b:-$(cat /tmp/beat)}; done; touch /tmp/new; echo ${b:-0 0}")
        n, gap = map(int, out.split()[-2:])
        assert n > self.beats[vm] and gap < gap_max, \
            f"VM{vm} rebooted or stalled: beat {self.beats[vm]} -> {n}, longest gap {gap * 10} ms"
        self.beats[vm] = n

    def booted(self, vm, mark):
        """VM `vm`, booting since `mark`, reaches its shell; its beat starts."""
        end = time.monotonic() + 90
        while f"vm{vm} interactive shell" not in self.transcript[mark:]:
            assert time.monotonic() < end, f"VM{vm} not at its shell: {self.vm0(f'cat /tmp/dm{vm}.log')}"
            self.read(0.5)
        self.focus(vm)
        assert f"hv.vm={vm}" in self.reach_shell().split(), "wrong console focus"
        self.command(BEAT)
        self.beats[vm] = 0

    def dm(self, vm, opts):
        return (f"/hyper-dm --vmid {vm} --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz "
                f"--bootargs '{VM2_ARGS[:-1]}{vm}' {opts}")

    def launch(self, vm, opts=""):
        mark, log = len(self.transcript), f"/tmp/dm{vm}.log"
        out = self.vm0(f"{self.dm(vm, opts)} >{log} 2>&1 & echo $! >/tmp/dm{vm}.pid; while sleep 0.5; "
                       f"kill -0 $! 2>/dev/null && ! grep -q ' started, ' {log}; do :; done; cat {log}")
        assert " started, " in out, f"VM{vm} not launched: {dm_says(out)}"
        self.booted(vm, mark)

    def refused(self, opts, step):
        out = self.vm0(f"{self.dm(3, opts)}; echo rc=$?")
        assert f"dm: vm3 {step}: Device or resource busy" in out and re.search(r"^rc=[1-9]", out, re.M), out
        assert self.states() == [2, 0], "VM3 refused: VM2 runs on, slot 3 EMPTY"

    def ended(self, *vms, sig=""):
        """The device models' exit codes, after `sig` to all of them at once."""
        kill = "".join(f"kill -{sig} $(cat /tmp/dm{v}.pid); " for v in vms if sig)
        out = self.vm0(kill + "".join(f"wait $(cat /tmp/dm{v}.pid); echo rc=$?; " for v in vms) + "true")
        return [int(r) for r in re.findall(r"^rc=(\d+)$", out, re.M)]

    def reboot(self, vm):
        self.focus(vm)
        mark = len(self.transcript)
        self.send("reboot -f\n")
        self.wait(rf"^\[hv\] PSCI: VM{vm} SYSTEM_RESET", 30)
        return mark

    def rounds(self, vm):
        self.focus(vm)
        out = self.command("cat /tmp/io /tmp/io.err 2>/dev/null; true")
        assert "failed" not in out, f"VM{vm}'s disk, hwrng or ping: {out}"
        return int((re.findall(r"^\d+$", out, re.M) or [0])[-1])


def two_disks(q, done):
    """VM2 with two disks: both at work at once, one's driver unbound, a
    reboot, the device model killed; a disk in use refused to anyone else."""
    q.vm0("head -c 1048576 /dev/urandom >>/tmp/disk3.img && cp /vm2/disk.img /tmp/disk4.img && ln /tmp/disk4.img /tmp/same.img && insmod /vhost_iotlb.ko && "
          "insmod /vhost.ko && insmod /vhost_net.ko && insmod /vsock.ko && "
          "insmod /vmw_vsock_virtio_transport_common.ko && insmod /vhost_vsock.ko")
    size_a, size_b, tail_b = q.vm0("for d in 2 3; do echo $(($(wc -c </tmp/disk$d.img)/512)); done; "
                                   "tail -c 1048576 /tmp/disk3.img | md5sum").split()[:3]
    both = "mkdir -p /b && mount -t ext2 /dev/vdb /b"

    def devices():
        q.focus(2)
        q.command(f"echo 1 >/proc/sys/kernel/printk; {VM2_DEVICES} && {both}", timeout=60)

    def goes_on(n, what):
        """disk A's load did two more rounds than `n`"""
        end = time.monotonic() + 60
        while q.rounds(2) < n + 2:
            assert time.monotonic() < end, f"disk A stopped {what}: {hv_sched(q)}"

    def files():
        """The files' sums past the page cache, disk A's then disk B's."""
        q.focus(2)
        out = q.command("echo 3 >/proc/sys/vm/drop_caches; md5sum /mnt/f /b/f /tmp/fa /tmp/fb 2>/dev/null; true", 60)
        return [l.split()[0] for l in out.splitlines() if re.match(r"[0-9a-f]{32} ", l)]

    q.launch(2, TWO_DISKS)
    devices()
    ids = q.command("for d in a b; do cat /sys/block/vd$d/size /sys/block/vd$d/serial; echo; done; "
                    "cat /mnt/who /b/who; tail -c 1048576 /dev/vdb | md5sum").split()
    assert ids[:-1] == [size_a, "hyper-vblk", size_b, "hyper-vblk1", "hyper-disk-2", "hyper-disk-3", tail_b] and \
        int(size_b) == int(size_a) + 2048, (ids, size_a, size_b, tail_b)
    q.vm0("ip link set tap2 up && ip addr add 10.0.2.1/24 dev tap2")
    q.focus(2)
    q.command(NET.format(2))
    done("VM2 with two disks, vhost-net, vhost-vsock and hwrng: each disk its own size, serial and data")

    # both written at once, each its own data
    q.command("for d in a b; do head -c 1048576 /dev/urandom >/tmp/f$d; done; "
              "(cp /tmp/fa /mnt/f && fsync /mnt/f) & (cp /tmp/fb /b/f && fsync /b/f) & wait", 60)
    sums = files()
    assert len(sums) == 4 and sums[0] == sums[2] != sums[1] == sums[3], sums
    # disk B's driver unbound and bound while disk A works
    q.command(IO.replace("{0}", "2"))
    for _ in range(3):
        n = q.rounds(2)
        q.command(f"umount /b && v=$(basename $(readlink -f /sys/block/vdb/device)) && echo $v >/sys/bus/virtio/drivers/virtio_blk/unbind && "
                  "[ ! -e /dev/vdb ] && echo $v >/sys/bus/virtio/drivers/virtio_blk/bind && "
                  f"{both} && cmp /tmp/fb /b/f", 60)
        goes_on(n, "with disk B's driver")
    # another device model is refused A, and any disk twice; both go on
    q.refused("--vblk /tmp/disk2.img", "disk /tmp/disk2.img")
    q.refused("--vblk /tmp/disk4.img --vblk /tmp/disk3.img", "disk /tmp/disk3.img")
    q.refused("--vblk /tmp/disk4.img --vblk /tmp/same.img", "disk /tmp/same.img")
    out = q.vm0(f"{q.dm(3, '--vblk /tmp/disk4.img ' * 3)}; echo rc=$?")
    assert "/tmp/disk4.img: a VM takes 2 disks at most" in out and "usage: hyper-dm" in out and "\nrc=2\n" in out and q.states() == [2, 0], out
    goes_on(q.rounds(2), "by a refused device model")
    q.command("touch /tmp/stop; while ! grep -q end /tmp/io; do sleep 0.5; done", 60)
    assert q.rounds(2) and files() == sums, "the disks after the refusals"
    q.command("umount /mnt /b")
    done("both disks at once, B's driver unbound 3 times under A's load, a disk in use refused, a third too")

    q.booted(2, q.reboot(2))
    devices()
    assert files() == sums[:2], "the disks after a reboot"
    q.command("umount /mnt /b")
    assert q.ended(2, sig="KILL") == [137] and q.states() == [2, 0], "VM2 outlives its device model"
    out = q.vm0("/hyper-dm --vmid 2 --reclaim; echo rc=$?")
    assert "\nrc=0\n" in out and q.states() == [0, 0], out
    q.vm0("dmesg -c >/dev/null")
    q.launch(2, TWO_DISKS)              # the dead one's locks went with it
    devices()
    assert files() == sums[:2], "the disks after the device model's death"
    q.command("for d in /mnt /b; do cp $d/f $d/g && fsync $d/g && umount $d; done")
    q.send("poweroff -f\n")
    assert q.ended(2) == [0] and q.states() == [0, 0], "VM2 powered off"
    log = q.vm0("cat /tmp/dm2.log")
    for d in "ab":
        assert re.search(rf"^dm: vm2 vd{d} reads [1-9]\d* writes [1-9]\d* flushes [1-9]\d* errors 0$", log, re.M), log
    assert re.search(r"^dm: vm2 blk notify io_req 0 ioeventfd [1-9]\d* irqfd [1-9]\d*$", log, re.M), log
    fds = q.vm0("dmesg | grep 'hsm: vm2 ioeventfd '; true")
    assert len(re.findall(r"ioeventfd 0x", fds)) == 8, f"not the HSM's 8 ioeventfds: {fds}"
    done("both disks intact over a reboot and a killed device model, all 8 ioeventfds taken")


def run(log):
    q = TwoDm(log)
    q.beats, t0 = {}, time.monotonic()

    def done(text):
        print(f"[{time.monotonic() - t0:4.0f} s] {text}", flush=True)

    try:
        q.wait(r"^\[hv\] vuart: .* registered\n", 20)
        for vm in (1, 0):
            q.focus(vm)
            assert f"hv.vm={vm}" in q.reach_shell().split(), "wrong console focus"
        q.command("insmod /tun.ko && cp /vm2/disk.img /tmp/disk2.img && cp /vm2/disk.img /tmp/disk3.img")
        huge0, pages0 = q.huge(), q.pages()
        # The first --vrnd: the Service VM's generator gets its seed (256 bits)
        # before VM2 runs, never on VM2's DM loop; the second finds it there.
        seed = "cat /proc/sys/kernel/random/entropy_avail"
        assert int(q.vm0(seed).split()[-1]) < 256, "the Service VM has a seed already: this step shows nothing"
        q.launch(2, EMULATED.format(2))
        assert q.vm0(seed).split()[-1] == "256", "VM2 runs, the Service VM's generator has no seed"
        pages2 = q.pages()
        q.launch(3, EMULATED.format(3))
        waits = q.vm0("grep -hc '^virtio_rnd: waiting' /tmp/dm2.log /tmp/dm3.log; true")
        assert waits.split()[-2:] == ["1", "0"], f"VM2's DM waits for the seed, VM3's does not: {waits}"
        q.ran(2)
        done("VM2 and VM3 at their shells, a device model each")

        for vm in (2, 3):
            q.vm0(f"ip link set tap{vm} up && ip addr add 10.0.{vm}.1/24 dev tap{vm}")
            q.focus(vm)
            mac = q.command(f"echo 1 >/proc/sys/kernel/printk; {VM2_DEVICES} && echo hyper-disk-{vm} >/mnt/who && " +
                            NET.format(vm), timeout=60).split()[-1]
            assert mac == f"52:54:00:12:34:0{vm}", f"VM{vm}'s MAC {mac}"
            q.command(IO.replace("{0}", str(vm)))
        first, end = {vm: q.rounds(vm) for vm in (2, 3)}, time.monotonic() + 120
        while any(q.rounds(vm) < first[vm] + 5 for vm in (2, 3)):
            assert time.monotonic() < end, f"no 5 rounds in both since {first}: {hv_sched(q)}"
        for vm in (2, 3):
            q.focus(vm)
            who = q.command("touch /tmp/stop; while ! grep -q end /tmp/io; do sleep 0.5; done; cat /mnt/who; umount /mnt", 60)
            assert who.split()[-1] == f"hyper-disk-{vm}" and q.rounds(vm), who
            q.ran(vm, 500)          # its own load
        assert not blocked_io(sched := hv_sched(q), "[23]"), sched
        own = q.vm0("for d in 2 3; do for w in 2 3; do grep -q hyper-disk-$w /tmp/disk$d.img && echo own $d $w; done; done; true")
        assert re.findall(r"^own (.*)$", own, re.M) == ["2 2", "3 3"], own
        done("disk, hwrng and ping in both at once, each its own disk, network and MAC")

        q.booted(3, q.reboot(3))
        q.ran(2)
        assert q.ended(3, sig="TERM") == [0] and q.states() == [2, 0] and q.pages() == pages2, "VM3's end"
        q.send("vm_list\n")
        q.wait(r"^ *3 +2-3 +halted")
        q.wait(r"hv> ")
        q.ran(2)
        done("VM3 rebooted, then ended: its table pages back, VM2 went on")

        q.launch(3)
        assert q.ended(2, sig="KILL") == [137] and q.states() == [2, 2], "VM2 outlives its device model"
        q.ran(2)
        q.ran(3)
        out = q.vm0("/hyper-dm --vmid 2 --reclaim; echo rc=$?")
        assert "\nrc=0\n" in out and q.states() == [0, 2], out
        q.launch(2)
        q.ran(3)
        done("VM2's device model killed, VM2 reclaimed and launched again, VM3 went on")

        q.reboot(1)
        q.wait(r"^\[hv\] VM1 rebooted from its boot image \(0\)\n", 60)
        assert "hv.vm=1" in q.reach_shell().split(), "VM1's shell after its reboot"
        q.ran(2)
        q.ran(3)
        assert q.ended(2, 3, sig="TERM") == [0, 0] and q.states() == [0, 0], "both ended at once"
        assert (q.huge(), q.pages()) == (huge0, pages0), "2 MB pages and table pages back"
        done("VM1 rebooted under both; both device models stopped at once, everything back")

        two_disks(q, done)
        assert (q.huge(), q.pages()) == (huge0, pages0), "2 MB pages and table pages back"

        q.launch(2, RT)
        q.refused("--cpu_affinity 3,2", "affinity 3,2")
        q.refused("", "start")
        q.ran(2)
        assert "create rc 0" in q.vm0("/hsm_test 0 vmop create 3") and q.states() == [2, 1]
        q.booted(2, q.reboot(2))
        out = q.vm0("/hsm_test 0 affinity 3 2,3; /hsm_test 0 vmop destroy 3")     # EBUSY: VM2 is real-time still
        assert "affinity 2,3=-16" in out and q.states() == [2, 0], out
        done("real-time VM2 keeps its pCPUs, over its reboot with VM3 created too")

        # each VM a VF and 4 KB pages: more than 88 table pages, which the SMMU's domains mirror
        q.focus(2)
        q.send("poweroff -f\n")
        assert q.ended(2) == [0], "VM2 powered off"
        q.vm0("echo 0 >/proc/sys/vm/nr_hugepages")
        assert q.huge("Total") == 0, "2 MB pages still there"
        pf, pages1 = "/sys/bus/pci/devices/0000:00:05.0", q.pages()
        q.focus(1)
        q.command("insmod /i2c-core.ko; insmod /i2c-algo-bit.ko && insmod /igb.ko && ip link set $(ls {0}/net) up && "
                  "echo 0 >{0}/sriov_drivers_autoprobe && echo 2 >{0}/sriov_numvfs".format(pf), timeout=30)
        for vm, pcpu, vf in (2, 3, "0x280"), (3, 2, "0x282"):
            q.launch(vm, f"--cpu_affinity {pcpu} --rtvm --pt {vf}")
        used = q.pages() - pages1
        assert used > 88, f"{used} table pages do not tell an SMMU pool of 88 from a larger one"
        for vm in (2, 3):
            q.focus(vm)
            q.command("insmod /igbvf.ko && ip link set eth0 up")
        for vm in (2, 3):       # both up: igbvf's watchdog raises a vector every 2 s
            q.focus(vm)
            out = q.command(f"a={MSIX}; i=0; while [ {MSIX} -le $((a+1)) ] && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done; "
                            f"echo msix $a {MSIX}", timeout=60)
            a, b = map(int, re.search(r"^msix (\d+) (\d+)$", out, re.M).groups())
            assert b > a + 1, f"VM{vm}'s VF interrupts: {a} -> {b}"
        for vm in (2, 3):
            q.focus(vm)
            q.send("poweroff -f\n")
        assert q.ended(2, 3) == [0, 0] and q.states() == [0, 0] and q.pages() == pages1, "both VF VMs' end"
        q.vm0("echo 64 >/proc/sys/vm/nr_hugepages")
        assert q.huge() == 64, f"{q.huge()} of 64 2 MB pages again"
        assert not PANIC.search(q.transcript), "panic in log"
        done(f"a VF each, {used} table pages in 4 KB pages, both VFs' interrupts arrive")
        print("Linux two DM VMs PASS", flush=True)
    finally:
        q.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--log", default="/tmp/linux-two-dm.log")
    run(parser.parse_args().log)
