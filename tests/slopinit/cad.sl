# The kernel delivers SIGINT with CAD disabled. Require the clean shutdown
# message from PID 1 as well as an actual reboot.
set -eu
[ "$(cat /proc/sys/kernel/ctrl-alt-del)" = 0 ]
kill -INT 1
sleep 30
exit 1
