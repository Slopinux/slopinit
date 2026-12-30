#!/usr/bin/env python3
"""Boot tests that need the keys, the power button or the serial line of the machine.

Each case boots the SDK's test image with this slopinit as PID 1 and services of its own. The
service `test` of the image runs the case's script, and the image's `result` never comes to its end,
because that script waits: the case itself must end the machine.

usage: machine-test.py PROGRAM [CASE...]; BUILD, KERNEL, QEMU_ACCEL and TIMEOUT as for run-qemu.sh
"""
import json
import os
from pathlib import Path
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
SDK = ROOT / "sdk"
SERVICES = "etc/slop/services"
WAIT = "echo script-runs\nwhile :; do sleep 60; done\n"


class Failure(Exception):
    pass


def check(ok, what):
    if not ok:
        raise Failure(what)


class Machine:
    """A booted image. Everything from the serial line is in self.log."""

    last = None

    def __init__(self, files, *extra, append=""):
        Machine.last = self
        self.log = b""
        self.dir = Path(tempfile.mkdtemp(prefix="machine-", dir=WORK))
        root = self.dir / "root"
        root.mkdir()
        shutil.copy(PROGRAM, root / "init")
        for name, content in {"test": WAIT, **files}.items():
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content)
        for name in files:
            if name.startswith(f"{SERVICES}/available/"):
                link = root / SERVICES / "enabled" / Path(name).name
                link.parent.mkdir(exist_ok=True)
                link.unlink(missing_ok=True)
                link.symlink_to(f"../available/{link.name}")
        subprocess.run(["chmod", "-R", "755", root], check=True)
        subprocess.run([sys.executable, SDK / "mkcpio.py", root, self.dir / "own.cpio"], check=True)
        image = self.dir / "initramfs"
        image.write_bytes((SDK / "image/base.cpio").read_bytes() + (self.dir / "own.cpio").read_bytes())
        accel = subprocess.run([SDK / "qemu-accel.sh"], check=True, capture_output=True,
                               text=True).stdout.split()[0]
        self.end = time.monotonic() + int(os.environ.get("TIMEOUT") or 60)
        self.process = subprocess.Popen(
            ["qemu-system-x86_64", "-accel", accel, "-kernel", os.environ["KERNEL"],
             "-initrd", image, "-append", f"console=ttyS0 panic=1 {append}", "-m", "256", "-display", "none",
             "-monitor", "none", "-serial", "stdio", "-no-reboot", "-nic", "none",
             "-qmp", "unix:qmp,server=on,wait=off", *extra],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, cwd=self.dir)
        with socket.socket(socket.AF_UNIX) as control:
            # The path of a checkout may be too long for a socket.
            directory = os.open(self.dir, os.O_PATH)
            while control.connect_ex(f"/proc/self/fd/{directory}/qmp") != 0:
                check(self.process.poll() is None and time.monotonic() < self.end, "QEMU does not start")
                time.sleep(0.05)
            os.close(directory)
            self.qmp_file = control.makefile("rw")
        self.qmp_file.readline()
        self.qmp("qmp_capabilities")

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.process.kill()
        self.process.wait()
        self.process.stdin.close()
        self.process.stdout.close()
        self.qmp_file.close()

    def qmp(self, command, **arguments):
        self.qmp_file.write(json.dumps({"execute": command, "arguments": arguments}) + "\n")
        self.qmp_file.flush()
        while True:
            answer = json.loads(self.qmp_file.readline())
            check("error" not in answer, f"{command}: {answer}")
            if "return" in answer:
                return

    def press(self, *keys):
        self.qmp("send-key", keys=[{"type": "qcode", "data": key} for key in keys])

    def type(self, line):
        self.process.stdin.write(line.encode() + b"\n")
        self.process.stdin.flush()

    def read(self):
        """Read what is there; False at the end of the machine."""
        if select.select([self.process.stdout], [], [], 0.2)[0]:
            data = os.read(self.process.stdout.fileno(), 65536)
            self.log += data
            return bool(data)
        return True

    def until(self, text, after=0):
        """Wait for the text, and return where it ends."""
        while (at := self.log.find(text.encode(), after)) < 0:
            check(time.monotonic() < self.end, f"no '{text}' in time")
            check(self.read(), f"the machine ended before '{text}'")
        return at + len(text)

    def until_end(self):
        while self.read():
            check(time.monotonic() < self.end, "the machine did not end in time")

    def quiet(self, seconds):
        """Read for some time in which the machine must not end."""
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            check(self.read(), "the machine ended")


