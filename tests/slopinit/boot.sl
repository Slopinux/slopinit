# Boot test of slopinit: this build is PID 1 of a booted Slopinux, and this script its service `test`
# (D-240). The units below are written here; slopctl, slopsh and slopbox are the SDK's.
set -eu

units=/etc/slop/services/available

fail() {
    echo "boot.sl: $*"
    exit 1
}

[ "$(cat /proc/sys/kernel/ctrl-alt-del)" = 0 ] || fail "Ctrl-Alt-Del bypasses PID 1"

# Wait until the file has the lines.
has() {
    tries=0
    until [ "$(cat "$1" 2>/dev/null)" = "$2" ]; do
        tries=$((tries + 1))
        [ "$tries" -lt 30 ] || fail "$1 has '$(cat "$1" 2>&1)' and not '$2'"
        sleep 1
    done
}

# Wait until the unit has the state.
state() {
    tries=0
    until slopctl status "$1" | grep -q -F "state=$2"; do
        tries=$((tries + 1))
        [ "$tries" -lt 30 ] || fail "$1 is not $2: $(slopctl status "$1")"
        sleep 1
    done
}

[ "$(cat /proc/1/comm)" = init ] || fail "PID 1 is $(cat /proc/1/comm)"
for place in /proc /sys /dev /run /tmp; do
    grep -q -F " $place " /proc/mounts || fail "$place is not mounted"
done

cat >"$units/now-unit.conf" <<'END'
description = Disabled service for the slopctl enable --now test
exec = /bin/sleep
arg = 3600
type = simple
restart = no
stop_timeout = 1
console = no
END
cat >"$units/stop-output.conf" <<'END'
exec = /bin/slopinit-control-test
arg = stop-output
type = notify
restart = no
stop_timeout = 2
console = no
END
cat >"$units/ready.conf" <<'END'
description = Says that it is ready
exec = /bin/slopinit-control-test
arg = ready
type = notify
ready_timeout = 20
restart = no
stop_timeout = 1
END
cat >"$units/silent.conf" <<'END'
description = Never says that it is ready
exec = /bin/sleep
arg = 3600
type = notify
ready_timeout = 1
restart = no
stop_timeout = 1
END
cat >"$units/again.conf" <<'END'
description = Fails, and is started again
exec = /bin/slopsh
arg = /tmp/again.sl
type = simple
restart = on-failure
restart_delay = 1
END
cat >"$units/first.conf" <<'END'
description = What the next one needs
exec = /bin/slopsh
arg = /tmp/first.sl
type = oneshot
restart = no
END
cat >"$units/second.conf" <<'END'
description = Needs the one before
exec = /bin/slopsh
arg = /tmp/second.sl
type = oneshot
restart = no
requires = first
after = first
END
echo 'echo run >>/tmp/again; [ "$(grep -c run /tmp/again)" -ge 3 ]' >/tmp/again.sl
echo 'echo first >>/tmp/order' >/tmp/first.sl
echo 'echo second >>/tmp/order' >/tmp/second.sl
slopctl reload >/tmp/reload || fail "reload: $(cat /tmp/reload)"

slopinit-control-test || fail "a kept request"

slopctl start stop-output
slopctl stop stop-output
[ -f /tmp/stop-saved ] || fail "blocked on stdout or stderr during stop"

slopctl start ready
state ready running
if slopctl start silent; then
    fail "a unit that never says that it is ready was started"
fi
state silent failed

slopctl start again || true
has /tmp/again "run
run
run"
state again exited

slopctl start second
has /tmp/order "first
second"

# What slopinit starts gets its signals: sleep ends with SIGTERM.
slopctl start now-unit
pid=$(slopctl status now-unit | grep -F pid= | cut -d = -f 2)
[ -d "/proc/$pid" ] || fail "now-unit has no process $pid"
slopctl stop now-unit
state now-unit stopped
[ ! -d "/proc/$pid" ] || fail "the process $pid of now-unit is still there"

# What is wrong with a service, in the words of slopinit: the answers to START, STATUS and RELOAD.
refused() {
    if said=$(slopctl start "$1" 2>&1); then
        fail "$1 was started"
    fi
    [ "$said" = "slopctl: cannot start $1: $2" ] || fail "start $1 says '$said'"
    slopctl status "$1" | grep -q -F "reason=$2" || fail "the reason of $1: $(slopctl status "$1")"
}
printf 'exec = /bin/true\nrestrat = no\n' >"$units/typo.conf"
printf 'exec = /bin/true\ntype = simpel\n' >"$units/type.conf"
printf 'exec = /bin/true\nrequires = nowhere\n' >"$units/needs.conf"
printf 'exec = /bin/slopsh\narg = -c\narg = exit 3\ntype = oneshot\n' >"$units/three.conf"
printf 'exec = /bin/true\nrequires = three\nafter = three\n' >"$units/after-three.conf"
printf 'exec = /bin/nothing-here\ntype = oneshot\n' >"$units/absent.conf"
printf 'exec = /bin/sleep\narg = 60\ntype = oneshot\nstart_timeout = 1\n' >"$units/slow.conf"
slopctl reload >/tmp/reload || fail "reload with wrong files that are not enabled: $(cat /tmp/reload)"
grep -q -F "typo	unchanged	$units/typo.conf:2: unknown key 'restrat'" /tmp/reload ||
    fail "reload does not say what is wrong: $(cat /tmp/reload)"
