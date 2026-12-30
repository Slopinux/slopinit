# slopinit decisions

Decisions that apply only to slopinit and its client slopctl. A new one takes the next number
`slopinit-NNN`, beginning with 001. Those with a number `D-NNN` were made in Slopinux/slopinux; the rules and
the index of these are in
[docs/DECISIONS.md](https://github.com/Slopinux/slopinux/blob/main/docs/DECISIONS.md).

---

## D-225 — Non-blocking readiness peer processing in PID 1

**Date:** 2026-12-20 (#133).

- **Problem:** `supervise_notify_event` accepted peers in an unbounded loop and
  blocked in `read`/`poll` on each peer, so a unit's trickling connect to its
  private readiness socket could pin PID 1 and delay signals, timers, reaping
  and shutdown.
- **Choice:** retain at most one accepted peer and its partial message per
  service in `struct service` (migrated like `notify_fd` on reload). Each
  dispatch accepts one connection or does one non-blocking read; the outer
  poll loop services signals, deadlines and other services. A message crossing
  `ready_timeout` is never accepted as readiness and partial peers are closed on
  timeout/close. The 4096-byte bound and credential/session checks are kept.
- **Tests:** `run-test-slopinit` uses a notify unit sending `REA` then waiting
  past the one-second deadline before `DY=1`; the old blocking code marked it
  ready, while the fixed loop fails it at `ready_timeout`. Regular QEMU and host
  suites plus SIGTERM pass.

## D-019 — slopinit architecture and Stage 3 scope

- **Date:** 2026-12-03 · **Status:** accepted (owner); readiness, `enable --now` and
  on-disk journal are superseded by D-045 (Stage 6 #7/#8). Socket activation, targets
  and cgroups remain deferred.
- **Problem:** Stage 2 is complete (#8, transcendental maths, D-018); Stage 3 starts
  now. slopinit must be light and fast like runit but offer convenient
  service management and a journal like systemd, without systemd's monolithic scope or
  compatibility with any existing init system.
- **Choices:**
  - **Ordering:** Stage 3 starts after Stage 2 #8 completed.
  - **PID 1 does only PID-1 work and supervision:** mounts, console, environment, orphan
    reaping, `SIGCHLD`/`SIGTERM`/`SIGINT` through `signalfd` plus `poll` (no async signal
    handlers), service supervision, the control socket, bounded log forwarding and
    shutdown. It does not store the journal, manage devices, cgroups, D-Bus, targets,
    socket activation or networking.
  - **Separate tools:** `slopctl` is the control client. `sloplogd` is a separate journal
    daemon started and supervised as an ordinary service; `sloplog` queries it. If
    `sloplogd` is absent or dies, PID 1 keeps console logging and a bounded buffer, and
    never blocks. **2026-12-17 (#287):** cap each service's queued frames at
    16 KiB within the existing 64 KiB FIFO. This fits three maximum-sized
    frames and stops a single writer from taking the whole queue. Track names,
    not PIDs or unit pointers, across restart and reload; charge the full frame
    through its last send or discard. Keep only 64 unit slots plus PID 1 and
    count refusals when full. When a frame does not fit its service's share or
    the queue, try one non-blocking flush and recheck before dropping, so an
    ordinary single-service burst larger than 16 KiB still passes while
    `sloplogd` is healthy. The loss note names the services whose records were
    dropped, as a bounded list plus an `other` total when the table is full.
    This is a burst cap, not guaranteed delivery: several busy units or a long
    outage can still exhaust the shared queue.
  - **Units:** one `key = value` file per service. Definitions live in
    `/etc/slop/services/available/<name>.conf`; an enabled service has a symlink in
    `/etc/slop/services/enabled/<name>.conf` pointing at `../available/<name>.conf`.
    `slopctl enable/disable` creates or removes that symlink through PID 1, which validates
    the target. The format follows the SSI configuration convention.
  - **First-version scope:** `simple` and `oneshot` service types, `restart =
    no|on-failure|always` (`oneshot` accepts only `no`), `restart_delay`,
    `stop_timeout`, `start_timeout` (oneshot default 30 s, 0 disables), `after` and
    `requires`.
    `slopctl` offers `list`, `status`, `start`, `stop`, `restart`, `enable`, `disable`,
    `poweroff` and `reboot`. Readiness notification (`READY=1`) and `enable --now` are
    now Stage 6 #8 (D-045); socket activation and targets remain deferred.
  - **Journal:** a bounded in-memory ring (512 records, about 2 MiB) with service, stream, pid and
    timestamp. `sloplog` supports service filtering, the last N records and follow mode.
    On-disk persistence arrives with the Stage 6 root image and journal (D-045, D-046);
    the old "Stage 9" is today's Stage 10 after D-032. The wire protocol is
    line-oriented headers plus a raw payload; no binary structures are exposed to other
    components.
  - **Security:** control and journal sockets live under `/run/slop/`, mode 0600, owned
    by root. Services run as root until Stage 6 introduces users. No listener on the
    network.
- **Why:** supervision belongs in PID 1 because it already owns child reaping and
  shutdown; putting it in a second manager would add IPC and a failure mode without
  reducing PID 1's responsibilities. Moving the journal out keeps PID 1 small and makes
  the log store restartable and independently testable. Plain text units and protocols
  are easy to audit and fit the project's SSI conventions. `signalfd` avoids hand-written
  signal-return assembly and the usual handler races.
- **Consequences:** there is no systemd compatibility, no cgroups, no per-service
  supervisor processes and no persistent journal yet. A crashing `sloplogd` loses the
  current ring; only the bounded in-PID-1 buffer can be replayed after it returns.
  A service tree is stopped through its process group (`SIGTERM`, then `SIGKILL` after
  `stop_timeout`), not a cgroup.

## D-025 — `console = interactive` units and the `make run-slopsh` image

- **Date:** 2026-12-03 · **Status:** implemented.
- **Problem:** The owner asked for `make run-slopsh`: boot Slopinux into an
  interactive slopsh. slopinit gave every service `/dev/null` as stdin and journal
  pipes as stdout/stderr, so no service could talk to a person on the console.
- **Options:** (a) slopsh as `/init`: no mounts, no reaping, and exiting the shell
  panics the kernel. (b) A getty/login program: Stage 6 work, not needed to get a
  prompt. (c) A slopinit unit setting that hands a service the console.
- **Choice:** (c). `console` accepts `interactive` besides `yes`/`no`, for `simple`
  units only (boot waits for a oneshot, so an interactive oneshot would hold PID 1).
  The child, already a new session leader, opens the tty behind the console
  (`/sys/class/tty/console/active`, falling back to `/dev/console`) without
  `O_NOCTTY` and uses it for fds 0–2; Linux never makes `/dev/console` itself a
  controlling terminal. PID 1 keeps opening the console with `O_NOCTTY`, so
  terminal signals reach only the service's session. Output is not journaled.
  `config/slop/services-shell` enables `logger` and a `shell` unit
  (`/bin/slopsh`, `restart = always`, `restart_delay = 1`); `make run-slopsh` boots
  it interactively, and `run-test-slopsh` drives the same image through the serial
  console from `scripts/tests/slopsh-console-test.py`.
- **Consequences:** Ctrl-C at the prompt ends the shell along with the foreground
  command (Phase 1 slopsh has no signal handling, see docs/slopsh/README.md); slopinit starts a
  fresh shell after one second, so the session recovers. `exit` and Ctrl-D also
  give a fresh prompt; `slopctl poweroff` (or QEMU's Ctrl-A X) ends the VM. The
  shell runs as root, like every unit (per-service users are later work).
  *Update 2026-12-04 (D-030):* slopsh now has job control, so Ctrl-C ends only the
  foreground command and the shell keeps running; the `shell` unit sets
  `stop_timeout = 1` because an interactive shell ignores SIGTERM.

## D-050 — Per-service users in slopinit units

- **Date:** 2026-12-05 · **Status:** implemented (Stage 6 #4).
- **Problem:** a unit must be able to run as an unprivileged account without weakening
  PID 1 or silently falling back to root when the account database is missing or
  malformed. The unit parser, the child setup and the environment all need a defined
  contract, and the host parser tests must not depend on a writable `/etc`.
- **Choices:**
  - Add `user = NAME` and optional `group = NAME` keys. Names use the same syntax as the
    identity database parser (D-047): 1–256 bytes of letters, digits, `.`, `_` or `-`,
    not starting with `.` or `-`, not `.`/`..`. `group` without `user` is rejected;
    `user = root` is allowed only when written explicitly.
  - Resolve both names with `getpwnam`/`getgrnam` while the unit is loaded, before PID 1
    forks anything. Missing or malformed entries mark the unit `config_error` and
    `failed`; the diagnostic names the file, key and errno. The resolved UID, GID, home
    and shell are copied into the unit because the libc lookups return static storage.
    Without `group`, the GID is the passwd entry's primary GID. A database change while
    PID 1 runs needs the Stage 6 #8 reload; this version fixes the IDs at load.
  - In the forked child, just before `execve`, set `HOME`, `USER`, `LOGNAME` and `SHELL`
    from the passwd entry, then call `setgroups` with the load-time supplementary group
    snapshot, `setgid(gid)` and `setuid(uid)`. *(Amended by D-052: PID 1 resolves the
    checked snapshot at load; the child no longer calls `initgroups`.)* Any failure
    writes a diagnostic to stderr and exits 127; the parent sees the failure and marks
    only that unit failed. There is no root fallback. `PATH`, `TERM` and `PWD` stay as
    PID 1 set them unless the unit overrides them through the environment it inherits.
  - The normal self-test image carries a fixed test `/etc/passwd` and `/etc/group`
    (uid/gid 1000 plus a supplementary group) and a mode-0600 root-only file. A oneshot
    reports its IDs, groups, environment and the denied reads; a second account is in
    256 supplementary groups so the checked group-list lookup fails with `E2BIG`, and
    the selftest checks that the child reports the saved failure before `exec` while
    only its unit fails. Units naming a missing user or group are also failed while PID 1
    keeps serving the control socket. These are test fixtures, not the Stage 6 #9
    account database.
  - Services without `user` keep the previous root behaviour; this item does not make
    root implicit for a unit that names an account.
- **Why:** resolving at load keeps all privileged database access in PID 1's
  single-threaded startup path, makes a missing account a visible configuration failure
  instead of a runtime fork storm, and lets the host parser tests exercise the same code
  on the host's read-only `/etc`. Dropping in the child preserves fork/exec semantics:
  PID 1 never changes its own identity, and a failed drop cannot leave a service running
  as root.
- **Consequences:** a user or group edited after boot is not re-read until `slopctl
  reload` exists (#8). Home and shell longer than 511 bytes fail the unit instead of being
  truncated. The self-test image's test accounts are fixed for reproducibility; the real
  persistent database arrives with #9. Setuid capability checks are performed by the
  kernel; the service test proves the resulting process cannot `setuid(0)` or read a
  root-only file.

## slopinit-001 — Ctrl-Alt-Del also interrupts rescue (2026-12-30)

With the kernel's immediate reboot disabled, PID 1 must handle SIGINT even
when the rescue shell is busy. Check the pending set while reaping with
`WNOHANG` at the rescue polling interval. During bounded cleanup, read
signalfd and remember the shutdown request for the normal sync and reboot
path. This changes D-077 for SIGINT only; SIGTERM still waits for shell exit.

Once PID 1 reads a shutdown request it proceeds directly to shutdown.
After signalfd consumes SIGINT a later synchronous START in the same poll
batch cannot see it in `sigpending` and could wait indefinitely.
During each stop wait, poll the service output pipes instead of sleeping.
The bounded reads let SIGTERM handlers finish logging before saving data
without dispatching more control requests or starting new services.

Ctrl-S can stop the primary tty while PID 1 is writing to it. Use a
non-blocking console for PID 1, including its early boot messages, with
one 500 ms wait budget shared by its own messages and service output
during a burst. Once that budget runs out, omit console output that
would block. Keep forwarding to the journal and attempt a non-blocking
flush before stopping the logger. Interactive services and rescue still
open their own blocking tty descriptors.

The emergency restart policy is superseded by slopinit-010.

## slopinit-010 — Distinguish a held Ctrl-Alt-Del from an emergency restart (2026-12-30)

Linux sends SIGINT for each repeat and no signal on release. Arming
immediate restart on the first SIGINT let the first repeat bypass sync.
Instead, during **every** shutdown, including `slopctl reboot` and
`slopctl poweroff`, read signalfd during stop waits.
The original 500 ms quiet interval alone missed keyboards with slower
repeats. See slopinit-011 for the additional release check.
Once armed, Ctrl-Alt-Del can interrupt shutdown and lose pending writes.

If services finish before the quiet interval ends, a child in the same
mount namespace unmounts and syncs while PID 1 keeps reading signals.
This lets sync start even with a key stuck down and still allows an
emergency restart if the disk stalls. PID 1 waits for that child before
the normal reboot. If fork fails or the child fails, PID 1 does the work
itself; in this fallback a blocked sync can prevent arming.

## slopinit-011 — Verify Delete release before enabling emergency restart (2026-12-30)

A keyboard with a 750 ms initial delay can still be held at the end of
the 500 ms interval. Keep the interval from slopinit-010 and reset it
on each SIGINT, including a quick second press. Before enabling immediate
restart, check the current state of Delete and keypad Delete on every
capable evdev device and check again for pending SIGINT. Retain the
`/dev/input` directory descriptor across the lazy detach of `/dev`.
This needs no input event history. With no keyboard or an incomplete
scan, retry while shutdown continues. Apply this during rescue cleanup too.

If SIGTERM and SIGINT are both pending, poweroff takes priority. A
pending shutdown ends the boot start loop before the next unit. During
shutdown, suppress restarts but keep D-052 failure propagation for units
that exit before their own stop request. Nested stops continue to service
the keyboard and never restart a stop already in progress.

## slopinit-012 — The shutdown begins with a sync, and the emergency restart waits for it (2026-12-31)

When a service needs long to stop, people press Ctrl-Alt-Del again. That restart is immediate on purpose
(slopinit-010), but nothing had been written to the disk by then: in the second test of the ISOs, files of the last
seconds were there afterwards, but empty.

A child of PID 1 calls `sync()` as soon as a shutdown begins. PID 1 does not wait for it and stops the services
as before. The immediate restart is enabled only when that child has ended, or after 3 seconds: a disk that hangs must
not take the emergency restart away. When it is enabled, PID 1 says so on the console.

What services write while they stop is still lost if somebody restarts at once. A sync after each stopped service
would cover some of it, but can make every shutdown slower.

## D-052 — Service readiness, reload reconciliation and required-unit failure policy

- **Date:** 2026-12-05 · **Status:** implemented (Stage 6 #8).
- **Problem:** Stage 3 deferred readiness notification, reload and `enable --now`; it also
  left a required unit that fails after boot with its dependents still running. A unit has
  to be able to declare itself ready without a sleep, `slopctl` has to reconcile changed
  unit files without rebooting, and a failed requirement must not leave orphaned
  dependents or take PID 1 down.
- **Choices:**
  - **Notify units.** `type = notify` is a long-running service (like `simple`) that
    reaches `running` only after it sends `READY=1`. PID 1 creates a per-unit Unix stream
    socket at `/run/slop/notify/<name>.sock`, mode 0600, owned by the unit's uid/gid, and
    passes the path as `NOTIFY_SOCKET`. `ready_timeout` defaults to 30 s and `0` disables
    the deadline (consistent with `start_timeout = 0`). *(Amended by D-061: `0` is now
    rejected and a pending SIGTERM/SIGINT ends any start wait.)* Any other line in the message is
    ignored; the unit is ready when a line is exactly `READY=1` (a trailing `\r` is
    accepted).
  - **Socket directory.** `/run/slop/notify` is root-owned mode 0711 rather than 0700.
    A non-root service must be able to traverse the directory to reach its own
    service-owned socket; 0711 keeps the directory unlistable. This supersedes the 0700
    note in the first draft of ARCHITECTURE.md §7.
  - **Peer check.** The socket's 0600 mode and ownership separate unprivileged units.
    Root-run units share uid 0, so PID 1 also checks `SO_PEERCRED` and the peer's session
    ID from `/proc/<pid>/stat`: it must equal the unit's session leader pid (the service
    is started with `setsid`). A process in another unit's session is rejected and logged.
    This is what stops one notify unit from reporting readiness for another before Stage 6
    #4 gives units their own users.
  - **Timeout.** A missed deadline kills the unit's process group, marks the unit failed
    and does not apply its restart policy; its running dependents are stopped and failed.
    A notify unit that exits before `READY=1` follows its normal restart policy.
  - **Reload.** `RELOAD` re-reads `available/` and `enabled/` and reconciles by unit name:
    a new or newly enabled unit is started; a removed or newly disabled unit is stopped;
    a running unit whose definition changed is restarted; an unchanged unit keeps its pid,
    pipes, timers and readiness socket. A changed definition of a stopped unit only
    updates the table. Comparing definitions covers description, exec/args, type,
    restart/delay/deadlines, workdir, console, after/requires, parse/cycle validity,
    user/group names, resolved uid/gid, home, shell and the supplementary group
    snapshot (primary gid first, the remaining entries sorted, so reordering
    `/etc/group` does not restart a unit); it ignores enabled/state/pid. Amending
    D-050, PID 1 resolves the checked group list at load; the child applies that
    exact snapshot with `setgroups` or reports the saved lookup failure before exec
    (including E2BIG), so only that unit fails. On reload, if the new group-list
    lookup fails for a reason other than E2BIG while the running unit has the same
    user and primary gid and a valid list, the fresh definition keeps the running
    list, the unit plans `unchanged`, the process is left running and PID 1 logs the
    lookup failure reason (`FILE:LINE` when available); boot failures, a changed
    user or gid and E2BIG remain per-unit failures. The list is read only at load
    and reload: `slopctl restart` uses the snapshot already in the table and does
    not pick up `/etc/group` membership changes, so an administrator removing a
    membership must use `reload`.
  - **Dependent cascade.** When a running required unit is stopped or restarted by reload,
    its active dependents (transitively, via `requires`) are stopped and restarted too, in
    reverse dependency order; if the requirement was disabled or removed they are stopped
    and left stopped. Reload never starts a disabled required unit implicitly; an enabled
    unit whose requirement is unavailable is marked `failed`.
  - **`RELOAD NAME`.** Restricts reconciliation to that one unit and rejects an unknown or
    disabled name. It does not cascade to dependents: the named unit alone is stopped and
    restarted, so an operator can restart one service without a wider outage.
  - **Response.** The body lists one line per unit, `name<TAB>started|stopped|restarted|
    unchanged|failed`, including removed units when they had to be stopped.
  - **Required-unit failure after start.** When a unit ends in `failed` (non-zero or
    killed), or a `simple` unit exits cleanly with `restart = no`, PID 1 stops every
    active transitive dependent (`requires`) deepest first, marks each `failed` and does
    not restart it. A unit that is restarting, stopping on purpose or stopping because of
    shutdown does not trigger the cascade. PID 1 keeps running and serving control.
    Oneshot failure propagates the same way if a dependent had already been started.
  - **`enable --now`.** `slopctl enable --now NAME` (also accepted after the name) enables
    the symlink and immediately starts the unit through the control protocol
    (`ENABLE NAME NOW`). A start failure leaves the unit enabled and reports an error.
- **Why:** stream sockets give PID 1 a trustworthy peer identity, which is needed while
  all services still run as root; the session check is cheap and testable. Reconciling by
  name with an explicit per-unit action list is simpler than a generation counter and lets
  the QEMU test assert exactly what happened. Restarting dependents of a restarted
  requirement preserves the `requires` invariant; `RELOAD NAME` stays a narrow operator
  action. The failure cascade keeps the "required means required" promise from boot time
  after boot.
- **Consequences:** `/run/slop/notify` joins the runtime layout; `slopinit-test` covers
  parsing, definition equality, the kept group snapshot after a failed lookup and the
  pure reconciliation plan; the QEMU suite covers readiness, timeout, cross-unit
  rejection, full and named reload, changed identities and group membership, required-unit
  failure and `enable --now`. Notify timeouts are final until an operator acts; a service
  that is slow to start should raise `ready_timeout`. Reload is best-effort: a failed
  start is reported as `failed` and is not retried automatically. Socket activation,
  targets and cgroups remain out of scope (D-045).

## D-061 — A shutdown request interrupts a start wait; `ready_timeout` must be at least 1 s

- **Date:** 2026-12-05 · **Status:** accepted; amends D-052 (`ready_timeout = 0`).
- **Problem:** PID 1 starts `notify` and `oneshot` units synchronously and reads its
  signalfd only in the main loop. While it waits, it serves neither `slopctl` nor
  SIGTERM/SIGINT. D-052 let `ready_timeout = 0` mean "no deadline", so a notify unit
  that never sent `READY=1` blocked poweroff, reboot and `slopctl` forever. With any
  timeout, a shutdown still waited the timeout out (up to 3600 s).
- **Choice:**
  1. Both start waits check `sigpending()` (new in sloplibc). If SIGTERM or SIGINT is
     pending, the starting unit is killed (SIGKILL to its process group), reaped for up
     to 2 s, marked failed and not restarted. The wait returns, and the main loop then
     reads the signal and shuts down.
  2. `ready_timeout` must be 1–3600 s; `0` is a configuration error.
     `start_timeout = 0` (oneshot, pre-existing) keeps its meaning. Rule 1 now prevents
     it from blocking a shutdown.
- **Why:** a shutdown must always work. A fully asynchronous start would also keep
  `slopctl` responsive, but it changes the whole start path. This fix is small and
  closes the unbounded case.
- **Consequences:** `slopctl` is still not served during a start wait (bounded by the
  unit's timeout, except `start_timeout = 0`). `slopctl poweroff/reboot` sent during a
  wait still queues behind it; SIGTERM/SIGINT do not. The SIGTERM QEMU suite now sends
  SIGTERM while PID 1 waits for `notify-hang` (`ready_timeout = 3600`). It failed before
  the fix (QEMU did not exit within 150 s) and passes after it.

## D-079 — Required-unit depth limit and shared request writes in slopctl/sloplog

- **Date:** 2026-12-05, amended 2026-12-06 after the PR #90 review · **Status:** implemented (#59, #60).
- **Problem:**
  - #59: the depth guard in `start_requirements()` was never counted, so a `requires` loop not marked by cycle detection would recurse until PID 1's stack overflowed. Today no such loop reaches this code: `service_order()` runs at boot and after every reload and marks every unit in a cycle, or depending on one, and `supervise_start_unit()` refuses those. The guard is the second line of defence if that ever changes.
  - #60: slopctl and sloplog sent requests with a single `write()` and reported a stale `errno` on a short write.
- **Options considered:**
  - For #59: thread a depth through a static helper with a limit, or detect loops with a visited set.
  - For #60: write a local loop in each client, add a new shared helper, or reuse the existing `slop_write_all` in `slopinit/util.c`.
  - For testing #59 without forking: a test-only `#ifdef`, or an injected start function.
- **Choices:**
  - `start_unit_depth()` passes `depth + 1`. The limit is `depth >= SLOP_MAX_SERVICES`: a chain of distinct units ends at depth 63, so reaching 64 is a loop. Every unit on the chain is marked FAILED, the root logs one line ("required units nest deeper than 64, a requires loop; not started") and the start returns -1.
  - Each unit this path marks FAILED also stops its active dependents and marks them failed (`supervise_fail_dependents`), as every other failure does. The first version left them out, because the cascade itself stopped at its own depth guard inside a loop; the PR #90 review asked whether dependents were left behind, and they were (see Evidence). The cascade now marks each unit it enters and enters it at most once, so it crosses a `requires` loop and finishes; its recursion is at most the table size deep, and its depth guard and the "dependent failure cascade too deep" log line are gone. On a loop-free table it stops the same units in the same deepest-first order as before.
  - Reuse `slop_write_all`. slopctl and sloplog link `slopinit/util.o`. `slop_write_all` now sets `errno = EIO` when `write()` returns 0, so callers can always print `errno`. slopctl's stdout output is also written fully, and a failure there exits 1.
  - `supervise_start_unit_with(table, index, with_requires, start)`. `supervise_start_unit` is that function with `supervise_start`. The host test passes a fake that marks the unit running.
- **Why:** these are the smallest changes. They need no new data structure beyond a 64-byte per-cascade mark array, no second full-write loop and no test-only build flavour of `supervise.c`. The control path (`control.c`) is unchanged.
- **Evidence:**
  - 2026-12-05, on the PR #90 branch (emulated setup of D-070): before the fix, `slopinit-test` with a requires loop died with SIGSEGV (status 139); after it the suite passed, including a self-requiring unit and a legitimate 64-unit chain that pins the limit. The `slop_write_all` test forces real short writes (a reader that stops and continues the writer across a 1 MiB pipe stream) and an `EPIPE` after a partial write; both passed in the VM. It proves the loop both clients call; it does not drive the two client binaries into a short write, and the `write()`-returns-0 path is covered by inspection only.
  - 2026-12-06, the review finding, in the test VM: a loop below a restarting unit whose running dependent (and that dependent's own dependent) sits after the loop in the table, and a cascade started below a loop. Before the change `slopinit-test` failed 2 of 137 checks: the dependents of a unit failed by the depth limit stayed running, and the cascade stopped at its depth guard ("dependent failure cascade too deep") before it reached the dependent. After it: PASS, 137 checks, with a diamond of dependents still failed by one cascade.
- **Consequences:**
  - `slop_write_all` and its tests are in `sloplibc` since D-266 (`slopio.h`), so `slopinit/util.o` is linked only into slopinit.
  - A misconfigured loop now fails cleanly instead of crashing PID 1, and its units' dependents fail with it. `service_order()` cycle marking is still the first line of defence.
  - #68 (same change set, no decision needed): the regular and UBSan variants of the slopuser, passwd, slopbox and sloplog suites, and `analyze`/`analyze-test`, no longer share scratch paths, and `passwd-test-run` has its prerequisites. The racing pairs failed 11 of 12 `make -j2` runs before and passed 12 of 12 after (PR #90 branch, 2026-12-05).

## D-124 — `tty` unit key selects a terminal for `console = interactive`

- **Date:** 2026-12-10 · **Status:** implemented (display workstream, phase T).
- **Problem:** D-025 gives every `console = interactive` unit the active console. A
  second, independent terminal (the VGA `tty1` beside the serial `ttyS0`) needs an
  explicit target without changing the serial behaviour.
- **Options:** (a) let `getty` open its TTY argument itself; (b) add a per-unit `tty`
  key; (c) change the kernel's preferred console and run only one interactive session.
- **Choice:** (b). `tty = ttyN` (N 1..63) or `tty = ttySN` (N 0..3) is accepted only
  together with `console = interactive`; the child opens `/dev/<tty>` instead of the
  active console. Without the key the old active-console behaviour is unchanged.
  `tty0` is rejected because it follows the current VT; a leading zero is rejected
  because the device name would not exist. Two enabled interactive units with the same
  explicit `tty` are rejected after loading (the later one fails); a unit without
  `tty` still follows the active console, which cannot be compared at load time. The
  field is part of `service_definition_equal`, so a reload restarts a unit whose
  terminal changed.
- **Why:** PID 1 already creates the child session and owns the controlling-terminal
  setup (D-025). Keeping it there leaves `getty`/`login` unchanged and gives every
  interactive unit the same semantics; letting `getty` open the tty would move a
  security-relevant operation into a program that currently only formats a prompt.
  Explicit terminals also avoid depending on the order of `console=` on the kernel
  command line.
- **Evidence (2026-12-10):** `slopinit-test` PASS, 162 checks, including valid
  `tty1`/`tty63`/`ttyS0`, rejected `tty0`/`tty64`/`ttyS4`/`ttyS00`/empty/duplicate,
  `tty` without `console = interactive`, two enabled units with the same explicit tty,
  a disabled duplicate and two different ttys, and definition equality for a changed
  terminal.
  `run-test-vga` runs a `ttyS0` getty and a `tty1` getty in the same boot, logs in on
  both, and types a command on the VGA console; its 11 checks pass under KVM.
  `run-test-vga-shell` switches the foreground VT to `tty2`, lets the `run-vga` shell
  exit and requires the restart on `tty1`; its 8 checks pass, and three fail when the
  unit's `tty = tty1` is removed (the old `/dev/tty0` behaviour).
- **Consequences:** `ttyS4` and higher serial ports are not accepted until a machine
  needs them; `tty0` is not a stable unit target. Both gettys run as root until login
  drops privileges, exactly like the existing serial getty.

## D-172 — Shutdown detaches `/dev` lazily so PID 1's console does not block it

- **Date:** 2026-12-16 · **Status:** implemented (#161).
- **Problem:** `slopinit` opens `/dev/console` for descriptors 0–2 and keeps it for
  the final shutdown log lines, so `umount2("/dev", 0)` failed with `EBUSY` on every
  boot and logged `slopinit: umount /dev failed: errno 16`.
- **Options:** close or redirect the console descriptors before unmounting `/dev`;
  detach `/dev` lazily with `MNT_DETACH`; ignore and log `EBUSY` on `/dev` as expected.
- **Choice:** detach `/dev` with `MNT_DETACH`; every other mount point keeps a normal
  `umount2(..., 0)` and still reports failures. `scripts/run-qemu.sh` gains the
  test-mode `UNEXPECTED_PATTERN` check, and every slopinit QEMU target sets it to
  `slopinit: umount ` so a regression fails the boot suite.
- **Why:** PID 1 still needs descriptor 1 for the final poweroff/reboot line and a
  failed `reboot(2)` diagnostic. Closing the console descriptors would silence those
  lines and require reopening `/dev/console` just to report an error; detaching
  devtmpfs is the appropriate shutdown operation, and treating `EBUSY` as expected
  would hide a genuine unmount failure on another mount point.
- **Consequences:** `/dev` is lazily detached rather than synchronously unmounted at
  shutdown; its superblock goes away with the last console reference or the reboot.
  `UNEXPECTED_PATTERN` is part of the runner's test-mode interface.

## slopinit-002 — The power button switches the machine off cleanly

- **Date:** 2026-12-30 · **Status:** implemented.
- **Problem:** the kernel reports the power button at `/dev/input`, but nothing read it.
- **Choice:** slopinit opens each `/dev/input/event*` that has `KEY_POWER`: the ACPI button, and keyboards with such a
  key. It looks again whenever `/dev/input` changes. A press becomes SIGTERM to PID 1, so it also ends the start of a
  service that never finishes. In the rescue shell it acts at once, as Ctrl-Alt-Del does (slopinit-001).
- **Keyboards:** slopinit never grabs a device, so the desktop and the consoles still get every key. With
  `EVIOCSMASK` it asks for the power key alone, so PID 1 does not see what is typed.
- **Limits:** no login is needed, as with the switch of the machine. While a program grabs a keyboard, as the desktop
  does, the power key of that keyboard does nothing. The button still works.

## slopinit-003 — A reason for each unit that does not work

- **Date:** 2026-12-30 · **Status:** implemented.
- **Problem:** `slopctl` said only "cannot start NAME", and the journal had only the last of several errors.
- **Choice:** each unit keeps two texts: what is wrong in its file, and why its last start or run failed. Every
  error is logged. `START`, `RESTART` and `ENABLE NOW` add the text to `ERR`, `STATUS` has a last line
  `reason=`, and a line of `RELOAD` a third field. Control characters become `?`.
- **Compatibility:** nothing else in the answers changes, `exit=` stays a wait status. An older `slopctl` prints the new
  parts as they are, and a newer one gets none from an older slopinit.
- **`RELOAD`:** a unit that is enabled and has a wrong file is `failed`. If it is disabled, the reason stands
  behind `unchanged`, because nothing that should run is affected.
- **Changed:** `START` of a `oneshot` that ends with an error is now `ERR`. Before, it was `OK`.

## slopinit-004 — A wrong file does not stop a running unit at a reload

- **Date:** 2026-12-30 · **Status:** implemented; changes D-052.
- **Problem:** `RELOAD` took a file with a mistake for a changed definition. A typing error in the file of a
  login ended the session of the person who made it, and the login did not come back.
- **Choice:** a running unit whose new file is wrong keeps its process and its old definition, also for later
  restarts, until a reload finds a right file. `RELOAD` reports it as `failed` with the reason.
- **Users:** if the new file or the account database gives no valid user or group, the process goes on, but the unit is not
  started again after its end. A service never starts with an identity that cannot be resolved now. Each reload also looks up
  the user and group of the definition that stays, because a mistake in the file can come before its user. If the account is
  gone, or has another UID, GID or list of groups, the unit does not start again until a reload finds it right. A list of
  groups that cannot be read stays, as for a right file (D-052).
- **Repaired files:** an enabled unit that could not start because of its file is started when a reload finds it right.
- **Removed files:** a running unit is `stopped` as before. One without a process is now `removed`, not `unchanged`.

## slopinit-005 — One wrong service file does not take the logins away

- **Date:** 2026-12-30 · **Status:** implemented; changes D-019 and D-079.
- **Problem:** a missing or wrong file of a service that the logins name in `after`, a circle, or too many files kept
  both logins from starting. Only the Live medium could repair that.
- **`after` is only an order.** A name in it that is unknown or invalid is ignored with a warning. In a circle with an
  `after`, the first such wish is ignored, counted from the unit whose name comes first, and the warning shows the
  circle. A circle of nothing but `requires` stays an error of its units. A unit that only comes after them starts.
- **What stays an error:** every other mistake in a file, an unknown `requires`, and a user, group or program that
  does not exist. Such a unit does not start.
- **At most 64 unit files are read:** first those of enabled units, then by name, and not in the order of the directory. The
  message names those that are left out. A reload then changes nothing, because a unit that runs could be among them.
- **A `oneshot` with `start_timeout = 0`** may still run for as long as it likes, but its start holds everything else up
  for only 30 s. Then the boot goes on. Units that require it wait, and start when it has ended well; one that is
  disabled in the meantime does not. `slopctl start`
  returns after the same 30 s, and the unit is `starting`. This changes D-019 and D-061.
- **The rescue login:** if no enabled interactive service works and the service files are to blame, slopinit starts
  `/bin/login root` on each console of the kernel, as a service `rescue-login-TTY`. Each of these consoles
  shows first what happened and what to repair. A login service does not work if it is
  broken, has failed, or has ended with an error within 2 s eight times in a row. A login service that works again takes its terminal back,
  which ends the rescue login there. A system without any interactive service and without errors gets none.
- **Why it asks for a password:** the shell of `slop.rescue` (D-077) asks for none, because whoever can change
  the kernel command line has the machine anyway. The rescue login comes by itself, so without a password a
  mistake in a file would give everybody at the keyboard a root shell. It cannot help if root has no usable password or the account
  files are damaged: then `slop.rescue` or the Live medium is needed.

## slopinit-006 — The pause before a restart

- **Date:** 2026-12-30 · **Status:** implemented.
- **Problem:** the pause doubled with every restart and never went back, also when each run was long. With
  `restart_delay = 0` it stayed 0, and a missing program was started about 1000 times a second.
- **Choice:** a run of at least 2 s is a good one: the next pause is `restart_delay` again. After shorter runs it
  doubles, up to 30 s, or stays at `restart_delay` if that is longer. With `restart_delay = 0` three restarts come at once, then the
  pause grows from 250 ms.
- **Why 2 s:** `login` waits 2 s after a wrong password. So nobody waits longer for the login prompt because of
  mistyped passwords, while a program that cannot run ends within milliseconds.

## slopinit-007 — Lines that ordinary users can cause

- **Date:** 2026-12-30 · **Status:** implemented.
- **Problem:** slopinit wrote a line for every orphan that it reaped. Any user could make thousands of them, which
  pushed older records out of the part of the journal that is only for the system (D-223).
- **Choice:** there is no line about an orphan any more. Lines about the end and the automatic restart of a unit,
  about its start, and about refused readiness messages are limited to 20 in a minute for each unit. One line then says how
  many were left out. The limit is for each unit, so a busy one does not hide another.
- **Not limited:** errors in the files, failed starts, timeouts and what `slopctl` asks for: only root causes them.

## slopinit-008 — Lines of slopinit on the console

- **Date:** 2026-12-30 · **Status:** implemented; changes D-019.
- **Problem:** every `slopctl` command, restart and orphan put a line into the login prompt, the installer's
  question or the program that ran on the console.
- **Choice:** when the first unit with `console = interactive` starts, slopinit stops writing on the console. Its lines
  go to the journal, and what `slopctl` asked for is in the answer. Two things are written again: that no login service
  works (slopinit-005), and everything from the beginning of the shutdown, with a failure of `reboot(2)`.
- **Without a journal** the lines are not shown either: the installer has none, and its question was the worst case. This
  gives up a part of D-019, by which PID 1 always wrote on the console.
- **Not changed:** the output of a unit with `console = yes`, because its file asks for it.

## slopinit-009 — What happens to output that comes faster than the journal takes it

- **Date:** 2026-12-30 · **Status:** implemented; changes the burst rule of D-019.
- **Problem:** what did not fit into a unit's 16 KiB was dropped at once, also with a healthy logger. The last lines,
  usually the error, were the ones that were lost.
- **The unit waits:** if its share is full, slopinit leaves the output in the pipe. When the pipe is full too, the
  unit waits in `write`. slopinit itself never waits: it goes on with everything else, and `poll` tells it
  when the logger takes more. After the end of a process its pipe is read to the end in the same way, up to 256 KiB.
- **For at most 2 s:** then the output is dropped again, until the logger has all that waits of this unit. This holds
  for a logger that is dead, that hangs, and that only crawls. Without the limit, a `sloplog` on a paused
  terminal could stop every service that writes, because `sloplogd` does nothing else while it answers a reader. A
  oneshot with much output could reach its `start_timeout`, and a boot would take as long as the disk is slow.
- **A unit that is being stopped does not wait:** it has only `stop_timeout` to write its last lines and save its
  state (slopinit-001).
- **What is dropped:** the middle. The first 8 KiB of what waits stay, and the newest lines. A note in the journal has the
  number of bytes for each unit.
- **Total:** units use at most 48 of the 64 KiB while they wait, so slopinit's own lines still have a place.
- **At a start, a restart and the shutdown** slopinit gives the logger up to 1 s for what is left of the output from before.
- **With `sloplogd` 0.1.1**, which writes about 100 records a second, a long burst still loses its middle. The version with one
  `fsync` for many records took bursts of 20,000 lines completely.
