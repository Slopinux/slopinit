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
            f"{available}/d-disabled.conf": unit("echo disabled-runs; sleep 600", "requires = a-backup\n"),
            f"{available}/e-unlinked.conf": unit("echo unlinked-runs; sleep 600", "requires = a-backup\n"),
            f"{available}/f-off.conf": unit("echo off-runs; sleep 600", "requires = a-backup\n"),
            f"{available}/test.conf": "exec = /bin/slopsh\narg = /test\nafter = logger a-backup\n",
            # Two are disabled while they wait, one of them without slopctl, and one without a reload after it.
            "test": "slopctl list\nsleep 2\nslopctl disable d-disabled\nrm /etc/slop/services/enabled/e-unlinked.conf\n"
                    "slopctl reload\nslopctl status d-disabled\nslopctl status e-unlinked\n"
                    "slopctl disable f-off\nslopctl status f-off\n>/tmp/end\nsleep 6\nslopctl list\n"
                    "slopctl start e-unlinked\nsleep 600\n"}) as vm:
        at = vm.until("a-backup: still running after 30000 ms, going on without it")
        vm.until("a-backup\tstarting\tenabled")
        vm.until("b-needs\tstopped\tenabled")
        check(b"needs-runs" not in vm.log, "a unit does not wait for what it requires")
        vm.until("slopinit: a-backup exited", at)
        vm.until("[b-needs] needs-runs", at)
        at = vm.until("[c-needs] chain-runs", at)
        for name in ("d-disabled", "e-unlinked", "f-off"):
            at = vm.until(f"{name}\tstopped\tdisabled\t0", at)
        check(vm.log.count(b"reason=") == 0, "a disabled unit still waits")
        for what in (b"disabled-runs", b"unlinked-runs", b"off-runs"):
            check(what not in vm.log, f"a disabled unit was started: {what}")
        vm.until("[e-unlinked] unlinked-runs", at)


def kept_identity():
    """A service with a wrong file goes on, but starts again only with an account that is still right."""
    def unit(user):
        return f"exec = /bin/sleep\narg = 3600\nstop_timeout = 1\nuser = {user}\n"
    available = f"{SERVICES}/available"
    script = """show() { echo "== $1"; slopctl status $2; }
again() { slopctl stop $2; slopctl start $2; echo "start-$?"; show $1 $2; }
cat /etc/passwd >/tmp/passwd
show begin worker
grep -v -F testacct /tmp/passwd >/etc/passwd
slopctl reload worker
show gone worker
echo 'restrat = no' >>/etc/slop/services/available/worker.conf
slopctl reload worker
show gone-and-wrong worker
again gone-and-wrong-start worker
cat /tmp/passwd >/etc/passwd
grep -v -F restrat /etc/slop/services/available/worker.conf >/tmp/unit
cat /tmp/unit >/etc/slop/services/available/worker.conf
slopctl reload worker
show repaired worker
again repaired-start worker

grep -v -F otheracct /tmp/passwd >/etc/passwd
echo 'restrat = no' >>/etc/slop/services/available/other.conf
slopctl reload
show both other
cat /tmp/passwd >/etc/passwd
slopctl reload other
again back-start other
echo 'otheracct:x:2222:1235::/:/bin/slopsh' >/etc/passwd
slopctl reload other
show changed other
again changed-start other
echo script-ends
sleep 600
"""
    with Machine({f"{available}/worker.conf": unit("testacct"), f"{available}/other.conf": unit("otheracct"),
                  "etc/passwd": "root:x:0:0:root:/:/bin/slopsh\ntestacct:x:1234:1234::/:/bin/slopsh\n"
                                "otheracct:x:1235:1235::/:/bin/slopsh\n",
                  "etc/group": "root:x:0:\ntestacct:x:1234:\notheracct:x:1235:\n",
                  f"{available}/test.conf": "exec = /bin/slopsh\narg = /test\nafter = logger worker other\n",
                  "test": script}) as vm:
        vm.until("script-ends")
        parts = {}
        for part in vm.log.decode(errors="replace").split("[test] == ")[1:]:
            name, text = part.split("\r\n", 1)
            parts[name] = {key: value for key, _, value in
                           (line.removeprefix("[test] ").partition("=") for line in text.split("\r\n"))}
        def pid(name):
            return int(parts[name]["pid"])
        for name in ("begin", "gone", "gone-and-wrong", "repaired-start", "both", "back-start", "changed"):
            check(pid(name) > 0, f"{name}: the service does not run")
        check(pid("begin") == pid("gone") == pid("gone-and-wrong") and pid("back-start") == pid("changed"),
              "a reload has replaced the process")
        for name, reason in (("gone-and-wrong", "user 'testacct' does not exist"),
                             ("both", "user 'otheracct' does not exist"),
                             ("changed", "user 'otheracct' has other IDs or groups now")):
            check(reason in parts[name].get("reason", ""), f"{name}: {parts[name].get('reason')}")
        for name in ("gone-and-wrong-start", "changed-start"):
            check(pid(name) == 0, f"{name}: the service was started without its account")


