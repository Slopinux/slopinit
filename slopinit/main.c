/*
 * slopinit: PID 1 (D-019). Mounts the kernel filesystems, opens the console, supervises
 * enabled service units, forwards their output to sloplogd and serves the control
 * socket. It never exits: shutdown ends in reboot(2). With `slop.rescue` on the kernel
 * command line it first runs a root shell on the console (rescue.c, D-077).
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <slopuserdb.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cad.h"
#include "control.h"
#include "logfwd.h"
#include "power.h"
#include "rescue.h"
#include "service.h"
#include "supervise.h"
#include "util.h"

#define SERVICES_AVAILABLE "/etc/slop/services/available"
#define SERVICES_ENABLED "/etc/slop/services/enabled"

/* Linux reboot(2) commands absent from this SDK's sys/reboot.h. */
#define CAD_OFF 0U
#define CAD_ON 0x89abcdefU
#define CAD_QUIET_MS 500U
/* How long the immediate restart waits for the first sync of the shutdown. A disk can hang. */
#define EARLY_SYNC_MS 3000U

static struct service_table table;
static int order[SLOP_MAX_SERVICES];
static int order_count;
static int signal_fd = -1;
static int shutting_down;
static slop_u64 cad_after;
static pid_t early_sync;
static slop_u64 early_sync_until;
static int shutdown_request;

static void ensure_dir(const char *path, mode_t mode)
{
    if (mkdir(path, mode) != 0 && errno != EEXIST)
        slop_log("slopinit: mkdir %s failed: errno %d\n", path, errno);
}

static void mount_one(const char *source, const char *target, const char *type,
                      unsigned long flags, const char *data)
{
    ensure_dir(target, 0755);
    if (mount(source, target, type, flags, data) != 0) {
        if (errno == EBUSY) {
            slop_log("slopinit: %s is already mounted\n", target);
        } else {
            slop_log("slopinit: mount %s (%s) failed: errno %d\n", target, type,
                     errno);
        }
    }
}

/* -fanalyzer does not model dup2 replacing the standard descriptors. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wanalyzer-fd-leak"
static void setup_console(void)
{
    struct stat st;
    int fd;

    if (stat("/dev/console", &st) != 0) {
        if (mknod("/dev/console", S_IFCHR | 0600, makedev(5, 1)) != 0 &&
            errno != EEXIST)
            slop_log("slopinit: mknod /dev/console failed: errno %d\n", errno);
    }
    fd = open("/dev/console", O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0)
        fd = open("/dev/ttyS0", O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        slop_log("slopinit: no console: errno %d\n", errno);
        return;
    }
    if (fd <= 2) {
        int copy = fcntl(fd, F_DUPFD, 3);

        if (copy < 0) {
            slop_log("slopinit: cannot move the console fd: errno %d\n", errno);
            return;
        }
        (void)close(fd);
        fd = copy;
    }
    if (dup2(fd, 0) != 0)
        slop_log("slopinit: dup2 console stdin failed: errno %d\n", errno);
    if (dup2(fd, 1) != 1)
        slop_log("slopinit: dup2 console stdout failed: errno %d\n", errno);
    if (dup2(fd, 2) != 2)
        slop_log("slopinit: dup2 console stderr failed: errno %d\n", errno);
    if (close(fd) != 0)
        slop_log("slopinit: close console failed: errno %d\n", errno);
}
#pragma GCC diagnostic pop

static void set_environment(void)
{
    static const char *const entries[] = {
        "PATH=/bin",
        "HOME=/root",
        "USER=root",
        "SHELL=/bin/slopsh",
        "TERM=linux",
        "PWD=/"
    };
    size_t i;

    for (i = 0; i < sizeof entries / sizeof entries[0]; i++) {
        char name[32];
        const char *equals = strchr(entries[i], '=');
        size_t len;

        if (equals == NULL)
            continue;
        len = (size_t)(equals - entries[i]);
        if (len >= sizeof name)
            len = sizeof name - 1;
        memcpy(name, entries[i], len);
        name[len] = '\0';
        if (setenv(name, equals + 1, 1) != 0)
            slop_log("slopinit: setenv %s failed: errno %d\n", name, errno);
    }
}

static void setup_signals(void)
{
    sigset_t set;

    (void)sigemptyset(&set);
    (void)sigaddset(&set, SIGCHLD);
    (void)sigaddset(&set, SIGTERM);
    (void)sigaddset(&set, SIGINT);
    (void)sigaddset(&set, SIGHUP);
    if (sigprocmask(SIG_BLOCK, &set, NULL) != 0) {
        slop_log("slopinit: sigprocmask failed: errno %d\n", errno);
        return;
    }
    signal_fd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
    if (signal_fd < 0) {
        slop_log("slopinit: signalfd failed: errno %d\n", errno);
        return;
    }
    /* Linux reboot(2), LINUX_REBOOT_CMD_CAD_OFF: send SIGINT to PID 1
     * instead of restarting before services stop and filesystems sync. */
    if (getpid() == 1 && slop_reboot(CAD_OFF) != 0)
        slop_log("slopinit: cannot disable immediate Ctrl-Alt-Del: errno %d\n", errno);
}

