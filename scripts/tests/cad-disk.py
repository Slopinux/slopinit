"""Exercise Ctrl-Alt-Del in rescue, on a stopped console and during shutdown."""
import os
from pathlib import Path
import re
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time

SLOW_STOP = ("second", "reboot", "poweroff", "quiet")
USB_DISK = ("held", "slow", "sync")
USB = ("second", "unsaved", *USB_DISK)
UNITS = ("boot", "pair", "deps")


def check_cleanup(log):
    rescue = log.split(b"\ncad-ready\r\n", 1)[1].split(b"slopinit: SIGINT: reboot", 1)[0]
    if (b"slopinit: rescue: stopping the processes" not in rescue or
            not re.search(rb"slopinit: rescue: [1-9][0-9]* leftover process\(es\) ended", rescue) or
            b"ms after SIGKILL" in rescue or b"waitpid failed" in rescue):
        raise RuntimeError(f"rescue cleanup incomplete before reboot: {rescue[-1000:]!r}")


def boot(args, mode):
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as vm:
        log = bytearray()

        def expect(text, timeout=90):
            deadline = time.monotonic() + timeout
            while text not in log:
                left = deadline - time.monotonic()
                if left <= 0 or not select.select([vm.stdout], [], [], left)[0]:
                    raise RuntimeError(f"timeout waiting for {text!r}: {log[-1000:]!r}")
                data = os.read(vm.stdout.fileno(), 4096)
                if not data:
                    raise RuntimeError(f"early VM exit: {log[-1000:]!r}")
                log.extend(data)

        try:
            if mode in UNITS:
                if mode == "boot":
                    expect(b"[test] starting-oneshot")
                    with socket.socket(socket.AF_UNIX) as monitor:
                        monitor.connect("monitor")
                        monitor.sendall(b"sendkey ctrl-alt-delete\n")
                        expect(b"shutdown requested while starting")
                    expect(b"slopinit: rebooting")
                    check_restart(vm, log)
                    if b"slopinit: started result" in log or b"late-start" in log:
                        raise RuntimeError(f"boot continued after SIGINT: {log[-1200:]!r}")
                elif mode == "pair":
                    expect(b"[test] pair-sent")
                    expect(b"shutdown requested while starting")
                    expect(b"slopinit: SIGTERM: poweroff")
                    expect(b"slopinit: powering off")
                    tail, _ = vm.communicate(timeout=15)
                    log.extend(tail)
                    if (vm.returncode or b"reboot: Power down" not in log or
                            b"Kernel panic" in log or b"Restarting system" in log):
                        raise RuntimeError(f"expected poweroff: {log[-1200:]!r}")
                else:
                    expect(b"[test] stopping-independent")
                    expect(b"slopinit: a failed")
                    expect(b"[b] client-TERM")
                    expect(b"[test] independent-finished")
                    check_restart(vm, log)
                    if (log.index(b"[b] client-TERM") > log.index(b"[test] independent-finished")
                            or b"client-still-running" in log):
                        raise RuntimeError(f"dependent outlived its provider: {log[-1500:]!r}")
                return
            if mode == "rescue":
                expect(b"slopsh$ ")
                vm.stdin.write(b"/bin/slopsh /cad-job\r")
                vm.stdin.flush()
                expect(b"\ncad-ready\r\n")
                with socket.socket(socket.AF_UNIX) as monitor:
                    monitor.connect("monitor")
                    monitor.sendall(b"sendkey ctrl-alt-delete\n")
                    expect(b"slopinit: rescue: stopping the processes", 10)
                    expect(b"rescue-armed:1", 10)
                    monitor.sendall(b"sendkey ctrl-alt-delete\n")
                    check_emergency(vm, log)
                return
            if mode in SLOW_STOP or mode in USB:
                if mode in USB:
                    expect(b"[test] slow-ready")
                else:
                    request = "reboot" if mode == "quiet" else mode
                    expect(f"slopinit: control command '{request.upper()}'".encode())
                with socket.socket(socket.AF_UNIX) as monitor:
                    monitor.connect("monitor")
                    if mode in USB:
                        if mode in USB_DISK:
                            # Start throttling before SIGTERM so even a fast
                            # handler leaves sync busy during the first repeat.
                            monitor.sendall(b"block_set_io_throttle data 0 0 1024 0 0 0\n")
                        # Linux repeats USB Delete while held. QEMU's PS/2
                        # sendkey alone produces only a single press.
                        monitor.sendall(b"sendkey ctrl-alt-delete 2000\n")
                        expect(b"slopinit: SIGINT: reboot", 15)
                    command = b"poweroff" if mode == "poweroff" else b"reboot"
                    expect(b"slopinit: " + command + b": stopping services", 15)
                    expect(b"[test] slow-stopping", 15)
                    if mode in USB and mode != "slow":
                        expect(b"[test] held-setting:0", 10)
                    if mode in USB_DISK:
                        expect(b"[test] state-written", 10)
                        expect(b"slopinit: logger stopped", 10)
                        try:
                            # The first sync of the shutdown holds the emergency restart back for 3 s.
                            vm.wait(timeout=4 if mode == "sync" else 2)
                        except subprocess.TimeoutExpired:
                            pass
                        else:
                            raise RuntimeError("restart before releasing the disk throttle")
                        if mode == "sync":
                            monitor.sendall(b"sendkey ctrl-alt-delete\n")
                            check_emergency(vm, log)
                            return
                        monitor.sendall(b"block_set_io_throttle data 0 0 0 0 0 0\n")
                        expect(b"slopinit: rebooting", 15)
                        check_restart(vm, log)
                        return
                    if mode == "quiet":
                        expect(b"[test] quiet-interval-ok", 10)
                    else:
                        expect(b"[test] emergency-setting:1", 10)
                        expect(b"slopinit: Ctrl-Alt-Del now restarts at once", 10)
                    monitor.sendall(b"sendkey ctrl-alt-delete\n")
                    check_emergency(vm, log)
                return
            if mode == "frozen":
                expect(b"tty-ready")
                with socket.socket(socket.AF_UNIX) as monitor:
                    monitor.connect("monitor")
                    monitor.sendall(b"sendkey ctrl-s\n")
                    expect(b"tty-frozen", 10)
                    expect(b"control-ok", 10)
                    monitor.sendall(b"sendkey ctrl-alt-delete\n")
                    expect(b"term-frozen", 15)
                check_restart(vm, log)
                return
            first = mode == "save"
            expect(b"slopsh$ ")
            vm.stdin.write(b"mkdir /mnt && mount -t ext4 /dev/vda /mnt && " +
                           (b"echo saved > /mnt/data && /bin/slopsh /cad-job\r" if first
                            else b"cat /mnt/data && exit\r"))
            vm.stdin.flush()
            if first:
                expect(b"\ncad-ready\r\n")
                with socket.socket(socket.AF_UNIX) as monitor:
                    monitor.connect("monitor")
                    monitor.sendall(b"sendkey ctrl-alt-delete\n")
                    expect(b"slopinit: SIGINT: reboot", 25)
                    check_cleanup(log)
                    expect(b"slopinit: rebooting", 25)
                check_restart(vm, log)
            else:
                expect(b"\nsaved\r\n")
        finally:
            vm.kill()


