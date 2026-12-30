# The first control client requests reboot. PID 1 must not synchronously
# start the second client's unlimited oneshot before entering shutdown.
set -eu
units=/etc/slop/services/available
cat >"$units/stall.conf" <<'END'
exec = /bin/sleep
arg = 300
type = oneshot
start_timeout = 0
END
cat >"$units/queue-reboot.conf" <<'END'
exec = /bin/slopinit-control-test
arg = queue-reboot
type = oneshot
console = yes
END
slopctl reload
slopctl start queue-reboot
sleep 300
exit 1
