#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "util.h"

slop_u64 slop_now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (slop_u64)ts.tv_sec * 1000ULL + (slop_u64)ts.tv_nsec / 1000000ULL;
}

/* Ctrl-S can stop a tty indefinitely. Share one 500 ms deadline across
 * a burst of writes. A timeout disables waiting until a write succeeds;
 * a quiet interval between EAGAINs starts a new budget. The journal
 * receives the record independently of this console copy. */
void slop_console_write(const char *data, size_t len)
{
    enum { WAIT_MS = 500 };
    static int nonblocking;
    static slop_u64 deadline, last_busy;
    static int stalled;

    /* Early boot messages use the descriptor inherited from Linux.
     * setup_console replaces it with a new O_NONBLOCK open. */
    if (!nonblocking) {
        int flags = fcntl(1, F_GETFL);
        if (flags < 0 || fcntl(1, F_SETFL, flags | O_NONBLOCK) != 0)
            return;
        nonblocking = 1;
    }
    while (len > 0) {
        ssize_t n = write(1, data, len);
        if (n > 0) {
            data += n;
            len -= (size_t)n;
            stalled = 0;
            continue;
        }
        if (n == 0 || errno != EAGAIN || stalled)
            return;
        slop_u64 now = slop_now_ms();
        if (deadline == 0 || now - last_busy > WAIT_MS)
            deadline = now + WAIT_MS;
        last_busy = now;
        struct pollfd out = { .fd = 1, .events = POLLOUT };
        /* Even a writable poll can race another writer. Require progress
         * before polling again. */
        stalled = 1;
        if (now == 0 || now >= deadline ||
            poll(&out, 1, (int)(deadline - now)) != 1 || !(out.revents & POLLOUT))
            return;
    }
}

slop_u64 slop_realtime_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return 0;
    return (slop_u64)ts.tv_sec * 1000000000ULL + (slop_u64)ts.tv_nsec;
}

int slop_parse_uint(const char *text, unsigned int *value)
{
    unsigned long long number = 0;

    if (text == NULL || *text == '\0')
        return -1;
    while (*text != '\0') {
        unsigned int digit;

        if (*text < '0' || *text > '9')
            return -1;
        digit = (unsigned int)(*text - '0');
        if (number > (0xffffffffULL - digit) / 10ULL)
            return -1;
        number = number * 10ULL + digit;
        text++;
    }
    *value = (unsigned int)number;
    return 0;
}

int slop_valid_name(const char *name)
{
    size_t len = 0;

    if (name == NULL || name[0] == '\0')
        return 0;
    while (name[len] != '\0') {
        char c = name[len];

        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
        len++;
        if (len >= 64)
            return 0;
    }
    return 1;
}

const char *slop_exit_text(char text[SLOP_EXIT_TEXT_MAX], int status)
{
    if (WIFSIGNALED(status))
        (void)snprintf(text, SLOP_EXIT_TEXT_MAX, "killed by signal %d", WTERMSIG(status));
    else
        (void)snprintf(text, SLOP_EXIT_TEXT_MAX, "status %d", WEXITSTATUS(status));
    return text;
}

int slop_mkdir_p(const char *path)
{
    char copy[256];
    size_t len;
    size_t i;

    if (path == NULL || path[0] != '/')
        return -1;
    len = 0;
    while (path[len] != '\0' && len + 1 < sizeof copy) {
        copy[len] = path[len];
        len++;
    }
    if (path[len] != '\0') {
        errno = ENAMETOOLONG;
        return -1;
    }
    copy[len] = '\0';

    for (i = 1; i <= len; i++) {
        if (copy[i] == '/' || copy[i] == '\0') {
            char saved = copy[i];

            copy[i] = '\0';
            if (mkdir(copy, 0755) != 0 && errno != EEXIST) {
                copy[i] = saved;
                return -1;
            }
            copy[i] = saved;
        }
    }
    return 0;
}

int slop_open_console_tty(void)
{
    char active[128];
    char path[160];
    int fd = open("/sys/class/tty/console/active", O_RDONLY | O_CLOEXEC);

    if (fd >= 0) {
        ssize_t n = read(fd, active, sizeof active - 1);
        int closed = close(fd);

        if (n > 0 && closed == 0) {
            size_t end = (size_t)n;
            size_t start;
            int valid = 1;

            while (end > 0 && (active[end - 1] == '\n' || active[end - 1] == ' '))
                end--;
            start = end;
            while (start > 0 && active[start - 1] != ' ')
                start--;
            for (size_t i = start; i < end; i++) {
                char c = active[i];

                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9')))
                    valid = 0;
            }
            active[end] = '\0';
            if (valid && end > start &&
                snprintf(path, sizeof path, "/dev/%s", active + start) <
                    (int)sizeof path) {
                int tty = open(path, O_RDWR);

                if (tty >= 0)
                    return tty;
            }
        }
    }
    return open("/dev/console", O_RDWR);
}
