# slopinit

The first process of [Slopinux](https://github.com/Slopinux/slopinux). It mounts the kernel's file
systems, starts the services in the order of their dependencies, restarts them, sends what they print to
the journal, and shuts the system down. slopinit is written from scratch in C and needs only the Linux
kernel.

Press Ctrl-Alt-Del once to stop services, sync the filesystems and restart.
If shutdown hangs, release the keys, wait at least half a second and
press Ctrl-Alt-Del to force a restart. This also works during a shutdown
started by `slopctl reboot` or `slopctl poweroff`. PID 1 checks that
Delete and keypad Delete are up before enabling this shortcut. If it
cannot verify the keyboard state through evdev, shutdown continues
with the shortcut disabled. **A forced restart can lose pending writes.**

A service is described in a file in `/etc/slop/services/available/`; `slopctl` starts and stops
services. [slopinit/include/slopinit.h](slopinit/include/slopinit.h) is the protocol for that, and the one with
which a service says that it is ready. It only grows: other repositories pin the header at a release, and
an older one must keep working. So slopinit is released before a `slopctl` that uses something new.
`sloplogd.header` pins the protocol of the journal, which belongs to
[sloplogd](https://github.com/Slopinux/sloplogd).

The power button is the same as `slopctl poweroff`: the services end and the files are written first.

slopinit writes what it does on the console until the first service with `console = interactive`, such as a
login, starts there, and again from the shutdown on. In between it is in the journal: `sloplog -u slopinit`.

If mistakes in the service files leave no login, slopinit asks for root's password on each console. Repair
the files there and type `slopctl reload`.

[docs/slopinit/DECISIONS.md](docs/slopinit/DECISIONS.md) describes the services and how they are
supervised, and [docs/slopinit/STATUS.md](docs/slopinit/STATUS.md) what is missing. The package has only
the program: an image has a copy of it as `/init`. The services of the Slopinux images belong to
`Slopinux/slopinux`, which also tests slopinit in them.

[CONTRIBUTING.md](CONTRIBUTING.md) says how to build, test and release it.
