/*
 * Service supervision: fork/exec, output pipes, restart policy and stop timeouts
 * (D-019). Every child runs in its own session so a stop can signal its process group.
 */

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <slopio.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "logfwd.h"
#include "power.h"
#include "service.h"
#include "slopinit.h"
#include "supervise.h"
#include "util.h"

#define NOTIFY_DIR "/run/slop/notify"
/* How long the start of a oneshot without a start_timeout holds up everything else. */
#define ENDLESS_WAIT_MS 30000U
/* How much is still read of the output of a unit that has ended, if other processes go on writing. */
#define ENDED_OUTPUT_MAX 262144U
/* How long a start and the shutdown wait until the logger has the output from before. */
#define SETTLE_MS 1000U
/* A run of this length was a good one: the pause before the next start is restart_delay again. */
#define GOOD_RUN_MS 2000U
/* restart_delay = 0 means at once, but not without an end: after this many starts the pause grows from
 * RESTART_FIRST_MS. */
#define RESTART_AT_ONCE 3U
#define RESTART_FIRST_MS 250U
#define RESTART_PAUSE_MAX_MS 30000U

static void emit(struct service *svc, const char *stream, const char *data,
                 size_t len)
{
    if (len == 0)
        return;
    logfwd_record_identity(svc->name, (int)svc->out_pid, stream, svc->uid, svc->gid,
                           data, len);
    if (svc->console) {
        char prefix[SLOP_NAME_MAX + 4];
        int n = snprintf(prefix, sizeof prefix, "[%s] ", svc->name);

        if (n > 0) {
            slop_console_write(prefix, (size_t)n);
            slop_console_write(data, len);
        }
    }
}

/*
 * May the next line go to the logger? If not, the unit waits, as a program does that writes into a pipe.
 * But a logger that is only slow must not hold a unit up for longer than one that hangs: after
 * LOGFWD_PATIENCE_MS the unit goes on and loses output, until the logger has all that waits.
 */
static int may_forward(struct service *svc)
{
    slop_u64 now = slop_now_ms();

    if (logfwd_room(svc->name)) {
        if (logfwd_queued(svc->name) == 0)
            svc->blocked_since_ms = 0;
        return 1;
    }
    /* A unit that is being stopped has only stop_timeout to write its last lines and save its state. */
    if (svc->state == SERVICE_STOPPING)
        return 1;
    if (svc->blocked_since_ms == 0)
        svc->blocked_since_ms = now;
    return now - svc->blocked_since_ms >= LOGFWD_PATIENCE_MS;
}

/* Forward the whole lines of the buffer; with REST also what is behind the last newline. Returns 0 if
 * the logger has no room for all of them, unless FORCE. */
static int take_lines(struct service *svc, int is_err, int rest, int force)
{
    char *line = is_err ? svc->err_line : svc->out_line;
    size_t *used = is_err ? &svc->err_len : &svc->out_len;
    size_t start = 0;
    int room = 1;

    while (start < *used) {
        const char *newline = memchr(line + start, '\n', *used - start);
        size_t length = newline != NULL ? (size_t)(newline - (line + start)) + 1 : *used - start;

        if (newline == NULL && length < SLOP_LINE_MAX && !rest)
            break;
        room = force || may_forward(svc);
        if (!room)
            break;
        emit(svc, is_err ? "err" : "out", line + start, length);
        start += length;
    }
    *used -= start;
    memmove(line, line + start, *used);
    return room;
}

enum output {
    OUTPUT_MORE,    /* there can be more to read now */
    OUTPUT_NONE,    /* nothing to read now */
    OUTPUT_BLOCKED, /* the logger has no room */
    OUTPUT_END      /* closed */
};

