#include "power.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "logfwd.h"
#include "util.h"

/* Linux evdev on x86_64 (Documentation/input in the kernel, D-006). */
struct input_event {
    int64_t seconds;
    int64_t microseconds;
    uint16_t type;
    uint16_t code;
    int32_t value;
};
struct input_mask {
    uint32_t type;
    uint32_t size;
    uint64_t codes;
};
_Static_assert(sizeof(struct input_event) == 24 && sizeof(struct input_mask) == 16, "evdev ABI");
#define EV_SYN 0
#define EV_KEY 1
#define KEY_POWER 116
#define KEY_BYTES 16 /* bits 0 to 127 */
#define EVIOCGBIT_KEY 0x80104521UL /* EVIOCGBIT(EV_KEY, KEY_BYTES) */
#define EVIOCSMASK 0x40104593UL

#define EVENT_NUMBERS 64
/* A new device can come in the same clock tick as the last look at the directory. */
#define SECOND_LOOK_MS 1000U

static struct {
    int fd;
    int number;
} devices[POWER_DEVICES];
static int device_count;
static struct timespec seen;
static slop_u64 look_again_ms;

static int is_open(int number)
{
    int i;

    for (i = 0; i < device_count; i++) {
        if (devices[i].number == number)
            return 1;
    }
    return 0;
}

/* Ask for nothing but the power key, so that PID 1 neither wakes up for what is typed on a keyboard nor
 * sees it. Without this (an older kernel) the other events are only skipped. The mask belongs to this
 * descriptor: every other program gets all events as before. */
static void only_power(int fd)
{
    unsigned char types[8] = { 1 << EV_KEY };
    unsigned char keys[KEY_BYTES] = { 0 };
    struct input_mask mask = { EV_KEY, sizeof keys, (uintptr_t)keys };

    keys[KEY_POWER / 8] = 1 << (KEY_POWER % 8);
    (void)ioctl(fd, EVIOCSMASK, &mask);
    mask.type = EV_SYN; /* the types themselves */
    mask.size = sizeof types;
    mask.codes = (uintptr_t)types;
    (void)ioctl(fd, EVIOCSMASK, &mask);
}

static void scan(void)
{
    struct stat st;
    slop_u64 now = slop_now_ms();
    int number;

    if (stat("/dev/input", &st) != 0)
        return;
    if (st.st_mtim.tv_sec != seen.tv_sec || st.st_mtim.tv_nsec != seen.tv_nsec) {
        seen = st.st_mtim;
        look_again_ms = now + SECOND_LOOK_MS;
    } else if (look_again_ms == 0 || now < look_again_ms) {
        return;
    } else {
        look_again_ms = 0;
    }
    for (number = 0; number < EVENT_NUMBERS && device_count < POWER_DEVICES; number++) {
        unsigned char keys[KEY_BYTES] = { 0 };
        char path[32];
        int fd;

        if (is_open(number))
            continue;
        (void)snprintf(path, sizeof path, "/dev/input/event%d", number);
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0)
            continue;
        if (ioctl(fd, EVIOCGBIT_KEY, keys) < 0 ||
            (keys[KEY_POWER / 8] & (1 << (KEY_POWER % 8))) == 0) {
            (void)close(fd);
            continue;
        }
        only_power(fd);
        devices[device_count].fd = fd;
        devices[device_count].number = number;
        device_count++;
    }
}

int power_fds(int *fds)
{
    int i;

    for (i = 0; i < device_count; i++)
        fds[i] = devices[i].fd;
    return device_count;
}

static int pressed_now(void)
{
    int pressed = 0;
    int i = 0;

    while (i < device_count) {
        struct input_event event;
        ssize_t n = read(devices[i].fd, &event, sizeof event);

        if (n == (ssize_t)sizeof event) {
            if (event.type == EV_KEY && event.code == KEY_POWER && event.value == 1)
                pressed = 1;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EAGAIN) {
            i++;
            continue;
        }
        /* The device is gone. */
        (void)close(devices[i].fd);
        devices[i] = devices[--device_count];
    }
    return pressed;
}

int power_button(void)
{
    /* The host tests run code that calls this. */
    if (getpid() != 1)
        return 0;
    scan();
    if (!pressed_now())
        return 0;
    slop_log("slopinit: power button: poweroff\n");
    if (kill(1, SIGTERM) != 0)
        slop_log("slopinit: cannot signal the poweroff: errno %d\n", errno);
    return 1;
}
