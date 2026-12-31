# slopinit tests

Shared rules, deadlines and quality gates: [TESTING.md](https://github.com/Slopinux/slopinux/blob/main/docs/TESTING.md). Statements that cite
STATUS.md for a result from before 2026-12-22 mean [STATUS-ARCHIVE.md](https://github.com/Slopinux/slopinux/blob/main/docs/STATUS-ARCHIVE.md).

`slopinit-test-run`, `logfwd-test-run` and `slopinit-control-test` test only the sources in `slopinit/`.
None of them runs `slopinit` itself, which is PID 1; `make run-tests` does. No suite here builds the program
of the recipe: `make release` packages GCC's program and only fetches the recipe (D-274). **So before a
release, build the recipe with the packages that it asks for and boot the result as PID 1**, with
`SLOPCC` and `SLOPLIBC` as the `payload` of these packages:

```sh
make release
work=$PWD/build/recipe-boot
source=$work/build/src/slopinit-$(sed -n 's/^RELEASE_VERSION *:= *//p' settings.mk)
mkdir -p "$work/deps" "$source"
ln -s "$SLOPCC" "$work/deps/slopcc"
ln -s "$SLOPLIBC" "$work/deps/sloplibc"
cp --parents LICENSE slopinit/*.[ch] slopinit/include/slopinit.h sloplogd/include/sloplogd.h \
    "$source"
sed "s,/deps/,$work/deps/,g; s,/build/src/,$work/build/src/," build/release/recipe/build.sh |
    DESTDIR=$work sh
cp "$work/bin/slopinit" build/bin/slopinit
make --old-file="$PWD/build/.audit-slopinit" run-tests
make clean
```

`--old-file` makes `make` take that program as it is. Without the `make clean` at the end the next release
would contain it.

The program of the QEMU suites below, `tests/slopinit-selftest/selftest.c`, runs slopinit with `slopctl`,
`sloplogd`, `sloplog` and others. They stay in `Slopinux/slopinux` (see the end).

- `make run-tests` boots Slopinux in QEMU with this build as PID 1; in Slopinux/slopinux
  `make run-test-sdk` runs the first of them. `tests/slopinit/boot.sl` checks the mounts, `slopinit-control-test` (the next
  item), a `notify` unit that says it is ready and one that does not, the restart after a failure,
  `requires` and `after`, that a stopped service has no process, and the reason in the answers for wrong
  files and failed starts, with the older `slopctl` of the SDK, and that a mistake in the file of a running
  unit does not stop it at a reload. Units with an unknown name or a circle in `after` must start, and a
  reload with more than 64 files must change nothing. A restart must start again what it stopped. Two services show when the pause before a restart grows. `tests/slopinit/reboot.sl` sends the
  kept `REBOOT`, and the machine must restart. `run-test-ubsan` is `boot.sl` again with `slopinit-ubsan` as
  PID 1, where undefined behaviour ends in a kernel panic.
- `make logfwd-test-run` (part of `make check`) runs the journal client against a logger in Python. For bursts it
  supervises a real process: a logger that is slow for a moment must get every line. With one that
  hangs, one that crawls and one that is not there for six seconds, the process must wait about two seconds and
  only once, and the beginning, the end and the note must arrive.
- `make run-test-machine` (part of `make run-tests`, `scripts/tests/machine-test.py`) boots one image for each
  case that needs more than a script in the machine. `machine-test.py PROGRAM CASE` runs one of them.
  `console_lines`: slopinit writes on the console before the first interactive service and at the shutdown,
  and not between them.
  `orphans`: forty orphans are reaped without a line about them.
  `power_button` and `power_key`: the machine switches off, but only after the services have been stopped, and
  other keys do nothing. `power_button_in_waits`: also during an endless start and in a busy rescue shell.
  `endless_oneshot`: the boot goes on without a `oneshot` that never ends, and what requires it starts later, but not
  what was disabled while it waited. `kept_identity`: a service whose file is wrong goes on, but starts again only
  with an account that is there and is the same.
  `rescue_login`, `rescue_login_program` and `no_rescue_login`: root can log in and repair the files when no
  login service works, and only then. A script stands for `login`, which the SDK's image does not have.
- `boot-test-slopinit` and `run-test-ubsan` stop a service that writes 128 KiB
  to each output pipe after SIGTERM before creating its state marker.
  `run-test-queued-reboot` queues separate REBOOT and START clients while
  PID 1 waits for a oneshot. Require both requests, no start of the stalled
  unit and a kernel reboot.
- `run-test-cad-frozen` puts `/dev/console` on tty1 and reads progress
  on ttyS0. Require a successful console write before QEMU sends Ctrl-S;
  a non-blocking write can see EAGAIN during boot logging. The guest
  then verifies that output would
  block, sends 32 lines through PID 1 and requires a STATUS reply.
  Ctrl-Alt-Del must then deliver SIGTERM to the service with output still
  stopped and restart the kernel, without a Ctrl-Q.
- `run-test-cad-second` and `run-test-cad-held` use QEMU's USB keyboard
  so Linux repeats Delete during a two-second hold. The SIGTERM handler
  checks that immediate restart is disabled one second into the hold.
  `second` waits for it to become enabled after release, then a separate
  press must restart the kernel within ten seconds during a 60-second stop.
  `held` sets a 750 ms first repeat delay with KDKBDREP and writes a file
  from the handler. `run-test-cad-slow` uses that delay with an immediate
  save, so sync starts before the first repeat. Both limit writes to
  1 KiB/s, then lift the limit, require the normal reboot message and
  read the file on the next boot.
- `run-test-cad-unsaved` writes a file to a disk and starts the shutdown at once. As soon as PID 1 says that
  Ctrl-Alt-Del restarts at once, a second press does so during a 60-second stop. The next boot must read the file.
- `run-test-cad-sync` keeps the disk throttled after the logger stops.
  A new press must restart the kernel within ten seconds without the
  final message that PID 1 prints after sync.
- `run-test-cad-quiet` sends another SIGINT during a stop and samples the
  kernel setting in the guest: off after 410 ms and on after 710 ms.
  `run-test-cad-rescue` requires an emergency restart before SIGKILL
  while a rescue job ignores SIGTERM.
- `run-test-cad-boot` interrupts a boot oneshot and rejects the start of
  the next unit. `run-test-cad-pair` queues SIGTERM and SIGINT from the
  oneshot and requires poweroff. `run-test-cad-deps` makes a provider
  fail during an unrelated stop. Its dependent must receive SIGTERM
  before that stop finishes.
- `run-test-cad-reboot` and `run-test-cad-poweroff` start shutdown via
  `slopctl` and require a keyboard restart during the same long stop.
- `run-test-cad` checks the kernel setting and a SIGINT reboot. While PID 1
  waits for a oneshot, that unit queues START for another oneshot with no
  start timeout and sends SIGINT. Starting the queued unit fails the test.
  `run-test-cad-disk`
  uses `mke2fs` to make a temporary ext4 disk, writes a file in rescue mode,
  and starts a foreground script that announces readiness and waits for input.
  Only then does QEMU send Ctrl-Alt-Del. Before the SIGINT reboot message,
  PID 1 must report stopping and reaping rescue processes, with a positive
  count and no wait failure or SIGKILL timeout. The test reads the serial log through
  EOF, rejects an early return from `read` and requires `reboot: Restarting system`.
  A panic or poweroff fails the test even on a zero QEMU exit status.
  A second boot reads the saved file.
- `slopinit-control-test` runs as root in a booted Slopinux and sends PID 1 the requests of
  `tests/slopinit/control-messages.c` without `slopctl`. It checks the answer and the effect on a unit. As a
  `notify` unit it sends the kept `READY=1`. The list is only ever added to: every later version must
  understand these messages (D-266).

- Stage 6 #8 adds readiness, reload and `enable --now` coverage. On the host,
  `slopinit-test-run` parses `type = notify` and
  `ready_timeout` (default, explicit, duplicate, wrong-type and invalid values), checks
  `console = interactive` on notify, parses the display workstream's `tty` key
  (`tty1`/`tty63`/`ttyS0` valid; `tty0`, `tty64`, `ttyS4`, `ttyS00`, empty, duplicate
  and `tty` without `console = interactive` rejected; a changed tty is a definition
  change; two enabled interactive units with the same explicit tty are rejected while
  a disabled duplicate or two different ttys are allowed, D-124), compares definitions
  field by field (including user/group names, uid/gid, home, shell and supplementary
  groups), and checks the reload group-snapshot reconciliation: a running unit with a
  valid list keeps it when the new lookup fails for a reason other than `E2BIG` (the
  named pass is restricted to that unit, the callback receives the `FILE:LINE` reason,
  and both full and named plans are unchanged), while `E2BIG`, a changed user or gid
  and a stopped unit keep the failure and still plan a restart. The guest changes only
  a membership, verifies the replacement's `Groups:` after exec, reorders the group
  lines and checks the pid and sorted groups are kept, and writes a malformed unrelated
  group line to check a no-group unit keeps its pid and group list, logs the reason,
  and restarts with the kept snapshot after repair. The host also exercises
  the pure reconciliation plan: new/newly enabled → start, disabled/removed → stop,
  changed running → restart, unchanged → untouched, changed stopped → definition only,
  dependent cascades, and `RELOAD NAME` for unchanged/start/restart/disabled/unknown.
  Since #59 it also drives the required-unit recursion of `supervise_start_unit_with`
  through a fake start function (nothing forks): a `requires` loop whose cycle flags
  are clear and a self-requiring unit fail without starting anything, and a chain of
  64 required units (the table limit) starts deepest first. A unit the depth limit
  fails takes its running dependents down, even when they sit after a loop in the
  table, and a failure cascade crosses a `requires` loop and still fails a diamond of
  dependents once each (D-079). `slop_write_all`, which slopctl and sloplog use to send
  requests (#60), is in sloplibc and tested there
  ([its tests](https://github.com/Slopinux/slopinux/blob/main/docs/sloplibc/TESTING.md), D-266).
  `libc-test-socket` checks `getsockopt(SO_PEERCRED)` on an accepted Unix connection.
  `run-test-slopinit` and its four variants additionally check: a notify unit that sends
  `READY=1` reaches running; a notify unit that never sends is killed after
  `ready_timeout` and failed; the readiness socket is mode 0600 owned by the unit's
  uid/gid and removed on stop; a readiness message from a process outside the unit's
  session is rejected; full reload starts/stops/restarts and lists actions while leaving
  unchanged units with their pid and stopping a removed running unit; `RELOAD NAME`
  rejects disabled and unknown names; identity reload changes restart a running unit
  with the resolved uid/gid/home/shell and supplementary groups while reordering the
  group lines leaves it unchanged, and a malformed unrelated group line keeps a running
  unit's pid and logs the lookup reason;
  a required unit that fails after starting stops and fails its dependent while PID 1
  keeps serving; and `slopctl enable --now` (both argument orders) enables and starts
  while an unknown name fails. The no-journal image keeps its own three-unit config and
  skips the normal-mode checks.
- `make run-test-slopinit` — boot slopinit and run the end-to-end service, journal,
  orphan, stop-timeout, oneshot start-timeout, busy-output drain, per-service identity
  (uid/gid/groups, passwd environment, root-only file denied, no root regain, missing
  user/group units fail) and poweroff checks, plus the slopsh `-c`, kernel shebang and
  text pipeline tests against real slopbox commands. The journal checks also kill
  `sloplogd` mid-run and start the `outage` oneshot while PID 1 waits to restart it
  (`restart_delay = 2` in the test logger unit); after the restarted daemon answers,
  the queued record and the overflow drop note must be in the journal (#163).
- Every boot with a journal also sends the kept requests, with the code of `slopinit-control-test`.
  `POWEROFF` and `REBOOT` end the `-nolog` and the `-reboot` boot. The kept answers are in
  [slopctl's suite](https://github.com/Slopinux/slopinux/blob/main/docs/slopctl/TESTING.md).
- `make run-test-slopinit-reboot` / `-sigterm` / `-sigint` — the same boot with a
  `REBOOT` request, SIGTERM poweroff or SIGINT reboot ending. In the SIGTERM boot the
  selftest first leaves PID 1 waiting for `notify-hang` (`ready_timeout = 3600`), so the
  poweroff must interrupt a start wait (D-061); `scripts/run-qemu.sh`
  accepts `EXPECT=poweroff|reboot` and records it in the report. Every slopinit
  runner target also sets `UNEXPECTED_PATTERN="slopinit: umount "` so any shutdown
  unmount failure fails the suite (#161; D-172).
- `make run-test-slopinit-nolog` — the slopinit boot without the `sloplogd` binary
  (see above).
- `make run-test-slopinit-ubsan` (in Slopinux/slopinux, part of `run-tests` there) — the slopinit self-test image
  rebuilt with `slopinit-ubsan`, `slopctl-ubsan`, `sloplogd-ubsan`, `slopbox-ubsan` and
  `slopsh-ubsan`; it must print the normal `slopinit-selftest: PASS` banner,
  power off and show no kernel panic or UBSan trap (D-056).

## Suites that stay in Slopinux/slopinux

They run it with programs of other components, from `slopinit-selftest/` and `tests/slopinit-selftest/`
(D-274). Until the images there take the published `slopinit` package, they build the copy of these files in
that repository, which nobody edits any more. **So no test there sees a change that is made here**, and the
boots here do not cover the full service and journal integration. Before the release of a changed
program, run `run-test-slopinit` with its variants and `journal-chain-test` in a checkout of
Slopinux/slopinux with `slopinit/` and `tests/slopinit/` from here copied over its own. The package has no
UBSan build (D-249).

| Suite | Needs |
|---|---|
| `run-test-slopinit` and its variants, described above; `slopinit-initramfs-test` | eight components and the self-test |
| `journal-chain-test`, `journal-chain-test-ubsan` | `sloplogd`, `sloplog` and `logfwd-test` (D-273) |
| the login, network, graphics, Stage 6 and Stage 10 suites | the images |
| `slopinit-test-slopcc`, `logfwd-test-slopcc`, `run-test-slopinit-slopcc`, `run-test-slopinit-ubsan-slopcc` | `slopcc` |
