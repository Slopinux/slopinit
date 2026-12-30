/* Linux evdev, x86_64 (D-006). A quiet signalfd cannot distinguish a
 * released key from a keyboard with a long initial repeat delay. Query
 * current state only during shutdown; never read the input event stream. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "cad.h"
#include "logfwd.h"

#define INPUT_FLAGS (O_RDONLY | O_CLOEXEC | O_NOFOLLOW)
#define EVIOCGBIT_KEY_16 0x80104521UL
#define EVIOCGKEY_16     0x80104518UL
#define KEY_KPDOT 83
#define KEY_DELETE 111

static int input = -1;

void cad_watch_keys(void)
{
    input = open("/dev/input", INPUT_FLAGS | O_DIRECTORY);
    if (input < 0)
        slop_log("slopinit: cannot check Ctrl-Alt-Del release: errno %d\n", errno);
}

static int has_delete(const unsigned char *bits)
{
    return (bits[KEY_DELETE / 8] & (1U << (KEY_DELETE % 8))) ||
           (bits[KEY_KPDOT / 8] & (1U << (KEY_KPDOT % 8)));
}

/* Check all keyboards, including ones plugged in during service stops.
 * On an incomplete scan leave immediate reboot disabled and try again. */
int cad_keys_released(void)
{
    int found = 0;
    int safe = 0;
    int fd = openat(input, ".", INPUT_FLAGS | O_DIRECTORY);
    if (fd < 0)
        return 0;
    DIR *dir = fdopendir(fd);
    if (dir == NULL) {
        (void)close(fd);
        return 0;
    }
    for (;;) {
        unsigned char bits[16] = { 0 };
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (entry == NULL) {
            safe = errno == 0 && found;
            break;
        }
        if (strncmp(entry->d_name, "event", 5) != 0)
            continue;
        int device = openat(input, entry->d_name, INPUT_FLAGS | O_NONBLOCK);
        if (device < 0)
            break;
        int ok = ioctl(device, EVIOCGBIT_KEY_16, bits) >= 0;
        if (ok && has_delete(bits)) {
            found = 1;
            ok = ioctl(device, EVIOCGKEY_16, bits) >= 0 && !has_delete(bits);
        }
        if (close(device) != 0 || !ok)
            break;
    }
    return closedir(dir) == 0 && safe;
}
