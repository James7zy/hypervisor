#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""External progress oracle for HC_VM_QUERY bit33 (HV-004 T3).

Boots the svm_dual profile with a QMP socket and reads the target's and the
Service's counters through physical memory:
  * before HOLD both counters grow;
  * during HOLD the target is frozen while the Service keeps growing;
  * after RESUME the target grows again.

That is what distinguishes a target-specific freeze from a whole-machine
stop; serial-log silence alone cannot. The guest side is
tests/svm/cases/pause_confirm.c, and the fixed counter page is:
  phase   IPA 0x40300000 (+0x00) -> PA 0x40300000 (VM0 backing)
  service IPA 0x40300000 (+0x08) -> PA 0x40300008
  target  IPA 0x40300010 (+0x10) -> PA 0xC0300010 (VM1 backing)

Run: python3 -B tests/run_pause_confirm.py [--self-test]
Called by: make test-qemu-pause-confirm.
"""
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

PHASE_PA = 0x40300000
SVC_PA = 0x40300008
TGT_PA = 0xC0300010
TGT2_PA = 0xC0300018
PHASE_RUNNING = 1
PHASE_HOLD = 2
PHASE_RESUMED = 3
PHASE_FAIL = 4


def parse_xp(out):
    """Pull the value out of one HMP 'xp /1xg' reply."""
    for line in out.splitlines():
        if ":" in line:
            return int(line.split(":", 1)[1].strip(), 16)
    raise RuntimeError("cannot parse xp output: %r" % out)


class Qmp:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(3.0)
        self.sock.connect(path)
        self.buf = b""
        self.raw = []                     # every raw reply, for the log
        self._read_line()                 # greeting
        self.call("qmp_capabilities")

    def _read_line(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("QMP connection closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        text = line.decode()
        self.raw.append(text)
        return json.loads(text)

    def call(self, name, args=None):
        msg = {"execute": name}
        if args is not None:
            msg["arguments"] = args
        self.sock.sendall((json.dumps(msg) + "\n").encode())
        while True:
            rep = self._read_line()
            if "event" in rep:            # async event, not our reply
                continue
            if "error" in rep:
                raise RuntimeError(rep["error"])
            return rep.get("return")

    def read_u64(self, pa):
        return parse_xp(self.call("human-monitor-command",
                                  {"command-line": "xp /1xg 0x%x" % pa}))


def wait_phase(q, want, timeout):
    end = time.time() + timeout
    while time.time() < end:
        p = q.read_u64(PHASE_PA)
        if p == want:
            return
        if p == PHASE_FAIL:
            raise AssertionError("service reported quiescence FAIL")
        time.sleep(0.03)
    raise AssertionError("phase %d not reached within %.0fs (last %d)"
                         % (want, timeout, q.read_u64(PHASE_PA)))


def sample(q, pa, hold_s=0.15):
    a = q.read_u64(pa)
    time.sleep(hold_s)
    return a, q.read_u64(pa)


def check_hold(q, targets, hold_s=0.15):
    """The P1 claim: every target frozen, Service alive, same window."""
    p_before = q.read_u64(PHASE_PA)
    pairs = [sample(q, pa, hold_s) for pa in targets]
    s1, s2 = sample(q, SVC_PA, hold_s)
    p_after = q.read_u64(PHASE_PA)
    if not (p_before == PHASE_HOLD and p_after == PHASE_HOLD):
        raise AssertionError("HOLD window ended mid-sample")
    for pa, (a, b) in zip(targets, pairs):
        if a != b:
            raise AssertionError("target 0x%x advanced during HOLD (%d->%d)"
                                 % (pa, a, b))
    if not s2 > s1:
        raise AssertionError("service did not advance during HOLD (%d->%d)"
                             % (s1, s2))


class FakeQmp:
    """Canned physical memory for the self-test; no QEMU, no sleeping."""

    def __init__(self, phase, target, service, target2=None):
        self.phase = list(phase)
        self.target = list(target)
        self.service = list(service)
        self.target2 = list(target2) if target2 is not None else None

    def _next(self, seq):
        return seq.pop(0) if len(seq) > 1 else seq[0]

    def read_u64(self, pa):
        if pa == PHASE_PA:
            return self._next(self.phase)
        if pa == TGT_PA:
            return self._next(self.target)
        if pa == TGT2_PA and self.target2 is not None:
            return self._next(self.target2)
        if pa == SVC_PA:
            return self._next(self.service)
        raise AssertionError("unexpected PA 0x%x" % pa)


def self_test():
    assert parse_xp("0000000040300000: 0x0000000000000001") == 1
    try:
        parse_xp("no value here")
    except RuntimeError:
        pass
    else:
        raise AssertionError("parser accepted garbage")

    # Target frozen, Service alive, stable phase: the oracle passes.
    check_hold(FakeQmp([PHASE_HOLD] * 3, [7, 7, 7], [1, 2, 3]), [TGT_PA], 0)
    # Whole-machine stop: Service frozen too -- must not pass.
    try:
        check_hold(FakeQmp([PHASE_HOLD] * 3, [7, 7, 7], [5, 5, 5]),
                   [TGT_PA], 0)
    except AssertionError:
        pass
    else:
        raise AssertionError("whole-machine stop accepted as target freeze")
    # Target still running: must not pass.
    try:
        check_hold(FakeQmp([PHASE_HOLD] * 3, [7, 8, 9], [1, 2, 3]),
                   [TGT_PA], 0)
    except AssertionError:
        pass
    else:
        raise AssertionError("running target accepted as frozen")
    # Window ended mid-sample: must not pass.
    try:
        check_hold(FakeQmp([PHASE_HOLD, PHASE_RESUMED, PHASE_RESUMED],
                           [7, 8, 9], [1, 2, 3]), [TGT_PA], 0)
    except AssertionError:
        pass
    else:
        raise AssertionError("stale HOLD accepted")
    # Two targets: the second one still advancing must fail.
    try:
        check_hold(FakeQmp([PHASE_HOLD] * 3, [7, 7, 7], [1, 2, 3],
                           [4, 5, 6]), [TGT_PA, TGT2_PA], 0)
    except AssertionError:
        pass
    else:
        raise AssertionError("second target ignored")
    # A guest-published FAIL phase must abort the wait.
    try:
        wait_phase(FakeQmp([PHASE_FAIL] * 2, [7], [1]), PHASE_HOLD, 0.1)
    except AssertionError:
        pass
    else:
        raise AssertionError("guest PHASE_FAIL not rejected")
    print("pause_confirm self-test PASS")


def run_round(env, targets, round_no):
    log_dir = env.get("PAUSE_CONFIRM_LOG_DIR", "build/pause-confirm-logs")
    os.makedirs(log_dir, exist_ok=True)
    sock_dir = tempfile.mkdtemp(prefix="pause-confirm-")
    sock_path = os.path.join(sock_dir, "qmp.sock")
    qemu_log_path = os.path.join(log_dir, "round-%d.qemu.log" % round_no)
    qmp_log_path = os.path.join(log_dir, "round-%d.qmp.log" % round_no)
    env = dict(env)
    env["QEMU_EXTRA_ARGS"] = "-qmp unix:%s,server=on,wait=off" % sock_path
    log = open(qemu_log_path, "w")
    proc = subprocess.Popen(["sh", "scripts/run-qemu.sh"],
                            stdin=subprocess.DEVNULL, stdout=log,
                            stderr=subprocess.STDOUT, env=env)
    q = None
    try:
        end = time.time() + 10
        while time.time() < end:
            if os.path.exists(sock_path):
                try:
                    q = Qmp(sock_path)
                    break
                except OSError:
                    pass
            if proc.poll() is not None:
                raise AssertionError("QEMU exited early")
            time.sleep(0.1)
        if q is None:
            raise AssertionError("QMP socket not ready")

        # Before pause: every target and the Service advance.
        wait_phase(q, PHASE_RUNNING, 20)
        for pa in targets:
            t1, t2 = sample(q, pa)
            assert t2 > t1, \
                "target 0x%x did not advance before pause (%d->%d)" % (pa, t1, t2)
        s1, s2 = sample(q, SVC_PA)
        assert s2 > s1, "service did not advance before pause (%d->%d)" % (s1, s2)

        wait_phase(q, PHASE_HOLD, 10)
        check_hold(q, targets)

        # After resume: every target advances again.
        wait_phase(q, PHASE_RESUMED, 10)
        for pa in targets:
            t1, t2 = sample(q, pa, 0.3)
            assert t2 > t1, "target 0x%x did not resume (%d->%d)" % (pa, t1, t2)
    except Exception as e:
        raise AssertionError("%s (qemu: %s, qmp: %s)"
                             % (e, qemu_log_path, qmp_log_path)) from e
    finally:
        if q is not None:
            with open(qmp_log_path, "w") as f:
                f.write("\n".join(q.raw) + "\n")
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        log.close()
        shutil.rmtree(sock_dir, ignore_errors=True)


def main():
    if "--self-test" in sys.argv[1:]:
        self_test()
        return 0
    rounds = int(os.environ.get("PAUSE_CONFIRM_ROUNDS", "3"))
    two = os.environ.get("PAUSE_CONFIRM_COUNTERS", "1") == "2"
    targets = [TGT_PA, TGT2_PA] if two else [TGT_PA]
    for i in range(1, rounds + 1):
        print("pause_confirm round %d/%d" % (i, rounds))
        try:
            run_round(os.environ, targets, i)
        except AssertionError as e:
            print("FAIL: %s" % e)
            return 1
        except Exception as e:                # QMP/QEMU failure is a failure
            print("FAIL: %s: %s" % (type(e).__name__, e))
            return 1
        print("PASS: target frozen during HOLD while service advanced")
    return 0


if __name__ == "__main__":
    sys.exit(main())
