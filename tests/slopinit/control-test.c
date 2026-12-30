/*
 * slopinit-control-test: sends PID 1 the kept messages of its two protocols, without slopctl, in the
 * boot tests of slopinit (boot.sl and reboot.sl).
 *
 * usage: slopinit-control-test           the kept requests; the exit status is 0 if all is well
 *        slopinit-control-test ready     as a unit with type = notify: say that it is ready, and stay
 *        slopinit-control-test reboot    the kept REBOOT, and wait for the end
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <slopio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "control-messages.h"

static int failures;
static int checks;

static void check(int ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        (void)printf("slopinit-control-test: FAIL: %s\n", what);
    }
}

static void stay(void)
{
    struct timespec hour = { 3600, 0 };

    for (;;)
        (void)nanosleep(&hour, NULL);
}

static int send_ready(void)
{
    /* As it was when this was written, on purpose not from slopinit.h: never change it, every
     * later slopinit must accept it (D-266). */
    static const char ready[] = "READY=1\n";
    const char *path = getenv("NOTIFY_SOCKET");
    struct sockaddr_un addr;
    int sent = -1;
    int fd;

    if (path == NULL || strlen(path) >= sizeof addr.sun_path)
        return -1;
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path) + 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0 &&
        send(fd, ready, sizeof ready - 1, MSG_NOSIGNAL) == (ssize_t)(sizeof ready - 1))
        sent = 0;
    (void)close(fd);
    return sent;
}

/* Write more than a pipe can hold after SIGTERM, before saving state. */
static int stop_output(void)
{
    sigset_t set;
    struct signalfd_siginfo info;
    char data[4096];
    int fd;

    if (sigemptyset(&set) != 0 || sigaddset(&set, SIGTERM) != 0 ||
        sigprocmask(SIG_BLOCK, &set, NULL) != 0)
        return 1;
    fd = signalfd(-1, &set, SFD_CLOEXEC);
    if (fd < 0 || send_ready() != 0 ||
        read(fd, &info, sizeof info) != (ssize_t)sizeof info ||
        info.ssi_signo != SIGTERM || close(fd) != 0)
        return 1;
    memset(data, 'x', sizeof data);
    data[sizeof data - 1] = '\n';
    for (int i = 0; i < 32; i++) {
        if (write(1, data, sizeof data) != (ssize_t)sizeof data ||
            write(2, data, sizeof data) != (ssize_t)sizeof data)
            return 1;
    }
    fd = open("/tmp/stop-saved", O_CREAT | O_EXCL | O_WRONLY, 0600);
    return fd < 0 || close(fd) != 0;
}

/* QEMU sends Ctrl-S to tty1. The script redirects stderr to ttyS0 so
 * passing the test never requires Ctrl-Q or a working primary console. */
static int frozen_console(void)
{
    int console = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
    struct termios mode;
    struct signalfd_siginfo info;
    sigset_t set;
    char answer[512];
    int fd = -1;
    int result = 1;
    const char *step = "open console";

    if (console < 0)
        goto out;
    step = "read termios";
    if (tcgetattr(console, &mode) != 0)
        goto out;
    step = "set up flow control and SIGTERM";
    mode.c_iflag |= IXON;
    mode.c_cc[VSTOP] = 19;
    if (tcsetattr(console, TCSANOW, &mode) != 0 ||
        sigemptyset(&set) != 0 || sigaddset(&set, SIGTERM) != 0 ||
        sigprocmask(SIG_BLOCK, &set, NULL) != 0)
        goto out;
    fd = signalfd(-1, &set, SFD_CLOEXEC);
    if (fd < 0)
        goto out;
    step = "initial console write";
    /* PID 1 may still hold the tty write lock while logging boot. Only
     * ask QEMU to press Ctrl-S after a successful non-blocking write. */
    for (int tries = 0;; tries++) {
        struct timespec delay = { 0, 20000000 };
        ssize_t n = write(console, ".", 1);
        if (n == 1)
            break;
        if (n >= 0 || errno != EAGAIN || tries >= 100 || nanosleep(&delay, NULL) != 0)
            goto out;
    }
    if (slop_write_all(2, "tty-ready\n", 10) != 0)
        goto out;
    step = "wait for Ctrl-S";
    /* A transient EAGAIN from another writer is not evidence of Ctrl-S. */
    for (int blocked = 0; blocked < 3;) {
        struct timespec delay = { 0, 20000000 };
        ssize_t n = write(console, ".", 1);
        if (n == 1)
            blocked = 0;
        else if (n < 0 && errno == EAGAIN)
            blocked++;
        else
            goto out;
        if (nanosleep(&delay, NULL) != 0)
            goto out;
    }
    step = "write service output";
    if (slop_write_all(2, "tty-frozen\n", 11) != 0)
        goto out;
    for (int i = 0; i < 32; i++) {
        if (slop_write_all(1, "service output\n", 15) != 0)
            goto out;
    }
    step = "STATUS and SIGTERM";
    if (control_request("STATUS test\n", answer, sizeof answer) != 0 ||
        strstr(answer, "state=running\n") == NULL ||
        slop_write_all(2, "control-ok\n", 11) != 0 ||
        read(fd, &info, sizeof info) != (ssize_t)sizeof info || info.ssi_signo != SIGTERM ||
        write(console, ".", 1) != -1 || errno != EAGAIN)
        goto out;
    result = slop_write_all(2, "term-frozen\n", 12) != 0;
out:
    if (result != 0)
        (void)fprintf(stderr, "cad-frozen: %s: errno %d\n", step, errno);
    if (fd >= 0 && close(fd) != 0)
        result = 1;
    if (console >= 0 && close(console) != 0)
        result = 1;
    return result;
}