def check_restart(vm, log, timeout=30):
    # Drain through EOF: with -no-reboot even panic=1 can exit QEMU with 0.
    tail, _ = vm.communicate(timeout=timeout)
    log.extend(tail)
    if (vm.returncode != 0 or b"Kernel panic" in log or b"cad-ended" in log or
            b"reboot: Power down" in log or b"reboot: Restarting system" not in log):
        raise RuntimeError(f"expected clean reboot: {log[-1000:]!r}")


def check_emergency(vm, log):
    check_restart(vm, log, timeout=10)
    if b"slopinit: rebooting" in log or b"sending SIGKILL" in log:
        raise RuntimeError(f"expected emergency restart: {log[-1000:]!r}")


def unit_case(tree, mode):
    units = tree / "etc/slop/services"
    (units / "available").mkdir(parents=True)
    (units / "enabled").mkdir()

    def service(name, script, options):
        (tree / name).write_text(script + "\n")
        (units / "available" / f"{name}.conf").write_text(
            f"exec = /bin/slopsh\narg = /{name}\nrestart = no\nstop_timeout = 7\n{options}\n")
        if name not in ("test", "result"):
            (units / "enabled" / f"{name}.conf").symlink_to(f"../available/{name}.conf")

    if mode == "deps":
        service("a", "until [ -e /shutdown ]; do sleep 1; done\ntouch /failing\nexit 1",
                "after = logger")
        service("b", "trap 'echo client-TERM; exit 0' TERM\ntouch /ready\n"
                "until [ -e /failing ]; do sleep 1; done\nsleep 1\necho client-still-running\nsleep 20",
                "requires = a")
        service("test", "trap 'echo stopping-independent; touch /shutdown; sleep 4; "
                "echo independent-finished; exit 0' TERM\nuntil [ -e /ready ]; do sleep 1; done\n"
                "slopctl reboot\nsleep 20", "after = b")
        service("result", "exit 0", "after = test")
    else:
        start = ("exec /bin/slopinit-control-test pair" if mode == "pair"
                 else "echo starting-oneshot\nsleep 30")
        service("test", start, "after = logger\ntype = oneshot\nstart_timeout = 0")
        service("result", "echo late-start\nsleep 30", "after = test")