static enum output read_one(struct service *svc, int is_err, unsigned int max_chunks,
                            int force)
{
    int *fd = is_err ? &svc->err_fd : &svc->out_fd;
    char *line = is_err ? svc->err_line : svc->out_line;
    size_t *used = is_err ? &svc->err_len : &svc->out_len;
    unsigned int chunks = 0;

    for (;;) {
        ssize_t n;

        if (!take_lines(svc, is_err, 0, force))
            return OUTPUT_BLOCKED;
        if (*fd < 0)
            return OUTPUT_END;
        if (chunks == max_chunks)
            return OUTPUT_MORE;
        /* There is room: a full buffer is a line. */
        n = read(*fd, line + *used, SLOP_LINE_MAX - *used);
        if (n > 0) {
            *used += (size_t)n;
            svc->ended_left -= (size_t)n < svc->ended_left ? (size_t)n : svc->ended_left;
            chunks++;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return OUTPUT_NONE;
        (void)close(*fd);
        *fd = -1;
    }
}

static void close_one(struct service *svc, int is_err)
{
    int *fd = is_err ? &svc->err_fd : &svc->out_fd;

    if (*fd >= 0)
        (void)close(*fd);
    *fd = -1;
}

void supervise_read(struct service *svc)
{
    int open = 0;
    int is_err;

    svc->blocked = 0;
    for (is_err = 0; is_err < 2; is_err++) {
        /* Bounded: a writer that never pauses must not starve the main poll loop. */
        enum output output = read_one(svc, is_err, 16, 0);

        if (svc->ended && output != OUTPUT_BLOCKED &&
            (output != OUTPUT_MORE || svc->ended_left == 0)) {
            /* That was all of the process that has ended. */
            if (take_lines(svc, is_err, 1, 0))
                close_one(svc, is_err);
            else
                output = OUTPUT_BLOCKED;
        }
        if (output == OUTPUT_BLOCKED)
            svc->blocked = 1;
        if (output == OUTPUT_BLOCKED || (is_err ? svc->err_fd : svc->out_fd) >= 0)
            open = 1;
    }
    if (!open)
        svc->ended = 0;
}

void supervise_read_blocked(struct service_table *table)
{
    static int first;
    int i;

    /* Another one begins each time, because the first ones can take all the room. */
    first++;
    for (i = 0; i < table->count; i++) {
        struct service *svc = &table->services[(first + i) % table->count];

        if (svc->blocked && may_forward(svc))
            supervise_read(svc);
    }
}

void supervise_close_output(struct service *svc)
{
    int is_err;

    for (is_err = 0; is_err < 2; is_err++) {
        (void)read_one(svc, is_err, 256, 1);
        (void)take_lines(svc, is_err, 1, 1);
        close_one(svc, is_err);
    }
    svc->blocked = 0;
    svc->ended = 0;
}

static int make_pipe(int fds[2])
{
    int flags;

    fds[0] = -1;
    fds[1] = -1;
    if (pipe2(fds, O_CLOEXEC) != 0)
        return -1;
    flags = fcntl(fds[0], F_GETFL, 0);
    if (flags < 0 || fcntl(fds[0], F_SETFL, flags | O_NONBLOCK) != 0) {
        (void)close(fds[0]);
        (void)close(fds[1]);
        fds[0] = -1;
        fds[1] = -1;
        return -1;
    }
    return 0;
}

static void signal_service(struct service *svc, int sig);

static int notify_path(const char *name, char *path, size_t cap)
{
    int n = snprintf(path, cap, "%s/%s.sock", NOTIFY_DIR, name);

    return n > 0 && (size_t)n < cap ? 0 : -1;
}

static void peer_close(struct service *svc)
{
    if (svc->notify_peer >= 0)
        (void)close(svc->notify_peer);
    svc->notify_peer = -1;
    svc->notify_used = 0;
}

static void notify_close(struct service *svc)
{
    char path[SLOP_PATH_MAX];

    if (svc->notify_fd >= 0) {
        peer_close(svc);
        (void)close(svc->notify_fd);
        svc->notify_fd = -1;
    }
    if (svc->type == SERVICE_NOTIFY && notify_path(svc->name, path, sizeof path) == 0)
        (void)unlink(path);
}

/* Create the unit's readiness socket before fork so the child only needs the path.
 * The directory is root-owned and traversable but not listable; each socket is 0600
 * and owned by the uid/gid the unit runs as. */
static int notify_prepare(struct service *svc)
{
    struct sockaddr_un addr;
    char path[SLOP_PATH_MAX];
    socklen_t len;
    int fd;

    if (svc->type != SERVICE_NOTIFY)
        return 0;
    if (mkdir(NOTIFY_DIR, 0711) != 0 && errno != EEXIST) {
        service_log_failure(svc, "cannot create %s: errno %d", NOTIFY_DIR, errno);
        return -1;
    }
    if (chmod(NOTIFY_DIR, 0711) != 0) {
        service_log_failure(svc, "cannot set %s mode: errno %d", NOTIFY_DIR, errno);
        return -1;
    }
    if (notify_path(svc->name, path, sizeof path) != 0) {
        service_log_failure(svc, "readiness socket path too long");
        return -1;
    }
    (void)unlink(path);
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        service_log_failure(svc, "cannot create readiness socket: errno %d", errno);
        return -1;
    }
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof addr.sun_path) {
        service_log_failure(svc, "readiness socket path too long");
        (void)close(fd);
        return -1;
    }
    (void)strcpy(addr.sun_path, path);
    len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(path) + 1);
    if (bind(fd, (struct sockaddr *)&addr, len) != 0 ||
        chmod(path, 0600) != 0 || chown(path, svc->uid, svc->gid) != 0 ||
        listen(fd, 4) != 0) {
        service_log_failure(svc, "cannot set up the readiness socket: errno %d", errno);
        (void)close(fd);
        (void)unlink(path);
        return -1;
    }
    svc->notify_fd = fd;
    return 0;
}

static int parse_stat_field(char **cursor, unsigned int *value)
{
    unsigned long long number = 0;
    int digits = 0;

    while (**cursor == ' ' || **cursor == '\t')
        (*cursor)++;
    while (**cursor >= '0' && **cursor <= '9') {
        unsigned int digit = (unsigned int)(**cursor - '0');

        if (number > (0xffffffffULL - digit) / 10ULL)
            return -1;
        number = number * 10ULL + digit;
        digits = 1;
        (*cursor)++;
    }
    if (!digits)
        return -1;
    *value = (unsigned int)number;
    return 0;
}

/* Read a small /proc file into a NUL-terminated buffer; returns the byte count. */
static long read_small_file(const char *path, char *buffer, size_t capacity)
{
    size_t used = 0;
    int fd;

    if (capacity == 0)
        return -1;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    while (used + 1 < capacity) {
        ssize_t n = read(fd, buffer + used, capacity - 1 - used);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            (void)close(fd);
            return -1;
        }
        if (n == 0)
            break;
        used += (size_t)n;
    }
    if (close(fd) != 0)
        return -1;
    buffer[used] = '\0';
    return (long)used;
}

/* Session ID from /proc/PID/stat: fields after "(comm)" are state, ppid, pgrp,
 * session, so parse the state character and three numbers. */
static int peer_session(pid_t pid, unsigned int *session)
{
    char path[64];
    char buffer[512];
    char *cursor;
    unsigned int ignored;
    long length;

    if (pid <= 0)
        return -1;
    if (snprintf(path, sizeof path, "/proc/%d/stat", (int)pid) >= (int)sizeof path)
        return -1;
    length = read_small_file(path, buffer, sizeof buffer);
    if (length < 0)
        return -1;
    cursor = strrchr(buffer, ')');
    if (cursor == NULL)
        return -1;
    cursor++;
    while (*cursor == ' ' || *cursor == '\t')
        cursor++;
    if (*cursor == '\0')
        return -1;
    cursor++; /* state */
    if (parse_stat_field(&cursor, &ignored) != 0 ||
        parse_stat_field(&cursor, &ignored) != 0 ||
        parse_stat_field(&cursor, session) != 0)
        return -1;
    return 0;
}

/* Only the unit's own session may report readiness. The socket's uid/gid already
 * excludes other users once services run unprivileged; the session check also covers
 * root-run units, which share uid 0. */
static int notify_peer_allowed(struct service *svc, int fd)
{
    struct ucred cred;
    socklen_t length = sizeof cred;
    unsigned int session;

    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &length) != 0) {
        service_log(svc, "%s: cannot read the readiness peer: errno %d",
                    svc->name, errno);
        return 0;
    }
    if (length != sizeof cred || cred.uid != svc->uid || cred.gid != svc->gid) {
        service_log(svc, "%s: rejected readiness from uid %u gid %u",
                    svc->name, cred.uid, cred.gid);
        return 0;
    }
    if (peer_session(cred.pid, &session) != 0 ||
        session != (unsigned int)svc->pid) {
        service_log(svc, "%s: rejected readiness from pid %d outside the unit",
                    svc->name, (int)cred.pid);
        return 0;
    }
    return 1;
}

