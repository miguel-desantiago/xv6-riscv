#!/usr/bin/env python3
#
# Crash test for rename, modeled on test-xv6.py's crash tests.
# Each round:
#   1. builds a fresh fs.img and boots xv6
#   2. runs "renametest crashloop", which renames forever
#   3. kills QEMU at a random moment (like pulling the power)
#   4. boots again on the same disk (the log replays at boot)
#   5. runs "renametest crashcheck": every rename must have either
#      happened completely or not at all
#
# Usage, from ~/xv6-riscv:   python3 renamecrash.py [rounds]

import os, random, re, signal, subprocess, sys, time

sys.stdout.reconfigure(line_buffering=True)


class QEMU:
    def __init__(self, reset=False):
        if reset:
            subprocess.run(["make", "kernel/kernel"], check=True,
                           stdout=subprocess.DEVNULL)
            subprocess.run(["rm", "-f", "fs.img"], check=True)
            subprocess.run(["make", "fs.img"], check=True,
                           stdout=subprocess.DEVNULL)
        self.proc = subprocess.Popen(["make", "qemu"], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT)
        os.set_blocking(self.proc.stdout.fileno(), False)
        self.out = bytearray()

    def read(self):
        while True:
            try:
                buf = os.read(self.proc.stdout.fileno(), 4096)
            except BlockingIOError:
                break
            if not buf:
                break
            self.out.extend(buf)
        return self.out.decode("utf-8", "replace")

    def wait_for(self, regex, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            text = self.read()
            if re.search(regex, text, re.M):
                return text
            time.sleep(0.2)
        return None

    def cmd(self, s):
        self.proc.stdin.write(s.encode())
        self.proc.stdin.flush()

    def crash(self):
        # QEMU runs as a child of make; SIGKILL it, as test-xv6.py does.
        ps = subprocess.run(["ps", "-opid", "--no-headers", "--ppid",
                             str(self.proc.pid)],
                            stdout=subprocess.PIPE, encoding="utf8")
        for pid in ps.stdout.split():
            try:
                os.kill(int(pid), signal.SIGKILL)
            except ProcessLookupError:
                pass

    def stop(self):
        self.crash()
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()


def show(text, title):
    print("---- " + title + " ----")
    print(text[-3000:] if text else "(no output)")
    print("----")


def one_round(n):
    # Boot on a fresh disk and start renaming.
    q = QEMU(reset=True)
    if q.wait_for(r"init: starting sh", 60) is None:
        q.stop()
        show(q.read(), "boot output")
        return False, "xv6 did not boot"
    q.cmd("renametest crashloop\n")
    if q.wait_for(r"crashloop: running", 60) is None:
        q.stop()
        show(q.read(), "crashloop output")
        return False, "crashloop did not start"
    time.sleep(random.uniform(0.3, 3.0))
    before = q.read()
    q.crash()
    q.stop()
    if "panic" in before or "crashloop: FAIL" in before:
        show(before, "crashloop output")
        return False, "failed before the crash"
    iters = re.findall(r"crashloop: (\d+)", before, re.M)
    reached = iters[-1] if iters else "0"

    # Reboot on the same disk and check it.
    q = QEMU()
    boot = q.wait_for(r"init: starting sh", 60)
    if boot is None:
        q.stop()
        show(q.read(), "reboot output")
        return False, "xv6 did not boot after the crash"
    q.cmd("renametest crashcheck\n")
    text = q.wait_for(r"crashcheck: (OK|FAIL)\b", 120)
    q.stop()
    if text is None:
        show(q.read(), "crashcheck output")
        return False, "crashcheck did not finish"
    if "panic" in text or not re.search(r"crashcheck: OK\b", text, re.M):
        show(text, "crashcheck output")
        return False, "crashcheck failed"
    note = ""
    if "ireclaim" in text:
        note = " (note: boot reclaimed an orphaned inode)"
    return True, "crashed after ~%s loop iterations, disk OK%s" % (reached, note)


def main():
    rounds = int(sys.argv[1]) if len(sys.argv) > 1 else 10
    passed = 0
    for n in range(1, rounds + 1):
        ok, msg = one_round(n)
        print("round %d: %s: %s" % (n, "OK" if ok else "FAIL", msg))
        if not ok:
            break
        passed += 1
    if passed == rounds:
        print("renamecrash: ALL %d ROUNDS PASSED" % rounds)
    else:
        print("renamecrash: FAILED (fs.img holds the disk from the failed round)")
        sys.exit(1)


main()