/* Linux KDKBDREP: delay the first repeat past the CAD quiet interval. */
static int slow_repeat(void)
{
    int params[2] = { 750, 33 };
    int fd = open("/dev/tty1", O_RDWR | O_NOCTTY);
    if (fd < 0)
        return 1;
    int rc = ioctl(fd, 0x4b52UL, params);
    return close(fd) != 0 || rc != 0 || params[0] != 750;
}

/* Run from a TERM trap. Time the second SIGINT and the setting checks
 * inside the guest, independently of host scheduling and QEMU sendkey. */
static int quiet_interval(void)
{
    struct timespec delay = { 0, 200000000 };
    if (nanosleep(&delay, NULL) != 0 || kill(1, SIGINT) != 0)
        return 1;
    for (int i = 0; i < 2; i++) {
        char setting;
        delay.tv_nsec = i == 0 ? 410000000 : 300000000;
        if (nanosleep(&delay, NULL) != 0)
            return 1;
        int fd = open("/proc/sys/kernel/ctrl-alt-del", O_RDONLY);
        if (fd < 0)
            return 1;
        ssize_t n = read(fd, &setting, 1);
        if (close(fd) != 0 || n != 1 || setting != '0' + i)
            return 1;
    }
    return printf("quiet-interval-ok\n") < 0;
}

int main(int argc, char **argv)
{
    char answer[64];

    if (argc == 2 && strcmp(argv[1], "slow-repeat") == 0)
        return slow_repeat();
    if (argc == 2 && strcmp(argv[1], "sync") == 0) {
        sync();
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "quiet") == 0)
        return quiet_interval();
    if (argc == 2 && strcmp(argv[1], "pair") == 0) {
        if (kill(1, SIGTERM) != 0 || kill(1, SIGINT) != 0 ||
            slop_write_all(1, "pair-sent\n", 10) != 0)
            return 1;
        stay();
    }
    if (argc == 2 && strcmp(argv[1], "frozen") == 0)
        return frozen_console();
    if (argc == 2 && strcmp(argv[1], "stop-output") == 0)
        return stop_output();
    if (argc == 2 && strcmp(argv[1], "queue-reboot") == 0) {
        /* Both connections wait in the accept queue while PID 1 waits
         * for this oneshot. Keep REBOOT first. */
        int reboot = queue_request(KEPT_REBOOT);
        int start = queue_request("START stall\n");
        if (reboot < 0 || start < 0 || close(reboot) != 0 || close(start) != 0)
            return 1;
        return printf("queued REBOOT and START\n") < 0;
    }
    if (argc == 2 && strcmp(argv[1], "cad") == 0) {
        /* PID 1 is waiting for this oneshot, so both events will be
         * pending when it returns to the main poll loop. */
        int fd = queue_request("START stall\n");
        if (fd < 0 || kill(1, SIGINT) != 0)
            return 1;
        return close(fd) != 0;
    }
    if (argc == 2 && strcmp(argv[1], "ready") == 0) {
        if (send_ready() != 0)
            return 1;
        stay();
    }
    if (argc == 2 && strcmp(argv[1], "reboot") == 0) {
        if (control_request(KEPT_REBOOT, answer, sizeof answer) != 0)
            return 1;
        stay();
    }
    if (argc != 1)
        return 2;
    test_kept_requests(check);
    (void)printf("slopinit-control-test: %d of %d checks failed\n", failures, checks);
    return failures != 0;
}
