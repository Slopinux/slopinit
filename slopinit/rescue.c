/*
 * Boot-time rescue shell (D-077).
 *
 * With the word `slop.rescue` on the kernel command line, PID 1 starts a root slopsh
 * on the console after it has mounted /dev, /proc, /sys, /run and /tmp and before it
 * reads any unit or account database. The shell needs no login, so a broken
 * /etc/passwd, /etc/group or /etc/shadow can be repaired with the tools in the image.
 * When the shell exits, every process it left running (background jobs, daemons
 * started by hand; all of them root) is stopped first: SIGTERM and SIGCONT to every
 * process, at most RESCUE_TERM_WAIT_MS to exit, then SIGKILL and at most
 * RESCUE_KILL_WAIT_MS. Only then does the normal boot continue: units are loaded from
 * the repaired files and the login prompt appears. SIGINT (including Ctrl-Alt-Del)
 * requests a clean restart even with a busy shell, and the power button a clean poweroff. SIGTERM is acted on at shell exit.
 *
 * This adds no privilege: whoever can edit the kernel command line can already boot
 * with init=/bin/slopsh. The option only makes that path usable (mounts, a
 * controlling terminal, a clean way back to a normal boot).
 *
 * The rescue login at the end of this file is something else (slopinit-005): it comes by itself when no login
 * service works, so it asks for root's password.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <slopio.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "logfwd.h"
#include "power.h"
#include "rescue.h"
#include "service.h"
#include "supervise.h"
#include "util.h"

#define RESCUE_OPTION "slop.rescue"
#define RESCUE_SHELL "/bin/slopsh"
#define RESCUE_LOGIN "/bin/login"
#define CMDLINE_MAX 4096
/* How long the processes left by the rescue shell get to exit after SIGTERM, and how
 * long PID 1 waits for them after SIGKILL, in milliseconds. */
#define RESCUE_TERM_WAIT_MS 3000L
#define RESCUE_KILL_WAIT_MS 5000L
#define RESCUE_POLL_MS 50L

int rescue_requested(void)
{
    char cmdline[CMDLINE_MAX];
    size_t used = 0;
    size_t option = strlen(RESCUE_OPTION);
    size_t i = 0;
    int fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);

    if (fd < 0) {
        slop_log("slopinit: cannot read /proc/cmdline: errno %d\n", errno);
        return 0;
    }
    while (used < sizeof cmdline - 1) {
        ssize_t got = read(fd, cmdline + used, sizeof cmdline - 1 - used);

        if (got < 0) {
            if (errno == EINTR)
                continue;
            slop_log("slopinit: cannot read /proc/cmdline: errno %d\n", errno);
            (void)close(fd);
            return 0;
        }
        if (got == 0)
            break;
        used += (size_t)got;
    }
    if (close(fd) != 0)
        slop_log("slopinit: close /proc/cmdline failed: errno %d\n", errno);
    cmdline[used] = '\0';

    /* Whole words only: "slop.rescue=0" or "xslop.rescue" do not count. */
    while (i < used) {
        size_t start;

        while (i < used && (cmdline[i] == ' ' || cmdline[i] == '\t' ||
                            cmdline[i] == '\n'))
            i++;
        start = i;
        while (i < used && cmdline[i] != ' ' && cmdline[i] != '\t' &&
               cmdline[i] != '\n')
            i++;
        if (i - start == option && memcmp(cmdline + start, RESCUE_OPTION, option) == 0)
            return 1;
    }
    return 0;
}

/* -fanalyzer does not model dup2 replacing the standard descriptors. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wanalyzer-fd-leak"
static void child_exec_shell(void)
{
    static const char message[] = "slopinit: rescue shell: cannot start /bin/slopsh\n";
    char *argv[2];
    sigset_t empty;
    int console;

    if (setsid() < 0)
        goto fail;
    if (sigemptyset(&empty) != 0 || sigprocmask(SIG_SETMASK, &empty, NULL) != 0)
        goto fail;
    console = slop_open_console_tty();
    if (console < 0)
        goto fail;
    if (dup2(console, 0) != 0 || dup2(console, 1) != 1 || dup2(console, 2) != 2)
        goto fail;
    if (console > 2 && close(console) != 0)
        goto fail;
    if (chdir("/root") != 0 && chdir("/") != 0)
        goto fail;
    argv[0] = (char *)RESCUE_SHELL;
    argv[1] = NULL;
    execve(RESCUE_SHELL, argv, environ);
fail:
    (void)slop_write_all(2, message, sizeof message - 1);
    _exit(127);
}
#pragma GCC diagnostic pop

/*
 * Reap children until PID 1 has none left (1) or `wait_ms` milliseconds have passed
 * (0). Nothing else runs yet, so every process left is a child of PID 1: the shell's
 * orphans are reparented to it, and their own children when they die.
 */