static int notify_message_ready(const char *data, size_t length)
{
    size_t start = 0;
    size_t i;

    for (i = 0; i <= length; i++) {
        if (i == length || data[i] == '\n') {
            size_t end = i;

            if (end > start && data[end - 1] == '\r')
                end--;
            if (end - start == sizeof SLOPINIT_NOTIFY_READY - 1 &&
                memcmp(data + start, SLOPINIT_NOTIFY_READY, end - start) == 0)
                return 1;
            start = i + 1;
        }
    }
    return 0;
}

int supervise_notify_fd(const struct service *svc)
{
    return svc->notify_peer >= 0 ? svc->notify_peer : svc->notify_fd;
}

/* At most one accept and one nonblocking read per dispatch. Retain the
 * partial message while the outer loop services signals and deadlines. */
int supervise_notify_event(struct service *svc)
{
    ssize_t n;
    size_t limit = sizeof svc->notify_message - 1;

    if (svc->notify_fd < 0)
        return 0;
    if (svc->notify_peer < 0) {
        int fd = accept4(svc->notify_fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);

        if (fd < 0) {
            if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
                service_log(svc, "%s: accept on the readiness socket failed: "
                            "errno %d", svc->name, errno);
            return 0;
        }
        if (!notify_peer_allowed(svc, fd)) {
            (void)close(fd);
            return 0;
        }
        svc->notify_peer = fd;
    }
    n = read(svc->notify_peer, svc->notify_message + svc->notify_used,
             limit - svc->notify_used);
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
        return 0;
    if (n > 0) {
        svc->notify_used += (size_t)n;
        if (notify_message_ready(svc->notify_message, svc->notify_used) &&
            (!svc->ready_timeout_ms ||
             slop_now_ms() < svc->start_time_ms + svc->ready_timeout_ms)) {
            if (svc->state == SERVICE_STARTING) {
                svc->state = SERVICE_RUNNING;
                slop_log("slopinit: %s ready\n", svc->name);
            }
            notify_close(svc);
            return 1;
        }
        if (svc->notify_used < limit)
            return 0;
    }
    peer_close(svc);
    return 0;
}

static void child_fail(struct service *svc, const char *what, int error)
{
    char message[512];
    int n = snprintf(message, sizeof message,
                     "slopinit: %s: %s failed: errno %d\n",
                     svc->name, what, error);

    if (n > 0)
        (void)slop_write_all(2, message, (size_t)n);
    _exit(127);
}

/*
 * Child side of a unit with user = NAME. HOME/USER/LOGNAME/SHELL replace PID 1's
 * root environment with the resolved passwd entry, then the identity is dropped in
 * the order setgroups (load-time snapshot), setgid, setuid. Any failure exits the
 * child; it never falls back to running as root (D-050).
 */
static void child_set_identity_environment(struct service *svc)
{
    if (!svc->has_user)
        return;
    if (setenv("HOME", svc->home, 1) != 0)
        child_fail(svc, "setenv HOME", errno);
    if (setenv("USER", svc->user, 1) != 0)
        child_fail(svc, "setenv USER", errno);
    if (setenv("LOGNAME", svc->user, 1) != 0)
        child_fail(svc, "setenv LOGNAME", errno);
    if (setenv("SHELL", svc->shell, 1) != 0)
        child_fail(svc, "setenv SHELL", errno);
}

static void child_drop_identity(struct service *svc)
{
    if (!svc->has_user)
        return;
    if (svc->group_count <= 0)
        child_fail(svc, "initgroups", svc->group_error);
    if (setgroups((size_t)svc->group_count, svc->groups) != 0)
        child_fail(svc, "initgroups", errno);
    if (setgid(svc->gid) != 0)
        child_fail(svc, "setgid", errno);
    if (setuid(svc->uid) != 0)
        child_fail(svc, "setuid", errno);
}

/* -fanalyzer does not model dup2 replacing the standard descriptors. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wanalyzer-fd-leak"
static int open_service_tty(const struct service *svc)
{
    char path[16];

    if (!svc->has_tty)
        return slop_open_console_tty();
    (void)snprintf(path, sizeof path, "/dev/%s", svc->tty);
    return open(path, O_RDWR);
}

/*
 * Child side of a console = interactive unit: fds 0-2 are the selected tty. The child
 * becomes a new session leader, and PID 1 opened the primary console with O_NOCTTY, so
 * opening the tty here without O_NOCTTY makes it this session's controlling terminal:
 * Ctrl-C reaches the service, never PID 1. An explicit `tty = ttyN` selects a virtual
 * terminal; otherwise the active console is used.
 */
static void child_exec_interactive(struct service *svc)
{
    sigset_t empty;
    int console;

    if (setsid() < 0)
        child_fail(svc, "setsid", errno);
    if (sigemptyset(&empty) != 0 ||
        sigprocmask(SIG_SETMASK, &empty, NULL) != 0)
        child_fail(svc, "sigprocmask", errno);
    console = open_service_tty(svc);
    if (console < 0)
        child_fail(svc, "open the console", errno);
    /*
     * Defense in depth for the console: explicitly hang up this session's controlling
     * tty before reopening it. On the reviewed Linux kernel (7.3.7-zen1-1-zen,
     * D-188), session-leader exit already hangs up the controlling tty, so the QEMU
     * review saw inherited descriptors of surviving background and setsid descendants
     * revoked after both logout and SIGKILL even with the pre-D-102 supervisor. This
     * call does not fix a demonstrated pre-patch leak in those paths; it keeps the
     * hangup local to the supervisor as defense in depth for other configurations or
     * lifetime paths. vhangup leaves /dev/console opens alone, so PID 1's log
     * descriptor survives. The hangup drops this session's controlling tty;
     * reopening the tty without O_NOCTTY makes it the controlling terminal again.
     * Setup failures end the child before exec (fail closed).
     */
    {
        struct sigaction ignore;
        struct sigaction previous;

        memset(&ignore, 0, sizeof ignore);
        ignore.sa_handler = SIG_IGN;
        if (sigaction(SIGHUP, &ignore, &previous) != 0)
            child_fail(svc, "ignore SIGHUP for vhangup", errno);
        if (vhangup() != 0)
            child_fail(svc, "vhangup the console", errno);
        if (close(console) != 0)
            child_fail(svc, "close hung-up tty", errno);
        console = open_service_tty(svc);
        if (console < 0)
            child_fail(svc, "reopen the console", errno);
        if (sigaction(SIGHUP, &previous, NULL) != 0)
            child_fail(svc, "restore SIGHUP", errno);
    }
    if (dup2(console, 0) != 0)
        child_fail(svc, "dup2 console stdin", errno);
    if (dup2(console, 1) != 1)
        child_fail(svc, "dup2 console stdout", errno);
    if (dup2(console, 2) != 2)
        child_fail(svc, "dup2 console stderr", errno);
    if (console > 2 && close(console) != 0)
        child_fail(svc, "close console", errno);
    if (strcmp(svc->workdir, "/") != 0 && chdir(svc->workdir) != 0)
        child_fail(svc, "chdir", errno);
    child_set_identity_environment(svc);
    child_drop_identity(svc);
    execve(svc->exec, svc->argv, environ);
    child_fail(svc, "exec", errno);
}