def main():
    build, kernel = sys.argv[1:3]
    mode = sys.argv[3] if len(sys.argv) > 3 else "disk"
    accel = subprocess.check_output(["sdk/qemu-accel.sh"], text=True).split()[0]
    with tempfile.TemporaryDirectory(dir=build) as temp:
        tree = Path(temp, "tree")
        tree.mkdir()
        shutil.copy(Path(build, "bin/slopinit"), tree / "init")
        if mode in ("frozen", "held", "slow", "sync", "quiet", "pair"):
            (tree / "bin").mkdir()
            shutil.copy(Path(build, "bin/slopinit-control-test"), tree / "bin")
        if mode in UNITS:
            unit_case(tree, mode)
        elif mode == "rescue":
            (tree / "cad-job").write_text(
                "trap '' TERM HUP INT\necho cad-ready\n"
                "until [ \"$(cat /proc/sys/kernel/ctrl-alt-del)\" = 1 ]; do sleep 1; done\n"
                "echo rescue-armed:1 >/dev/ttyS0\nsleep 30\n")
        elif mode in SLOW_STOP or mode in USB:
            units = tree / "etc/slop/services/available"
            units.mkdir(parents=True)
            (units / "test.conf").write_text("exec = /bin/slopsh\narg = /test\n"
                                             "after = logger\nstop_timeout = 60\n")
            setting = "$(cat /proc/sys/kernel/ctrl-alt-del)"
            stop = "echo slow-stopping; "
            if mode in USB:
                start = "until grep -q 'USB Keyboard' /proc/bus/input/devices; do sleep 1; done\n"
                if mode in USB_DISK or mode == "unsaved":
                    start += "mkdir /mnt && mount -t ext4 /dev/vda /mnt || exit 1\n"
                if mode in USB_DISK:
                    # The first sync of the shutdown must find nothing: at 1 KiB/s it would hold the handler up.
                    start += "/bin/slopinit-control-test sync || exit 1\n"
                if mode == "unsaved":
                    start += "echo saved >/mnt/data || exit 1\n"
                if mode in ("slow", "held"):
                    start += "/bin/slopinit-control-test slow-repeat || exit 1\n"
                start += "echo slow-ready"
                if mode != "slow":
                    stop += f"sleep 1; echo held-setting:{setting}; "
            elif mode == "quiet":
                start = "slopctl reboot"
            else:
                start = f"slopctl {mode}"
            if mode in USB_DISK:
                stop += "echo saved >/mnt/data && echo state-written; "
            elif mode == "quiet":
                stop += "/bin/slopinit-control-test quiet; sleep 60; "
            else:
                stop += f"sleep 2; echo emergency-setting:{setting}; sleep 60; "
            (tree / "test").write_text(f"trap '{stop}exit 0' TERM\n{start}\nsleep 300\n")
        elif mode == "frozen":
            (tree / "test").write_text("exec /bin/slopinit-control-test frozen 2>/dev/ttyS0\n")
        elif mode == "disk":
            # Only the foreground child can announce readiness. Keep it waiting
            # on serial input; the keyboard event goes to QEMU's monitor instead.
            (tree / "cad-job").write_text("echo cad-ready\nread line\necho cad-ended\n")
        else:
            raise ValueError(f"unknown Ctrl-Alt-Del test: {mode}")
        overlay = Path(temp, "init.cpio")
        subprocess.run([sys.executable, "sdk/mkcpio.py", tree, overlay], check=True)
        Path(temp, "image").write_bytes(Path("sdk/image/base.cpio").read_bytes() + overlay.read_bytes())
        kernel = Path(kernel).resolve()
        os.chdir(temp)
        args = ["qemu-system-x86_64", "-accel", accel, "-m", "256M", "-display", "none",
                "-serial", "stdio", "-monitor", "unix:monitor,server=on,wait=off", "-nic", "none",
                "-no-reboot", "-kernel", kernel, "-initrd", "image"]
        if mode in USB:
            args += ["-device", "qemu-xhci", "-device", "usb-kbd"]
        args.append("-append")
        if mode in UNITS or mode == "rescue":
            append = "console=ttyS0 panic=1" + (" slop.rescue" if mode == "rescue" else "")
            boot(args + [append], mode)
            print(f"cad-{mode}: PASS")
            return
        if mode in SLOW_STOP:
            boot(args + ["console=ttyS0 panic=1"], mode)
            print(f"cad-{mode}: PASS (emergency restart during stop)")
            return
        if mode == "frozen":
            boot(args + ["console=ttyS0 console=tty1 panic=1"], mode)
            print("cad-frozen: PASS (Ctrl-S, control reply, SIGTERM and keyboard restart)")
            return
        # Without lazy_itable_init=0 the kernel goes on writing the inode tables after the mount.
        subprocess.run(["mke2fs", "-q", "-t", "ext4", "-E", "lazy_itable_init=0,lazy_journal_init=0", "disk", "32M"],
                       check=True)
        disk = ["-drive", "file=disk,format=raw,if=virtio,id=data"]
        rescue = args + ["console=ttyS0 panic=1 slop.rescue"] + disk
        if mode in USB_DISK or mode == "unsaved":
            boot(args + ["console=ttyS0 panic=1"] + disk, mode)
            if mode == "sync":
                print("cad-sync: PASS (emergency restart during throttled sync)")
                return
        else:
            boot(rescue, "save")
        boot(rescue, "read")
        print(f"cad-{mode}: PASS (keyboard restart, saved data survived)")


if __name__ == "__main__":
    main()