static int reap_all(long wait_ms, unsigned long *reaped, void (*tick)(void))
{
    long waited = 0;

    for (;;) {
        int status;
        pid_t done;
        struct timespec pause;

        tick();
        done = waitpid(-1, &status, WNOHANG);
        if (done > 0) {
            (*reaped)++;
            continue;
        }
        if (done < 0) {
            if (errno == EINTR)
                continue;
            if (errno == ECHILD)
                return 1;
            slop_log("slopinit: rescue: waitpid failed: errno %d\n", errno);
            return 0;
        }
        if (waited >= wait_ms)
            return 0;
        pause.tv_sec = 0;
        pause.tv_nsec = RESCUE_POLL_MS * 1000000L;
        (void)nanosleep(&pause, NULL);
        waited += RESCUE_POLL_MS;
    }
}

/*
 * Stop everything the rescue shell left running before the normal boot starts units:
 * those processes run as root with no login, and nothing would ever stop them
 * (D-077). kill(-1, ...) from PID 1 reaches every process but PID 1 itself; kernel
 * threads ignore it. Bounded by RESCUE_TERM_WAIT_MS + RESCUE_KILL_WAIT_MS.
 */
static void stop_leftovers(void (*tick)(void))
{
    unsigned long reaped = 0;

    if (reap_all(0, &reaped, tick))
        return;
    slop_log("slopinit: rescue: stopping the processes the rescue shell left running\n");
    if (kill(-1, SIGTERM) != 0 && errno != ESRCH)
        slop_log("slopinit: rescue: SIGTERM to all failed: errno %d\n", errno);
    /* A stopped process acts on SIGTERM only once it is continued. */
    if (kill(-1, SIGCONT) != 0 && errno != ESRCH)
        slop_log("slopinit: rescue: SIGCONT to all failed: errno %d\n", errno);
    if (!reap_all(RESCUE_TERM_WAIT_MS, &reaped, tick)) {
        slop_log("slopinit: rescue: processes still running %ld ms after SIGTERM; "
                 "sending SIGKILL\n", RESCUE_TERM_WAIT_MS);
        if (kill(-1, SIGKILL) != 0 && errno != ESRCH)
            slop_log("slopinit: rescue: SIGKILL to all failed: errno %d\n", errno);
        if (!reap_all(RESCUE_KILL_WAIT_MS, &reaped, tick))
            slop_log("slopinit: rescue: processes still running %ld ms after SIGKILL; "
                     "continuing the boot\n", RESCUE_KILL_WAIT_MS);
    }
    slop_log("slopinit: rescue: %lu leftover process(es) ended\n", reaped);
}