static int read_request(void)
{
    struct signalfd_siginfo info;

    while (signal_fd >= 0) {
        ssize_t n = read(signal_fd, &info, sizeof info);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;
            slop_log("slopinit: signalfd read failed: errno %d\n", errno);
            return 0;
        }
        if (n == 0)
            return 0;
        switch (info.ssi_signo) {
        case SIGTERM:
            return 1;
        case SIGINT: {
            /* signalfd may deliver SIGINT before a pending SIGTERM.
             * Preserve poweroff priority without looping on repeats. */
            sigset_t pending;
            if (sigpending(&pending) == 0 && sigismember(&pending, SIGTERM) == 1)
                return 1;
            return 2;
        }
        case SIGHUP:
            slop_log("slopinit: SIGHUP ignored (reload is not implemented)\n");
            break;
        case SIGCHLD:
            break;
        default:
            break;
        }
    }
    return 0;
}

static void handle_signals(void)
{
    if (!shutdown_request)
        shutdown_request = read_request();
    if (shutdown_request)
        slop_log("slopinit: %s\n", shutdown_request == 1 ? "SIGTERM: poweroff" : "SIGINT: reboot");
}

static void begin_shutdown(void)
{
    if (shutting_down)
        return;
    shutting_down = 1;
    cad_after = slop_now_ms() + CAD_QUIET_MS;
    cad_watch_keys();
    /* People press Ctrl-Alt-Del again when a service needs long to stop. What was written before the first
     * press must be on the disk by then (slopinit-012). A child does it, because sync() can take long. */
    early_sync_until = slop_now_ms() + EARLY_SYNC_MS;
    early_sync = fork();
    if (early_sync == 0) {
        sync();
        _exit(0);
    }
    if (early_sync < 0)
        slop_log("slopinit: fork for the first sync failed: errno %d\n", errno);
}

static int early_sync_running(slop_u64 now)
{
    /* The waits for services reap it too, and then this fails with ECHILD. */
    if (early_sync > 0 && waitpid(early_sync, NULL, WNOHANG) != 0)
        early_sync = 0;
    return early_sync > 0 && now < early_sync_until;
}

/* Linux sends SIGINT for each keyboard repeat, with no release event.
 * Drain repeats during every shutdown, including one requested by slopctl.
 * The first repeat can arrive later than the quiet interval. Check
 * the physical key state before giving the keyboard back to the kernel. */