static void child_exec(struct service *svc, int in_fd, int out_fd, int err_fd)
{
    int null_fd;
    sigset_t empty;

    if (setsid() < 0 && setpgid(0, 0) != 0)
        child_fail(svc, "setsid/setpgid", errno);
    if (sigemptyset(&empty) != 0 ||
        sigprocmask(SIG_SETMASK, &empty, NULL) != 0)
        child_fail(svc, "sigprocmask", errno);
    null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (null_fd < 0)
        child_fail(svc, "open /dev/null", errno);
    if (dup2(null_fd, 0) != 0)
        child_fail(svc, "dup2 stdin", errno);
    if (null_fd > 2 && close(null_fd) != 0)
        child_fail(svc, "close /dev/null", errno);
    if (dup2(out_fd, 1) != 1)
        child_fail(svc, "dup2 stdout", errno);
    if (dup2(err_fd, 2) != 2)
        child_fail(svc, "dup2 stderr", errno);
    if (in_fd > 2 && close(in_fd) != 0)
        child_fail(svc, "close stdin pipe", errno);
    if (out_fd > 2 && close(out_fd) != 0)
        child_fail(svc, "close stdout pipe", errno);
    if (err_fd > 2 && close(err_fd) != 0)
        child_fail(svc, "close stderr pipe", errno);

    if (strcmp(svc->workdir, "/") != 0 && chdir(svc->workdir) != 0)
        child_fail(svc, "chdir", errno);
    child_set_identity_environment(svc);
    child_drop_identity(svc);
    if (svc->type == SERVICE_NOTIFY) {
        char path[SLOP_PATH_MAX];

        if (notify_path(svc->name, path, sizeof path) != 0 ||
            setenv(SLOPINIT_NOTIFY_ENV, path, 1) != 0)
            child_fail(svc, "set " SLOPINIT_NOTIFY_ENV, errno);
    }
    execve(svc->exec, svc->argv, environ);
    child_fail(svc, "exec", errno);
}
#pragma GCC diagnostic pop

unsigned int supervise_restart_pause(unsigned int delay_ms, unsigned int attempts)
{
    unsigned int limit = delay_ms > RESTART_PAUSE_MAX_MS ? delay_ms : RESTART_PAUSE_MAX_MS;

    if (delay_ms == 0) {
        if (attempts < RESTART_AT_ONCE)
            return 0;
        attempts -= RESTART_AT_ONCE;
        delay_ms = RESTART_FIRST_MS;
    }
    for (; attempts > 0 && delay_ms < limit; attempts--)
        delay_ms *= 2;
    return delay_ms < limit ? delay_ms : limit;
}

static void finish_service(struct service_table *table, struct service *svc,
                           int status, int shutting_down)
{
    int clean = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    char text[SLOP_EXIT_TEXT_MAX];

    (void)slop_exit_text(text, status);
    /* What the pipes still hold is often the reason of the end. It goes to the logger as fast as that takes
     * it, while the unit already has its new state. */
    svc->ended = svc->out_fd >= 0 || svc->err_fd >= 0;
    svc->ended_left = ENDED_OUTPUT_MAX;
    supervise_read(svc);
    notify_close(svc);
    svc->pid = 0;
    svc->exit_status = status;
    /* What slopinit did to it, such as a kill after a timeout, says more than how it ended. */
    if (!clean && !svc->manual_stop && !shutting_down && svc->failure[0] == '\0') {
        if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
            service_note_failure(svc, "%s: status 127, maybe because it could not be started",
                                 svc->exec);
        else
            service_note_failure(svc, "ended with %s", text);
    }
    if (svc->type == SERVICE_ONESHOT) {
        svc->state = clean ? SERVICE_EXITED : SERVICE_FAILED;
        slop_log("slopinit: %s %s (%s)\n", svc->name, clean ? "exited" : "failed", text);
        if (!clean && !svc->manual_stop)
            supervise_fail_dependents(table, svc->name);
        return;
    }
    /* A unit can fail on its own while we wait for a different unit to
     * stop. Its dependents still need to stop immediately. */
    if (svc->manual_stop) {
        svc->state = svc->stop_failed ? SERVICE_FAILED : SERVICE_STOPPED;
        slop_log("slopinit: %s %s\n", svc->name,
                 svc->stop_failed ? "failed" : "stopped");
        return;
    }
    if (!shutting_down && (svc->restart == RESTART_ALWAYS ||
        (svc->restart == RESTART_ON_FAILURE && !clean))) {
        slop_u64 now = slop_now_ms();
        unsigned int delay;

        if (now >= svc->start_time_ms + GOOD_RUN_MS)
            svc->restart_attempts = 0;
        delay = supervise_restart_pause(svc->restart_delay_ms, svc->restart_attempts);
        svc->state = SERVICE_RESTARTING;
        svc->restart_at_ms = now + delay;
        svc->restart_attempts++;
        service_log(svc, "%s exited (%s), restarting in %u ms",
                    svc->name, text, delay);
        return;
    }
    svc->state = clean ? SERVICE_EXITED : SERVICE_FAILED;
    slop_log("slopinit: %s %s (%s)\n", svc->name, clean ? "exited" : "failed", text);
    /* A required unit that goes away leaves its dependents without their gate. The
     * policy is the same for a failed exit and a simple unit that exits cleanly with
     * restart = no: stop the dependents (deepest first) and mark them failed. */
    supervise_fail_dependents(table, svc->name);
}

