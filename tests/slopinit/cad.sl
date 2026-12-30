# The kernel delivers SIGINT with CAD disabled. Require the clean shutdown
# message from PID 1 as well as an actual reboot.
set -eu
[ "$(cat /proc/sys/kernel/ctrl-alt-del)" = 0 ]
units=/etc/slop/services/available
cat >"$units/stall.conf" <<'END'
exec = /bin/sleep
arg = 300
type = oneshot
start_timeout = 0
END
cat >"$units/cad.conf" <<'END'
exec = /bin/slopinit-control-test
arg = cad
type = oneshot
END
slopctl reload
slopctl start cad || true
sleep 30
exit 1