void rescue_run(void (*cleanup_tick)(void))
{
    pid_t pid;
    int status = 0;

    slop_log("slopinit: rescue mode (" RESCUE_OPTION "): root shell on the console, "
             "no login and no units\n");
    slop_log("slopinit: repair the databases, run 'slopuser check', then exit the "
             "shell to continue the boot\n");
    pid = fork();
    if (pid < 0) {
        slop_log("slopinit: rescue shell: fork failed: errno %d\n", errno);
        return;
    }
    if (pid == 0)
        child_exec_shell();

    /* Reap everything until the shell itself exits: orphans of the shell's commands
     * are reparented to PID 1 while it waits here. */
    for (;;) {
        sigset_t pending;
        pid_t done = waitpid(-1, &status, WNOHANG);

        if (done == pid)
            break;
        if (done < 0) {
            if (errno == EINTR)
                continue;
            slop_log("slopinit: rescue shell: waitpid failed: errno %d\n", errno);
            return;
        }
        /* Cleanup services signalfd, with SIGINT or the SIGTERM of the power button,
         * even while the shell is still alive. */
        if (power_button() ||
            (sigpending(&pending) == 0 && sigismember(&pending, SIGINT) == 1)) {
            stop_leftovers(cleanup_tick);
            return;
        }
        if (done == 0) {
            struct timespec delay = { 0, RESCUE_POLL_MS * 1000000L };

            (void)nanosleep(&delay, NULL);
        }
    }
    if (WIFEXITED(status))
        slop_log("slopinit: rescue shell exited with status %d; continuing the boot\n",
                 WEXITSTATUS(status));
    else
        slop_log("slopinit: rescue shell ended by signal %d; continuing the boot\n",
                 WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    stop_leftovers(cleanup_tick);
}

static void add_login(struct service_table *table, const char *tty)
{
    char name[SLOP_NAME_MAX];
    struct service *svc;

    if (table->count >= SLOP_MAX_SERVICES || strlen(tty) >= sizeof svc->tty)
        return;
    (void)snprintf(name, sizeof name, "rescue-login%s%s", tty[0] != '\0' ? "-" : "", tty);
    if (service_find(table, name) >= 0)
        return;
    svc = service_add(table, name);
    svc->rescue = 1;
    svc->enabled = 1;
    (void)snprintf(svc->description, sizeof svc->description,
                   "Login of root, because no login service works");
    (void)snprintf(svc->exec, sizeof svc->exec, RESCUE_LOGIN);
    (void)snprintf(svc->args[0], sizeof svc->args[0], "root");
    svc->arg_count = 1;
    svc->console = SERVICE_CONSOLE_INTERACTIVE;
    (void)snprintf(svc->tty, sizeof svc->tty, "%s", tty);
    svc->has_tty = tty[0] != '\0';
    svc->stop_timeout_ms = 1000;
    service_build_argv(svc);
}

static void tell(const char *tty, const char *text)
{
    char path[64];
    int fd;

    (void)snprintf(path, sizeof path, "/dev/%s", tty);
    fd = open(path, O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return;
    (void)slop_write_all(fd, text, strlen(text)); /* a terminal that takes nothing now goes without it */
    (void)close(fd);
}

/* One for each console of the kernel, such as "tty0 ttyS0", because nobody can know which of them the person
 * in front of the computer uses. The last one is /dev/console and has the text already. */
static void add_logins(struct service_table *table, const char *text)
{
    char active[128];
    char *save = NULL;
    char *tty;
    char *next;
    ssize_t n = -1;
    int fd = open("/sys/class/tty/console/active", O_RDONLY | O_CLOEXEC);

    if (fd >= 0) {
        n = read(fd, active, sizeof active - 1);
        (void)close(fd);
    }
    active[n > 0 ? n : 0] = '\0';
    tty = strtok_r(active, " \n", &save);
    if (tty == NULL)
        add_login(table, "");
    for (; tty != NULL; tty = next) {
        next = strtok_r(NULL, " \n", &save);
        /* tty0 is the screen that is shown, but Linux never makes it a controlling terminal. */
        if (strcmp(tty, "tty0") == 0)
            tty = "tty1";
        if (!slop_valid_name(tty))
            continue;
        if (next != NULL)
            tell(tty, text);
        add_login(table, tty);
    }
}

void rescue_login_check(struct service_table *table, int *order, int *order_count)
{
    static const char text[] = "slopinit: no login service works; log in as root here, repair the files in "
                               "/etc/slop/services and type 'slopctl reload'\n";
    static int started;
    int lost = service_login_lost(table);
    int i;

    if (lost == started)
        return;
    started = lost;
    for (i = 0; i < table->count; i++) {
        struct service *svc = &table->services[i];

        if (svc->rescue) {
            svc->restart = lost ? RESTART_ALWAYS : RESTART_NO;
            if (!lost && svc->state == SERVICE_RESTARTING)
                svc->state = SERVICE_STOPPED;
        } else if (lost && svc->console == SERVICE_CONSOLE_INTERACTIVE &&
                   svc->state == SERVICE_RESTARTING) {
            /* Its next start would take the terminal away from the rescue login. */
            svc->state = SERVICE_FAILED;
        }
    }
    if (!lost)
        return;
    slop_log_console(1);
    if (access(RESCUE_LOGIN, X_OK) != 0) {
        slop_log("slopinit: no login service works, and there is no " RESCUE_LOGIN "\n");
        return;
    }
    slop_log("%s", text);
    add_logins(table, text);
    table->quiet = 1;
    i = service_order(table, order, SLOP_MAX_SERVICES);
    *order_count = i < 0 ? 0 : i;
    for (i = 0; i < table->count; i++) {
        struct service *svc = &table->services[i];

        if (svc->rescue) {
            svc->restart = RESTART_ALWAYS;
            (void)supervise_start(table, svc, 0);
        }
    }
}