void supervise_reap(struct service_table *table, int shutting_down)
{
    for (;;) {
        int status = 0;
        pid_t pid = waitpid(-1, &status, WNOHANG);
        int index = -1;
        int i;

        if (pid > 0) {
            for (i = 0; i < table->count; i++) {
                if (table->services[i].pid == pid) {
                    index = i;
                    break;
                }
            }
            /* The others are orphans. Every user can make as many of them as they like, so there is no
             * line about them. */
            if (index >= 0)
                finish_service(table, &table->services[index], status,
                               shutting_down);
            continue;
        }
        if (pid == 0)
            return;
        if (errno == EINTR)
            continue;
        return; /* ECHILD */
    }
}

/*
 * Drain every ready service pipe into the logger during synchronous start and stop waits, for at most
 * TIMEOUT ms. A terminating service may need to finish a blocking write before saving state.
 */
static void drain_all_outputs(struct service_table *table, int timeout)
{
    struct pollfd fds[SLOP_MAX_SERVICES * 2 + 1];
    int indexes[SLOP_MAX_SERVICES * 2 + 1];
    int count = 0;
    int ret;
    int i;

    for (i = 0; i < table->count; i++) {
        struct service *svc = &table->services[i];
        int is_err;

        for (is_err = 0; is_err < 2 && !svc->blocked; is_err++) {
            int fd = is_err ? svc->err_fd : svc->out_fd;

            if (fd < 0)
                continue;
            fds[count].fd = fd;
            fds[count].events = POLLIN;
            fds[count].revents = 0;
            indexes[count] = i;
            count++;
        }
    }
    fds[count].fd = logfwd_waiting_fd(); /* poll skips -1 */
    fds[count].events = POLLOUT;
    fds[count].revents = 0;
    ret = poll(fds, (nfds_t)count + 1, timeout);
    if (ret < 0 && errno != EINTR)
        slop_log("slopinit: poll while draining service output failed: errno %d\n",
                 errno);
    for (i = 0; ret > 0 && i < count; i++) {
        if (fds[i].revents != 0)
            supervise_read(&table->services[indexes[i]]);
    }
    logfwd_flush();
    supervise_read_blocked(table);
}

/* Wait, but not for long, until the logger has the output of SVC, which has ended; without SVC, until it has
 * everything that is for it. */
static void settle_outputs(struct service_table *table, const struct service *svc)
{
    slop_u64 deadline = slop_now_ms() + SETTLE_MS;

    while (slop_now_ms() < deadline) {
        int waiting = svc == NULL && logfwd_waiting_fd() >= 0;
        int i;

        for (i = 0; i < table->count; i++) {
            if (table->services[i].ended && (svc == NULL || &table->services[i] == svc))
                waiting = 1;
        }
        if (!waiting)
            return;
        drain_all_outputs(table, 20);
    }
}

/*
 * Kill a notify unit that did not send READY=1 in time. Its restart policy is not
 * applied: the unit is failed, and its running dependents are stopped and failed.
 * With wait=1 (synchronous boot/start) reap it before returning.
 */
static int notify_timeout(struct service_table *table, struct service *svc, int wait)
{
    slop_u64 kill_deadline = slop_now_ms() + 2000U;

    service_log_failure(svc, "readiness timed out after %u ms, killed", svc->ready_timeout_ms);
    svc->manual_stop = 1;
    svc->stop_failed = 1;
    svc->restart_at_ms = 0;
    notify_close(svc);
    signal_service(svc, SIGKILL);
    if (wait) {
        while (svc->pid > 0 && slop_now_ms() < kill_deadline) {
            drain_all_outputs(table, 50);
            supervise_reap(table, 0);
        }
    }
    svc->state = SERVICE_FAILED;
    supervise_fail_dependents(table, svc->name);
    return -1;
}

/*
 * PID 1 handles SIGTERM (poweroff, also for the power button) and SIGINT (reboot) through its signalfd, which is
 * only read from the main loop. A start wait checks for them without consuming them,
 * so a unit that is slow to become ready cannot hold off a shutdown request.
 */
static int shutdown_pending(void)
{
    sigset_t pending;

    (void)power_button();
    if (sigpending(&pending) != 0)
        return 0;
    return sigismember(&pending, SIGTERM) == 1 || sigismember(&pending, SIGINT) == 1;
}

/* Kill a unit whose start wait was cut short by a shutdown request and reap it. */
static int abandon_start(struct service_table *table, struct service *svc)
{
    slop_u64 kill_deadline = slop_now_ms() + 2000U;

    service_log_failure(svc, "shutdown requested while starting, killed");
    svc->manual_stop = 1;
    svc->restart_at_ms = 0;
    notify_close(svc);
    if (kill(-svc->pid, SIGKILL) != 0)
        (void)kill(svc->pid, SIGKILL);
    while (svc->pid > 0 && slop_now_ms() < kill_deadline) {
        drain_all_outputs(table, 50);
        supervise_reap(table, 0);
        logfwd_flush();
    }
    svc->state = SERVICE_FAILED;
    return -1;
}

/*
 * Wait for READY=1 on a notify unit. Output from every service is drained while
 * waiting, so a chatty neighbour cannot stall PID 1. ready_timeout is always at least
 * one second (the parser rejects 0), and a pending SIGTERM/SIGINT ends the wait.
 */
static int wait_notify_ready(struct service_table *table, struct service *svc)
{
    slop_u64 deadline = 0;

    if (svc->ready_timeout_ms != 0)
        deadline = svc->start_time_ms + svc->ready_timeout_ms;
    while (svc->pid > 0 && svc->state == SERVICE_STARTING) {
        slop_u64 now = slop_now_ms();
        int wait = 100;

        if (deadline != 0 && now >= deadline)
            return notify_timeout(table, svc, 1);
        if (shutdown_pending())
            return abandon_start(table, svc);
        if (deadline != 0 && deadline - now < (slop_u64)wait)
            wait = (int)(deadline - now);
        if (svc->notify_fd >= 0) {
            struct pollfd pfd;

            pfd.fd = supervise_notify_fd(svc);
            pfd.events = POLLIN;
            pfd.revents = 0;
            if (poll(&pfd, 1, wait) > 0)
                (void)supervise_notify_event(svc);
        }
        drain_all_outputs(table, 0);
        supervise_reap(table, 0);
        logfwd_flush();
    }
    return svc->state == SERVICE_RUNNING ? 0 : -1;
}

/*
 * Wait for a oneshot without stopping supervision: drain every service's output and
 * reap children. A oneshot gets start_timeout_ms to finish; a hung one is killed. With
 * start_timeout = 0 it may run for as long as it likes, but PID 1 goes on without it after
 * ENDLESS_WAIT_MS: then it is still `starting`, and this returns 0.
 */
