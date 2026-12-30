"""Send Ctrl-Alt-Del during a busy rescue shell, then boot the same data disk."""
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


def check_cleanup(log):
    rescue = log.split(b"\ncad-ready\r\n", 1)[1].split(b"slopinit: SIGINT: reboot", 1)[0]
    if (b"slopinit: rescue: stopping the processes" not in rescue or
            not re.search(rb"slopinit: rescue: [1-9][0-9]* leftover process\(es\) ended", rescue) or
            b"ms after SIGKILL" in rescue or b"waitpid failed" in rescue):
        raise RuntimeError(f"rescue cleanup incomplete before reboot: {rescue[-1000:]!r}")


def boot(args, first):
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
                # PID 1 prints "rebooting" before reboot(2). Drain through
                # EOF: with -no-reboot, even panic=1 can exit QEMU with 0.
                tail, _ = vm.communicate(timeout=30)
                log.extend(tail)
                if (vm.returncode != 0 or b"Kernel panic" in log or b"cad-ended" in log or
                        b"reboot: Power down" in log or
                        b"reboot: Restarting system" not in log):
                    raise RuntimeError(f"expected clean reboot: {log[-1000:]!r}")
            else:
                expect(b"\nsaved\r\n")
        finally:
            vm.kill()


def main():
    build, kernel = sys.argv[1:]
    accel = subprocess.check_output(["sdk/qemu-accel.sh"], text=True).split()[0]
    with tempfile.TemporaryDirectory(dir=build) as temp:
        tree = Path(temp, "tree")
        tree.mkdir()
        # Only the foreground child can announce readiness. Keep it waiting
        # on serial input; the keyboard event goes to QEMU's monitor instead.
        (tree / "cad-job").write_text("echo cad-ready\nread line\necho cad-ended\n")
        shutil.copy(Path(build, "bin/slopinit"), tree / "init")
        overlay = Path(temp, "init.cpio")
        subprocess.run([sys.executable, "sdk/mkcpio.py", tree, overlay], check=True)
        Path(temp, "image").write_bytes(Path("sdk/image/base.cpio").read_bytes() + overlay.read_bytes())
        kernel = Path(kernel).resolve()
        os.chdir(temp)
        subprocess.run(["mke2fs", "-q", "-t", "ext4", "disk", "32M"], check=True)
        args = ["qemu-system-x86_64", "-accel", accel, "-m", "256M", "-display", "none",
                "-serial", "stdio", "-monitor", "unix:monitor,server=on,wait=off", "-nic", "none",
                "-no-reboot", "-kernel", kernel, "-initrd", "image", "-append",
                "console=ttyS0 panic=1 slop.rescue", "-drive", "file=disk,format=raw,if=virtio"]
        boot(args, True)
        boot(args, False)
        print("cad-disk: PASS (keyboard restart in rescue, saved data survived)")


if __name__ == "__main__":
    main()