refused typo "$units/typo.conf:2: unknown key 'restrat'"
refused type "$units/type.conf:2: type must be simple, oneshot or notify"
refused needs "needs: requires refers to unknown service 'nowhere'"
refused three "ended with status 3"
refused after-three "the required unit 'three' cannot be started: ended with status 3"
refused absent "/bin/nothing-here: status 127, maybe because it could not be started"
refused slow "start timed out after 1000 ms, killed"
state typo failed
if slopctl status now-unit | grep -q -F reason=; then
    fail "a reason although nothing is wrong: $(slopctl status now-unit)"
fi

# A mistake in the file of a running service must not stop it.
printf 'exec = /bin/sleep\narg = 3600\nstop_timeout = 1\n' >"$units/session.conf"
slopctl reload >/tmp/reload
slopctl enable --now session
pid=$(slopctl status session | grep -F pid=)
says() {
    slopctl reload ${3+"$3"} >/tmp/reload || true
    grep -q -F "session	$1$2" /tmp/reload || fail "reload does not say '$1$2': $(cat /tmp/reload)"
}
echo 'restrat = no' >>"$units/session.conf"
mistake="	$units/session.conf:4: unknown key 'restrat'; the old definition stays in force"
says failed "$mistake" session
says failed "$mistake"
[ "$(slopctl status session | grep -F pid=)" = "$pid" ] || fail "a wrong file stops the service"
state session running
slopctl status session | grep -q -F "reason=$units/session.conf:4:" || fail "no reason: $(slopctl status session)"
printf 'exec = /bin/sleep\narg = 3600\nstop_timeout = 1\n' >"$units/session.conf"
says unchanged ""
[ "$(slopctl status session | grep -F pid=)" = "$pid" ] || fail "the repaired file stops the service"
rm "$units/session.conf" "$units/typo.conf"
says stopped "	it has no file any more"
grep -q -F "typo	removed" /tmp/reload || fail "typo is not removed: $(cat /tmp/reload)"
rm /etc/slop/services/enabled/session.conf

# `after` is only an order, so mistakes in it are warnings: an unknown service, and a circle.
printf 'exec = /bin/sleep\narg = 3600\nstop_timeout = 1\nafter = nowhere\n' >"$units/lost.conf"
printf 'exec = /bin/sleep\narg = 3600\nstop_timeout = 1\nafter = lost\n' >"$units/round.conf"
slopctl reload >/tmp/reload
slopctl start lost || fail "an unknown name in after stops a service"
echo 'after = round' >>"$units/lost.conf"
slopctl reload >/tmp/reload
grep -q -F "lost	stopped	warning: " /tmp/reload || fail "no warning: $(cat /tmp/reload)"
slopctl start lost || fail "a circle stops a service"
slopctl start round || fail "a circle stops a service"
slopctl stop lost
slopctl stop round
i=0
while [ "$i" -lt 70 ]; do
    echo 'exec = /bin/true' >"$units/x$i.conf"
    i=$((i + 1))
done
if said=$(slopctl reload 2>&1); then
    fail "reload with too many files: $said"
fi
case $said in
    "slopctl: nothing is changed: there are "*) ;;
    *) fail "reload with too many files says '$said'" ;;
esac
rm "$units"/x*.conf

# The pause before a restart grows only while a service ends too soon, and then also with
# restart_delay = 0. Without a pause `quick` would be started thousands of times here.
printf 'exec = /bin/slopsh\narg = -c\narg = echo run >>/tmp/good; sleep 2\nrestart = always\n' >"$units/good.conf"
printf 'exec = /bin/slopsh\narg = -c\narg = echo run >>/tmp/quick\nrestart = always\nrestart_delay = 0\nconsole = no\n' \
    >"$units/quick.conf"
slopctl reload >/tmp/reload
slopctl start good
slopctl start quick
sleep 14
slopctl stop quick
slopctl stop good
[ "$(grep -c run /tmp/good)" -ge 5 ] || fail "good runs lengthen the pause: $(grep -c run /tmp/good) in 14 s"
[ "$(grep -c run /tmp/quick)" -le 10 ] || fail "$(grep -c run /tmp/quick) starts in 14 s"
[ "$(grep -c run /tmp/quick)" -ge 5 ] || fail "only $(grep -c run /tmp/quick) starts in 14 s"

# A restart also starts again what it stopped because it requires the service, and nothing else.
printf 'exec = /bin/sleep\narg = 3600\nstop_timeout = 1\n' >"$units/low.conf"
printf 'exec = /bin/sleep\narg = 3600\nstop_timeout = 1\nrequires = low\n' >"$units/middle.conf"
printf 'exec = /bin/sleep\narg = 3600\nstop_timeout = 1\nrequires = middle\n' >"$units/high.conf"
printf 'exec = /bin/sleep\narg = 3600\nstop_timeout = 1\nrequires = low\n' >"$units/idle.conf"
slopctl reload >/tmp/reload
slopctl start high
high=$(slopctl status high | grep -F pid=)
slopctl restart low || fail "restart low"
state low running
state middle running
state high running
state idle stopped
[ "$(slopctl status high | grep -F pid=)" != "$high" ] || fail "high kept its process without what it requires"
slopctl stop low
state high stopped