static int wait_oneshot_child(struct service_table *table, struct service *svc)
{
    slop_u64 deadline = 0;

    if (svc->start_timeout_ms != 0)
        deadline = svc->start_time_ms + svc->start_timeout_ms;
    while (svc->pid > 0) {
        slop_u64 now = slop_now_ms();

        if (shutdown_pending())
            return abandon_start(table, svc);
        if (deadline == 0 && now >= svc->start_time_ms + ENDLESS_WAIT_MS) {
            slop_log("slopinit: %s: still running after %u ms, going on without it\n",
                     svc->name, ENDLESS_WAIT_MS);
            return 0;
        }
        if (deadline != 0 && now >= deadline) {
            slop_u64 kill_deadline = now + 2000U;

            service_log_failure(svc, "start timed out after %u ms, killed", svc->start_timeout_ms);
            if (kill(-svc->pid, SIGKILL) != 0)
                (void)kill(svc->pid, SIGKILL);
            while (svc->pid > 0 && slop_now_ms() < kill_deadline) {
                drain_all_outputs(table, 50);
                supervise_reap(table, 0);
                logfwd_flush();
            }
            if (svc->pid > 0) {
                svc->state = SERVICE_FAILED;
                service_log_failure(svc, "still running after the timeout kill");
                return -1;
            }
            return -1;
        }
        drain_all_outputs(table, 100);
        supervise_reap(table, 0);
        logfwd_flush();
    }
    return svc->state == SERVICE_EXITED ? 0 : -1;
}

/* A terminal can belong to only one session. So a service that wants it back ends the rescue login there. */
static void free_terminal(struct service_table *table, const struct service *svc)
{
    int i;

    for (i = 0; i < table->count; i++) {
        struct service *login = &table->services[i];

        if (login->rescue && login->pid > 0 &&
            (!login->has_tty || !svc->has_tty || strcmp(login->tty, svc->tty) == 0))
            (void)supervise_stop(table, login);
    }
}

int supervise_start(struct service_table *table, struct service *svc,
                    int wait_ready)
{
    int out[2];
    int err[2];
    pid_t pid;
    /* An interactive unit talks to the console directly: no pipes, nothing to forward. */
    const int interactive = svc->console == SERVICE_CONSOLE_INTERACTIVE;

    if (svc->pid > 0)
        return 0;
    svc->failure[0] = '\0';
    svc->waiting = 0;
    if (service_is_broken(svc))
        return -1;
    if (svc->ended) {
        settle_outputs(table, svc);
        supervise_close_output(svc);
    }
    out[0] = out[1] = err[0] = err[1] = -1;
    if (notify_prepare(svc) != 0) {
        svc->state = SERVICE_FAILED;
        supervise_fail_dependents(table, svc->name);
        return -1;
    }
    if (interactive && !svc->rescue)
        free_terminal(table, svc);
    /* From here on somebody may be typing there. */
    if (interactive)
        slop_log_console(0);
    if (!interactive) {
        if (make_pipe(out) != 0) {
            svc->state = SERVICE_FAILED;
            service_log_failure(svc, "cannot create stdout pipe (errno %d)", errno);
            notify_close(svc);
            supervise_fail_dependents(table, svc->name);
            return -1;
        }
        if (make_pipe(err) != 0) {
            (void)close(out[0]);
            (void)close(out[1]);
            out[0] = out[1] = -1;
            svc->state = SERVICE_FAILED;
            service_log_failure(svc, "cannot create stderr pipe (errno %d)", errno);
            notify_close(svc);
            supervise_fail_dependents(table, svc->name);
            return -1;
        }
    }

    pid = fork();
    if (pid == 0) {
        if (interactive)
            child_exec_interactive(svc);
        else
            child_exec(svc, out[0], out[1], err[1]);
        _exit(127);
    }
    if (out[1] >= 0)
        (void)close(out[1]);
    if (err[1] >= 0)
        (void)close(err[1]);
    if (pid < 0) {
        if (out[0] >= 0)
            (void)close(out[0]);
        if (err[0] >= 0)
            (void)close(err[0]);
        svc->state = SERVICE_FAILED;
        service_log_failure(svc, "fork failed (errno %d)", errno);
        notify_close(svc);
        supervise_fail_dependents(table, svc->name);
        return -1;
    }

    svc->pid = pid;
    svc->out_fd = out[0];
    svc->err_fd = err[0];
    svc->out_pid = pid;
    svc->blocked = 0;
    svc->exit_status = 0;
    svc->manual_stop = 0;
    svc->stop_failed = 0;
    svc->out_len = 0;
    svc->err_len = 0;
    svc->start_time_ms = slop_now_ms();
    svc->state = svc->type == SERVICE_SIMPLE ? SERVICE_RUNNING
                                             : SERVICE_STARTING;
    service_log(svc, "started %s (pid %d)", svc->name, (int)pid);

    if (svc->type == SERVICE_ONESHOT && wait_ready) {
        if (wait_oneshot_child(table, svc) != 0)
            return -1;
    } else if (svc->type == SERVICE_NOTIFY && wait_ready) {
        if (wait_notify_ready(table, svc) != 0)
            return -1;
    }
    return 0;
}

static void signal_service(struct service *svc, int sig)
{
    if (svc->pid <= 0)
        return;
    if (kill(-svc->pid, sig) != 0)
        (void)kill(svc->pid, sig);
}

/* Nested stops (a provider fails during an unrelated stop) must keep
 * servicing the same shutdown signals as the outer wait. */
static void (*shutdown_tick)(void);