static void shutdown_signals(void)
{
    struct signalfd_siginfo info;

    if (cad_after == 0 || signal_fd < 0)
        return;
    /* A signal flood must not keep us from stopping services or syncing. */
    for (int i = 0; i < 16; i++) {
        slop_u64 now = slop_now_ms();
        ssize_t n = read(signal_fd, &info, sizeof info);

        if (n == (ssize_t)sizeof info) {
            if (info.ssi_signo == SIGINT)
                cad_after = slop_now_ms() + CAD_QUIET_MS;
            continue;
        }
        if (n < 0 && errno == EAGAIN && now >= cad_after) {
            if (early_sync_running(now) || !cad_keys_released()) {
                cad_after = now + 50;
                return;
            }
            sigset_t pending;
            if (sigpending(&pending) != 0 || sigismember(&pending, SIGINT) != 0)
                return;
            cad_after = 0;
            if (getpid() == 1 && slop_reboot(CAD_ON) != 0)
                slop_log("slopinit: cannot arm emergency Ctrl-Alt-Del: errno %d\n", errno);
            else
                slop_log("slopinit: Ctrl-Alt-Del now restarts at once, without waiting for the services\n");
        }
        return;
    }
}

static void rescue_cleanup_tick(void)
{
    if (!shutdown_request)
        shutdown_request = read_request();
    if (shutdown_request) {
        begin_shutdown();
        shutdown_signals();
    }
}

static void unmount_and_sync(void)
{
    /* PID 1 keeps its console descriptors open on /dev/console for the final
     * log lines, which holds devtmpfs busy; detach /dev instead of failing
     * with EBUSY (#161). */
    static const struct {
        const char *path;
        int flags;
    } mount_points[] = {
        { "/run", 0 },
        { "/dev", MNT_DETACH },
        { "/sys", 0 },
        { "/proc", 0 },
        { "/tmp", 0 }
    };
    size_t i;

    for (i = 0; i < sizeof mount_points / sizeof mount_points[0]; i++) {
        if (umount2(mount_points[i].path, mount_points[i].flags) != 0 &&
            errno != EINVAL && errno != ENOENT)
            slop_log("slopinit: umount %s failed: errno %d\n",
                     mount_points[i].path, errno);
    }
    sync();
}

/* A quick stop can finish while Delete is still repeating. Start the
 * filesystem work immediately, keeping PID 1 free to read repeats even
 * if the disk stalls. The child shares our mount namespace. */
static void finish_filesystems(void)
{
    shutdown_signals();
    if (cad_after == 0 || signal_fd < 0) {
        unmount_and_sync();
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        unmount_and_sync();
        _exit(0);
    }
    if (pid < 0) {
        slop_log("slopinit: fork for sync failed: errno %d\n", errno);
        unmount_and_sync();
        return;
    }
    for (;;) {
        int status;
        pid_t done = waitpid(pid, &status, cad_after ? WNOHANG : 0);

        if (done == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0)
            return;
        if (done < 0 && errno == EINTR)
            continue;
        if (done != 0) {
            slop_log("slopinit: sync child failed; retrying in PID 1\n");
            unmount_and_sync();
            return;
        }
        struct pollfd signals = { .fd = signal_fd, .events = POLLIN };
        slop_u64 now = slop_now_ms();
        int timeout = cad_after > now ? (int)(cad_after - now) : 0;
        if (poll(&signals, 1, timeout) < 0 && errno != EINTR)
            slop_log("slopinit: poll during sync failed: errno %d\n", errno);
        shutdown_signals();
    }
}

static void shutdown_system(int command)
{
    begin_shutdown();
    /* The interactive services end now, and people wait for the last line before they switch off. */
    slop_log_console(1);
    slop_log("slopinit: %s: stopping services\n",
             command == 2 ? "reboot" : "poweroff");
    /* Send the request and the reason while the journal is still running. */
    logfwd_flush();
    supervise_stop_all(&table, order, order_count, shutdown_signals);
    control_close();
    finish_filesystems();
    slop_log("slopinit: %s\n", command == 2 ? "rebooting" : "powering off");
    (void)slop_reboot(command == 2 ? SLOP_REBOOT_RESTART : SLOP_REBOOT_POWER_OFF);
    slop_log("slopinit: reboot(2) failed: errno %d\n", errno);
    for (;;) {
        struct timespec ts = { 1, 0 };

        shutdown_signals();
        (void)nanosleep(&ts, NULL);
    }
}

