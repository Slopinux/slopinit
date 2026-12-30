/*
 * slopinit-control-test: sends PID 1 the kept messages of its two protocols, without slopctl, in the
 * boot tests of slopinit (boot.sl and reboot.sl).
 *
 * usage: slopinit-control-test           the kept requests; the exit status is 0 if all is well
 *        slopinit-control-test ready     as a unit with type = notify: say that it is ready, and stay
 *        slopinit-control-test reboot    the kept REBOOT, and wait for the end
 */
#include <signal.h>
#include <fcntl.h>
#include <sys/signalfd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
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

int main(int argc, char **argv)
{
    char answer[64];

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