int supervise_stop(struct service_table *table, struct service *svc)
{
    slop_u64 deadline;
    slop_u64 kill_deadline;

    notify_close(svc);
    svc->waiting = 0;
    if (!svc->stop_failed)
        svc->failure[0] = '\0';
    if (svc->pid <= 0) {
        svc->state = svc->stop_failed ? SERVICE_FAILED : SERVICE_STOPPED;
        return 0;
    }
    svc->manual_stop = 1;
    svc->state = SERVICE_STOPPING;
    slop_log("slopinit: stopping %s (pid %d)\n", svc->name, (int)svc->pid);
    signal_service(svc, SIGTERM);
    deadline = slop_now_ms() + svc->stop_timeout_ms;
    while (svc->pid > 0 && slop_now_ms() < deadline) {
        if (shutdown_tick)
            shutdown_tick();
        supervise_reap(table, shutdown_tick != NULL);
        if (svc->pid > 0)
            drain_all_outputs(table, 10);
    }
    if (svc->pid <= 0)
        return 0;

    slop_log("slopinit: %s did not stop, sending SIGKILL\n", svc->name);
    signal_service(svc, SIGKILL);
    kill_deadline = slop_now_ms() + 2000U;
    while (svc->pid > 0 && slop_now_ms() < kill_deadline) {
        if (shutdown_tick)
            shutdown_tick();
        supervise_reap(table, shutdown_tick != NULL);
        if (svc->pid > 0)
            drain_all_outputs(table, 10);
    }
    if (svc->pid > 0) {
        slop_log("slopinit: %s is still present after SIGKILL\n", svc->name);
        return -1;
    }
    return 0;
}

/* Can the unit, which the boot started or left waiting, still come to a good end? */
static int still_starting(const struct service *svc)
{
    return svc->waiting || (svc->type == SERVICE_ONESHOT && svc->state == SERVICE_STARTING);
}

/* Go through what SVC requires: 1 if all of it is there, 0 if some of it is still starting. If a unit
 * is down, return -1 and put its name into *down. */
static int check_requirements(const struct service_table *table, const struct service *svc,
                              const char **down)
{
    int ready = 1;
    int i;

    for (i = 0; i < svc->requires_count; i++) {
        int dep = service_find(table, svc->requires[i]);

        *down = svc->requires[i];
        if (dep < 0)
            return -1;
        if (supervise_satisfies(&table->services[dep]))
            continue;
        if (!still_starting(&table->services[dep]))
            return -1;
        ready = 0;
    }
    return ready;
}

void supervise_cancel_waiting(struct service *svc)
{
    if (!svc->waiting)
        return;
    svc->waiting = 0;
    svc->failure[0] = '\0';
}

static void start_waiting(struct service_table *table, struct service *svc)
{
    const char *down = "";
    int ready;

    if (!svc->enabled) { /* It was to be started only because it was enabled at boot. */
        supervise_cancel_waiting(svc);
        return;
    }
    ready = check_requirements(table, svc, &down);
    if (ready == 0)
        return;
    if (ready > 0) {
        (void)supervise_start(table, svc, svc->type != SERVICE_SIMPLE);
        return;
    }
    svc->waiting = 0;
    svc->state = SERVICE_FAILED;
    service_log_failure(svc, "required unit '%s' did not start", down);
}

void supervise_timers(struct service_table *table, int shutting_down)
{
    slop_u64 now = slop_now_ms();
    int i;

    for (i = 0; i < table->count; i++) {
        struct service *svc = &table->services[i];

        int j;
        int missing = 0;

        service_log_left_out(svc);
        if (svc->type == SERVICE_NOTIFY && svc->state == SERVICE_STARTING &&
            svc->pid > 0 && svc->ready_timeout_ms != 0 &&
            now >= svc->start_time_ms + svc->ready_timeout_ms) {
            (void)notify_timeout(table, svc, 0);
            continue;
        }
        if (svc->waiting && !shutting_down)
            start_waiting(table, svc);
        if (svc->state != SERVICE_RESTARTING)
            continue;
        if (shutting_down || now < svc->restart_at_ms || svc->ended)
            continue;
        for (j = 0; j < svc->requires_count; j++) {
            int dep = service_find(table, svc->requires[j]);

            if (dep < 0 || !supervise_satisfies(&table->services[dep])) {
                missing = 1;
                break;
            }
        }
        if (missing) {
            svc->state = SERVICE_FAILED;
            svc->manual_stop = 1;
            service_log_failure(svc, "not restarting, required unit '%s' is down",
                                svc->requires[j]);
            supervise_fail_dependents(table, svc->name);
            continue;
        }
        if (supervise_start(table, svc, 0) != 0)
            svc->state = SERVICE_FAILED;
    }
}

int supervise_satisfies(const struct service *svc)
{
    if (svc->state == SERVICE_RUNNING)
        return 1;
    if (svc->type == SERVICE_ONESHOT && svc->state == SERVICE_EXITED)
        return 1;
    return 0;
}

static int requires_service(const struct service *svc, const char *name)
{
    int i;

    for (i = 0; i < svc->requires_count; i++) {
        if (strcmp(svc->requires[i], name) == 0)
            return 1;
    }
    return 0;
}

/* Returned up the required-unit recursion when it is deeper than the table can be
 * without a loop (#59); each unit on the chain is failed, the root logs once. */
#define START_TOO_DEEP (-2)

static int start_unit_depth(struct service_table *table, int index,
                            int with_requires, int depth,
                            supervise_start_fn start);

static int start_requirements(struct service_table *table, struct service *svc,
                              int depth, supervise_start_fn start)
{
    int i;

    for (i = 0; i < svc->requires_count; i++) {
        int index = service_find(table, svc->requires[i]);
        int ret;

        if (index < 0)
            return -1;
        if (supervise_satisfies(&table->services[index]))
            continue;
        ret = start_unit_depth(table, index, 1, depth + 1, start);
        if (ret != 0) {
            const char *reason = service_reason(&table->services[index]);

            if (ret != START_TOO_DEEP)
                service_log_failure(svc, "the required unit '%s' cannot be started%s%s",
                                    svc->requires[i], reason[0] != '\0' ? ": " : "", reason);
            return ret;
        }
    }
    return 0;
}