static void log_load_errors(void)
{
    if (table.errors != 0) {
        slop_log("slopinit: %d service configuration error(s)\n", table.errors);
    }
}

int main(int argc, char **argv)
{
    struct control_context control;
    int control_socket;
    int i;

    (void)argc;
    (void)argv;
    logfwd_init();
    (void)umask(022);
    /* PID 1 resolves unit users and groups only from root-owned, safe databases
     * (D-076); as root this is the library's default, stated here explicitly. */
    if (slop_userdb_require_trusted(0) != 0)
        slop_log("slopinit: cannot enable trusted database reads: errno %d\n", errno);
    slop_log("slopinit: boot (pid %d)\n", (int)getpid());
    ensure_dir("/proc", 0755);
    ensure_dir("/sys", 0755);
    ensure_dir("/dev", 0755);
    ensure_dir("/run", 0755);
    ensure_dir("/tmp", 01777);
    mount_one("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, NULL);
    setup_console();
    mount_one("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
    mount_one("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
    /* Without mode= a tmpfs root is 1777: any user could fill /run or squat on the
     * names root daemons create there. Root-only writes, and a size cap. */
    mount_one("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=10%");
    mount_one("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, NULL);
    if (chmod("/tmp", 01777) != 0)
        slop_log("slopinit: chmod /tmp failed: errno %d\n", errno);
    set_environment();
    if (chdir("/") != 0)
        slop_log("slopinit: chdir / failed: errno %d\n", errno);
    setup_signals();
    logfwd_flush();

    /* slop.rescue: a root shell before any unit or account database is read, to
     * repair a broken /etc/passwd, /etc/group or /etc/shadow (D-077). A SIGTERM or
     * SIGINT sent to PID 1 from that shell powers off or reboots without units. */
    if (rescue_requested()) {
        rescue_run(rescue_cleanup_tick);
        handle_signals();
        if (shutdown_request != 0)
            shutdown_system(shutdown_request);
        logfwd_flush();
    }

    (void)service_load(&table, SERVICES_AVAILABLE, SERVICES_ENABLED);
    order_count = service_order(&table, order, SLOP_MAX_SERVICES);
    if (order_count < 0)
        order_count = 0;
    log_load_errors();

    control.table = &table;
    control.order = order;
    control.order_count = &order_count;
    control.shutdown_request = 0;
    control_socket = control_init();
    if (control_socket < 0)
        slop_log("slopinit: control socket unavailable\n");

    (void)supervise_start_enabled(&table, order, order_count);
    handle_signals();
    if (shutdown_request != 0)
        shutdown_system(shutdown_request);
    slop_log("slopinit: boot complete (%d unit(s))\n", table.count);

    while (!shutting_down) {
        struct pollfd fds[2 + SLOP_MAX_SERVICES * 3 + 8 + POWER_DEVICES + 1];
        int indexes[2 + SLOP_MAX_SERVICES * 3 + 8 + POWER_DEVICES + 1];
        int is_err[2 + SLOP_MAX_SERVICES * 3 + 8 + POWER_DEVICES + 1];
        int control_clients[8];
        int power_devices[POWER_DEVICES];
        int client_count;
        int device_count;
        int count = 0;
        int timeout = 250;
        int ret;
        slop_u64 now;

        if (signal_fd >= 0) {
            fds[count].fd = signal_fd;
            fds[count].events = POLLIN;
            fds[count].revents = 0;
            indexes[count] = -1;
            is_err[count] = 0;
            count++;
        }
        if (control_socket >= 0) {
            fds[count].fd = control_socket;
            fds[count].events = POLLIN;
            fds[count].revents = 0;
            indexes[count] = -1;
            is_err[count] = 0;
            count++;
        }
        client_count = control_client_fds(control_clients, 8);
        for (i = 0; i < client_count; i++) {
            fds[count].fd = control_clients[i];
            fds[count].events = POLLIN;
            fds[count].revents = 0;
            indexes[count] = -2;
            is_err[count] = 0;
            count++;
        }
        /* Reads a press, which wakes the poll below up, and turns it into SIGTERM. */
        (void)power_button();
        device_count = power_fds(power_devices);
        for (i = 0; i < device_count; i++) {
            fds[count].fd = power_devices[i];
            fds[count].events = POLLIN;
            fds[count].revents = 0;
            indexes[count] = -3;
            is_err[count] = 0;
            count++;
        }
        for (i = 0; i < table.count; i++) {
            if (table.services[i].out_fd >= 0 && !table.services[i].blocked) {
                fds[count].fd = table.services[i].out_fd;
                fds[count].events = POLLIN;
                fds[count].revents = 0;
                indexes[count] = i;
                is_err[count] = 0;
                count++;
            }
            if (table.services[i].err_fd >= 0 && !table.services[i].blocked) {
                fds[count].fd = table.services[i].err_fd;
                fds[count].events = POLLIN;
                fds[count].revents = 0;
                indexes[count] = i;
                is_err[count] = 1;
                count++;
            }
            if (table.services[i].notify_fd >= 0) {
                fds[count].fd = supervise_notify_fd(&table.services[i]);
                fds[count].events = POLLIN;
                fds[count].revents = 0;
                indexes[count] = i;
                is_err[count] = 2;
                count++;
            }
        }
        /* Only to wake up: the flush below does the rest. */
        fds[count].fd = logfwd_waiting_fd();
        if (fds[count].fd >= 0) {
            fds[count].events = POLLOUT;
            fds[count].revents = 0;
            indexes[count] = -4;
            is_err[count] = 0;
            count++;
        }
        now = slop_now_ms();
        for (i = 0; i < table.count; i++) {
            if (table.services[i].state == SERVICE_RESTARTING &&
                table.services[i].restart_at_ms > now) {
                slop_u64 wait = table.services[i].restart_at_ms - now;

                if (wait < (slop_u64)timeout)
                    timeout = (int)wait;
            }
        }

        ret = poll(fds, (nfds_t)count, timeout);
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            slop_log("slopinit: poll failed: errno %d\n", errno);
            continue;
        }
        for (i = 0; i < count; i++) {
            if (fds[i].revents == 0)
                continue;
            if (indexes[i] == -2 || (indexes[i] < 0 && fds[i].fd == control_socket)) {
                control_handle(&control);
                if (control.shutdown_request != 0)
                    shutdown_request = control.shutdown_request;
            } else if (indexes[i] < 0) {
                /* The power button and the logger only wake the loop up. */
                if (fds[i].fd == signal_fd)
                    handle_signals();
            } else if (indexes[i] < table.count) {
                struct service *svc = &table.services[indexes[i]];

                if (is_err[i] == 2) {
                    if (fds[i].fd == supervise_notify_fd(svc))
                        (void)supervise_notify_event(svc);
                } else {
                    int current = is_err[i] ? svc->err_fd : svc->out_fd;

                    if (current == fds[i].fd)
                        supervise_read(svc);
                }
            }
            /* Once signalfd consumes SIGINT, a synchronous START cannot see
             * it in sigpending(). Do not dispatch another client or timer. */
            if (shutdown_request != 0)
                shutdown_system(shutdown_request);
        }
        rescue_login_check(&table, order, &order_count);
        supervise_reap(&table, shutting_down);
        supervise_timers(&table, shutting_down);
        logfwd_flush();
        supervise_read_blocked(&table);
    }
    return 0;
}
