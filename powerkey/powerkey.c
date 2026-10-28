/* powerkey.c - DM250 POWER button -> ordinary shutdown daemon.
 *
 * The front-panel keypad (rk29-keypad) reports the POWER button as KEY_POWER.
 * It used to be remapped to F12 in the console keymap, which made the button
 * a cold-warp shortcut inside tmux and a stray Esc inside pjournal-lvgl.
 * Reading evdev directly keeps the keymap out of it: the button now means
 * "ordinary power-off" everywhere, and the lid switch owns warp instead.
 *
 * Ordinary here means /root/bin/nowarp.sh + poweroff, the same path the
 * poweroff/shutdown aliases take: the warp boot flags are dropped first so
 * the next POWER press boots the board normally.
 *
 * A press in the first few seconds after start is ignored -- that is the
 * press that turned the board on.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#define MAXDEVS         16
#define SCAN_DEVS       32
#define START_GRACE_MS  5000

#define BIT_WORDS       (KEY_CNT / (8 * sizeof(unsigned long)) + 1)

static int has_power_key(int fd)
{
    unsigned long keys[BIT_WORDS];
    memset(keys, 0, sizeof(keys));
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0)
        return 0;
    return (keys[KEY_POWER / (8 * sizeof(unsigned long))] &
            (1UL << (KEY_POWER % (8 * sizeof(unsigned long))))) != 0;
}

static int open_power_devices(int *fds)
{
    int n = 0;
    for (int i = 0; i < SCAN_DEVS && n < MAXDEVS; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0)
            continue;
        if (!has_power_key(fd)) {
            close(fd);
            continue;
        }
        fds[n++] = fd;
        fprintf(stderr, "powerkey: watching %s\n", path);
    }
    return n;
}

static void shutdown_now(void)
{
    fprintf(stderr, "powerkey: POWER pressed, ordinary shutdown\n");
    sync();

    const char *cmd = getenv("POWERKEY_CMD");
    if (cmd && *cmd)
        execl("/bin/sh", "sh", "-c", cmd, NULL);
    else
        execl("/root/bin/nowarp.sh", "nowarp.sh", "/usr/bin/poweroff", NULL);
    execl("/usr/bin/poweroff", "poweroff", NULL);

    fprintf(stderr, "powerkey: exec failed: %s\n", strerror(errno));
    _exit(127);
}

int main(void)
{
    int fds[MAXDEVS];
    int n = open_power_devices(fds);
    if (n <= 0) {
        fprintf(stderr, "powerkey: no KEY_POWER device found\n");
        return 1;
    }

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long start_ms = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;

    struct pollfd pfd[MAXDEVS];
    for (int i = 0; i < n; i++) {
        pfd[i].fd = fds[i];
        pfd[i].events = POLLIN;
    }

    for (;;) {
        int r = poll(pfd, n, -1);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "powerkey: poll: %s\n", strerror(errno));
            return 1;
        }
        for (int i = 0; i < n; i++) {
            if (!(pfd[i].revents & POLLIN))
                continue;
            struct input_event ev;
            while (read(fds[i], &ev, sizeof(ev)) == sizeof(ev)) {
                if (ev.type != EV_KEY || ev.code != KEY_POWER || ev.value != 1)
                    continue;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                long long now_ms = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
                if (now_ms - start_ms < START_GRACE_MS) {
                    fprintf(stderr, "powerkey: ignoring power-on press\n");
                    continue;
                }
                shutdown_now();
            }
        }
    }
}