/* DEPTH counts the units above this one on the requires chain being started. */
static int start_unit_depth(struct service_table *table, int index,
                            int with_requires, int depth,
                            supervise_start_fn start)
{
    struct service *svc;

    if (index < 0 || index >= table->count)
        return -1;
    svc = &table->services[index];
    if (service_is_broken(svc))
        return -1;
    if (svc->pid > 0 || svc->state == SERVICE_RUNNING)
        return 0;
    /* A chain of distinct units ends at depth SLOP_MAX_SERVICES - 1. Going deeper
     * means requires loop back, which cycle detection should have marked. Each unit
     * on the chain fails and takes its active dependents down, as on any failure. */
    if (depth >= SLOP_MAX_SERVICES) {
        svc->state = SERVICE_FAILED;
        service_note_failure(svc, "its required units form a loop");
        supervise_fail_dependents(table, svc->name);
        return START_TOO_DEEP;
    }
    if (with_requires) {
        int ret = start_requirements(table, svc, depth, start);

        if (ret == START_TOO_DEEP) {
            svc->state = SERVICE_FAILED;
            service_note_failure(svc, "its required units form a loop");
            supervise_fail_dependents(table, svc->name);
            return START_TOO_DEEP;
        }
        if (ret != 0) {
            svc->state = SERVICE_FAILED;
            supervise_fail_dependents(table, svc->name);
            return -1;
        }
    }
    if (!supervise_satisfies(svc)) {
        int i;

        for (i = 0; i < svc->requires_count; i++) {
            int dep = service_find(table, svc->requires[i]);

            if (dep < 0 || !supervise_satisfies(&table->services[dep])) {
                svc->state = SERVICE_FAILED;
                service_log_failure(svc, "required unit '%s' is not running", svc->requires[i]);
                supervise_fail_dependents(table, svc->name);
                return -1;
            }
        }
    }
    svc->restart_attempts = 0;
    return start(table, svc, svc->type != SERVICE_SIMPLE);
}

int supervise_start_unit_with(struct service_table *table, int index,
                              int with_requires, supervise_start_fn start)
{
    int ret = start_unit_depth(table, index, with_requires, 0, start);

    if (ret == START_TOO_DEEP) {
        slop_log("slopinit: %s: required units nest deeper than %d, a requires "
                 "loop; not started\n", table->services[index].name,
                 SLOP_MAX_SERVICES);
        return -1;
    }
    return ret;
}

int supervise_start_unit(struct service_table *table, int index,
                         int with_requires)
{
    return supervise_start_unit_with(table, index, with_requires, supervise_start);
}

int supervise_start_enabled(struct service_table *table, const int *order,
                            int count)
{
    int failures = 0;
    int i;

    for (i = 0; i < count; i++) {
        struct service *svc = &table->services[order[i]];
        const char *down = "";
        int ready;

        /* A start wait leaves SIGINT/SIGTERM queued for the main loop. */
        if (shutdown_pending())
            break;
        if (!svc->enabled)
            continue;
        if (service_is_broken(svc)) {
            failures++;
            continue;
        }
        ready = check_requirements(table, svc, &down);
        if (ready == 0) {
            svc->waiting = 1;
            service_log_failure(svc, "waits for a required unit");
            continue;
        }
        if (ready < 0) {
            svc->state = SERVICE_FAILED;
            service_log_failure(svc, "required unit '%s' did not start", down);
            supervise_fail_dependents(table, svc->name);
            failures++;
            continue;
        }
        if (supervise_start(table, svc,
                            svc->type != SERVICE_SIMPLE) != 0)
            failures++;
    }
    return failures;
}

static int stop_dependents(struct service_table *table, const char *name,
                           int depth)
{
    int i;

    if (depth > SLOP_MAX_SERVICES)
        return -1;
    for (i = 0; i < table->count; i++) {
        if (table->services[i].pid <= 0 &&
            (table->services[i].state == SERVICE_STOPPED ||
             table->services[i].state == SERVICE_EXITED ||
             table->services[i].state == SERVICE_FAILED))
            continue;
        if (!requires_service(&table->services[i], name))
            continue;
        if (stop_dependents(table, table->services[i].name, depth + 1) != 0)
            return -1;
        if (supervise_stop(table, &table->services[i]) != 0)
            return -1;
    }
    return 0;
}

/* SEEN marks the units this cascade has entered, so a requires loop is crossed once
 * and the recursion is at most table->count deep. */
static void fail_dependents(struct service_table *table, const char *name,
                            unsigned char seen[SLOP_MAX_SERVICES])
{
    int i;

    for (i = 0; i < table->count; i++) {
        struct service *svc = &table->services[i];

        if (seen[i] || !requires_service(svc, name))
            continue;
        seen[i] = 1;
        fail_dependents(table, svc->name, seen);
        if (!service_is_active(svc) || svc->state == SERVICE_STOPPING)
            continue;
        slop_log("slopinit: %s: required unit '%s' is down, stopping\n",
                 svc->name, name);
        if (supervise_stop(table, svc) != 0)
            slop_log("slopinit: %s: could not stop the failed dependent\n",
                     svc->name);
        svc->manual_stop = 1;
        svc->state = SERVICE_FAILED;
        service_note_failure(svc, "required unit '%s' is down", name);
    }
}

void supervise_fail_dependents(struct service_table *table, const char *name)
{
    unsigned char seen[SLOP_MAX_SERVICES];
    int self = service_find(table, name);

    memset(seen, 0, sizeof seen);
    if (self >= 0)
        seen[self] = 1;
    fail_dependents(table, name, seen);
}

int supervise_stop_unit(struct service_table *table, int index)
{
    if (index < 0 || index >= table->count)
        return -1;
    if (stop_dependents(table, table->services[index].name, 0) != 0)
        return -1;
    return supervise_stop(table, &table->services[index]);
}

int supervise_restart_unit(struct service_table *table, int index, const int *order,
                           int count, int *failed)
{
    unsigned char active[SLOP_MAX_SERVICES];
    int result = 0;
    int i;

    *failed = index;
    if (index < 0 || index >= table->count)
        return -1;
    for (i = 0; i < table->count; i++)
        active[i] = (unsigned char)service_is_active(&table->services[i]);
    if (supervise_stop_unit(table, index) != 0 || supervise_start_unit(table, index, 1) != 0)
        return -1;
    for (i = 0; i < count; i++) {
        int unit = order[i];

        /* Whatever else ended in the meantime was not stopped by this. */
        if (!active[unit] || service_is_active(&table->services[unit]) ||
            !table->services[unit].manual_stop)
            continue;
        if (supervise_start_unit(table, unit, 1) != 0) {
            *failed = unit;
            result = -1;
        }
    }
    return result;
}

void supervise_stop_all(struct service_table *table, const int *order, int count,
                        void (*tick)(void))
{
    int i;

    shutdown_tick = tick;
    for (i = count - 1; i >= 0; i--) {
        struct service *svc = &table->services[order[i]];

        svc->manual_stop = 1;
        if (svc->pid > 0 && svc->pid == logfwd_logger_pid())
            settle_outputs(table, NULL);
        if (svc->pid > 0 || svc->state == SERVICE_RUNNING ||
            svc->state == SERVICE_STARTING) {
            (void)supervise_stop(table, svc);
        }
    }
    shutdown_tick = NULL;
}