# Stands for the login of slopuser, which the SDK's image does not have. The real one asks for the password.
LOGIN = """#!/bin/slopsh
echo "login-of $1"
trap '' TERM
while read -r line; do eval "$line"; done
"""
NO_LOGIN = "slopinit: no login service works"


def getty(command, more=""):
    return ("exec = /bin/slopsh\narg = -c\n"
            f"arg = {command}\nrestart = always\nrestart_delay = 0\nconsole = interactive\nstop_timeout = 1\n{more}")


def rescue_login():
    """If the files of all logins are wrong, root can log in and repair them."""
    unit = f"{SERVICES}/available/getty.conf"
    with Machine({unit: getty("echo getty-runs; sleep 600", "restrat = no\n"), "bin/login": LOGIN}) as vm:
        vm.until(NO_LOGIN)
        vm.until("login-of root")
        vm.type("slopctl reload; slopctl list")
        at = vm.until("rescue-login-ttyS0\trunning\tenabled")
        vm.type(f"grep -v -F restrat /{unit} >/tmp/new; cat /tmp/new >/{unit}; slopctl reload")
        at = vm.until("getty-runs", at)
        vm.type("echo still-$((40 + 2))")
        vm.quiet(4)
        check(b"still-42" not in vm.log, "the rescue login still reads from the terminal")
        check(b"login-of" not in vm.log[at:], "the rescue login comes back beside the real one")


def rescue_login_consoles():
    """Every console with such a login says why. PID 1's own messages are only on the last one, here the screen."""
    with Machine({f"{SERVICES}/available/getty.conf": getty("echo getty-runs; sleep 600", "restrat = no\n"),
                  "bin/login": LOGIN}, append="console=tty1") as vm:
        at = vm.until(NO_LOGIN + "; log in as root here")
        vm.until("login-of root", at)


def rescue_login_program():
    """So it is if the program of the login ends again and again, but not before some tries."""
    with Machine({f"{SERVICES}/available/getty.conf": getty("echo getty-fails; exit 1"),
                  "bin/login": LOGIN}) as vm:
        at = vm.until(NO_LOGIN)
        check(vm.log.count(b"getty-fails") == 8, f"{vm.log.count(b'getty-fails')} tries")
        vm.until("login-of root")
        vm.quiet(3)
        check(b"getty-fails" not in vm.log[at:], "the broken login takes the terminal again")


def no_rescue_login():
    """No rescue login beside a login that works, or in a system that is meant to have none."""
    wrong = {f"{SERVICES}/available/wrong.conf": getty("true", "restrat = no\n"), "bin/login": LOGIN}
    with Machine({f"{SERVICES}/available/getty.conf": getty("echo getty-runs; sleep 600"), **wrong}) as vm:
        vm.until("getty-runs")
        vm.quiet(2)
        check(NO_LOGIN.encode() not in vm.log, "a rescue login beside one that works")
    with Machine({"bin/login": LOGIN}) as vm:
        vm.until("script-runs")
        vm.quiet(2)
        check(NO_LOGIN.encode() not in vm.log, "a rescue login although none is configured")


def orphans():
    """What users do fills neither the journal nor the screen: no line for each orphan."""
    with Machine({"test": "i=0\nwhile [ $i -lt 40 ]; do (true &); i=$((i + 1)); done\nsleep 1\n"
                          "ps -e | grep -F -c true || true\necho script-ends\nsleep 600\n"}) as vm:
        vm.until("script-ends")
        check(b"[test] 0\r\n" in vm.log, "the orphans are still there")
        check(b"orphan" not in vm.log, "a line for an orphan")


def console_lines():
    """From the first interactive service to the shutdown no line of slopinit gets onto the console."""
    with Machine({f"{SERVICES}/available/getty.conf": getty("echo getty-runs; read line; echo got-$line; exit 1",
                                                              "after = logger\n"),
                  f"{SERVICES}/available/broken.conf": "exec = bin/false\n",
                  "test": "slopctl start test\nslopctl reload\n(true &)\necho script-ends\nsleep 600\n",
                  f"{SERVICES}/available/test.conf": "exec = /bin/slopsh\narg = /test\nafter = getty\n"
                 }) as vm:
        vm.until("broken.conf:1: exec must be an absolute path")
        at = vm.until("getty-runs")
        vm.until("script-ends", at)
        vm.type("one")
        at = vm.until("got-one", at)
        at = vm.until("getty-runs", at)
        vm.quiet(1)
        begin = vm.log.index(b"getty-runs")
        check(b"slopinit: started logger" in vm.log[:begin], "no lines before the first interactive service")
        check(b"slopinit: " not in vm.log[begin:], "a line of slopinit in the interactive service")
        vm.qmp("system_powerdown")
        vm.until_end()
        for line in ("slopinit: poweroff: stopping services", "slopinit: powering off"):
            check(line.encode() in vm.log[at:], f"no line '{line}' at the end")


CASES = [console_lines, orphans, power_button, power_key, power_button_in_waits, endless_oneshot, kept_identity, rescue_login,
         rescue_login_consoles, rescue_login_program, no_rescue_login]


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