def power_button():
    """The button of the machine switches it off only after the services have been stopped."""
    with Machine({}) as vm:
        vm.until("script-runs")
        vm.quiet(1)
        vm.qmp("system_powerdown")
        vm.until_end()
        for line in ("slopinit: power button: poweroff", "slopinit: stopping test",
                     "slopinit: powering off", "reboot: Power down"):
            check(line.encode() in vm.log, f"no line '{line}'")


def power_key():
    """So does the power key of a keyboard, and the other keys do nothing."""
    with Machine({}) as vm:
        vm.until("script-runs")
        vm.quiet(1)
        for key in ("a", "ret", "wake", "sleep"):
            vm.press(key)
        vm.quiet(1)
        vm.press("power")
        vm.until_end()
        check(b"slopinit: power button: poweroff" in vm.log, "no line about the button")


def power_button_in_waits():
    """The button also ends the start of a service that never comes to its end, and a busy rescue shell."""
    endless = "exec = /bin/sleep\narg = 600\ntype = oneshot\nstart_timeout = 0\nstop_timeout = 1\n"
    with Machine({f"{SERVICES}/available/endless.conf": endless}) as vm:
        vm.until("slopinit: started endless")
        vm.quiet(1)
        vm.qmp("system_powerdown")
        vm.until_end()
        check(b"endless: shutdown requested while starting" in vm.log, "the start is not ended")
        check(b"reboot: Power down" in vm.log, "no poweroff")
    with Machine({}, append="slop.rescue") as vm:
        vm.until("slopsh$ ")
        vm.type("echo busy-$((40 + 2)); sleep 600")
        vm.until("busy-42")
        vm.quiet(1)
        vm.qmp("system_powerdown")
        vm.until_end()
        for line in ("leftover process(es) ended", "slopinit: powering off", "reboot: Power down"):
            check(line.encode() in vm.log, f"no line '{line}' in the rescue shell")


def endless_oneshot():
    """A oneshot that never ends does not hold up the boot for ever, and what needs it waits."""
    def unit(script, more):
        return f"exec = /bin/slopsh\narg = -c\narg = {script}\nstop_timeout = 1\n{more}"
    available = f"{SERVICES}/available"
    with Machine({
            f"{available}/a-backup.conf": unit("until [ -e /tmp/end ]; do sleep 1; done",
                                               "type = oneshot\nstart_timeout = 0\n"),
            f"{available}/b-needs.conf": unit("echo needs-runs; sleep 600", "requires = a-backup\n"),
            f"{available}/c-needs.conf": unit("echo chain-runs; sleep 600", "requires = b-needs\n"),
            f"{available}/test.conf": "exec = /bin/slopsh\narg = /test\nafter = logger a-backup\n",
            "test": "slopctl list\nsleep 2\n>/tmp/end\nsleep 600\n"}) as vm:
        at = vm.until("a-backup: still running after 30000 ms, going on without it")
        vm.until("a-backup\tstarting\tenabled")
        vm.until("b-needs\tstopped\tenabled")
        check(b"needs-runs" not in vm.log, "a unit does not wait for what it requires")
        vm.until("slopinit: a-backup exited", at)
        vm.until("[b-needs] needs-runs", at)
        vm.until("[c-needs] chain-runs", at)


CASES = [power_button, power_key, power_button_in_waits, endless_oneshot]


if __name__ == "__main__":
    BUILD = Path(os.environ.get("BUILD") or ROOT / "build").resolve()
    PROGRAM = Path(sys.argv[1]).resolve()
    (BUILD / "boot").mkdir(parents=True, exist_ok=True)
    wanted = sys.argv[2:] or [case.__name__ for case in CASES]
    with tempfile.TemporaryDirectory(dir=BUILD / "boot", prefix="machine-test-") as work:
        WORK = Path(work)
        for test in CASES:
            if test.__name__ not in wanted:
                continue
            try:
                test()
            except Failure as failure:
                sys.exit(f"{Machine.last.log.decode(errors='replace')}\n"
                         f"machine-test: FAIL: {test.__name__}: {failure}")
            print(f"machine-test: PASS: {test.__name__}", flush=True)
