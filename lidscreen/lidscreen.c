/* lidscreen.c - DM250 lid switch -> screen blank/unblank daemon.
 *
 * The clamshell lid has a hall/reed sensor on gpio20 (gpio0 RK_PC4),
 * ACTIVE_LOW: value 0 = lid closed, 1 = open. The 3.10 kernel does not
 * register it as an input device, so we watch it through sysfs gpio
 * (edge=both + poll()) and drive /dev/fb0 with FBIOBLANK.
 *
 * Blank policy: blank (FB_BLANK_POWERDOWN) whenever the lid reads closed;
 * unblank (FB_BLANK_UNBLANK) on a fresh open transition, and also on a
 * watchdog tick when the open transition was missed -- which is exactly what a
 * cold restore produces, because the lid opens while the SoC is powered off
 * and no edge is ever delivered.  A watchdog tick keeps a closed lid blanked
 * (fbblank will unblank on any input, lid shut or not).  It never unblanks an
 * open lid it did not blank itself, so it cannot fight the fbblank
 * idle-blanker.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <linux/fb.h>

#define GPIO_DIR "/sys/class/gpio"
#define GPIONUM  20
#define FBDEV    "/dev/fb0"

static int fb = -1;
static int last_blank = -1; /* last state we successfully asked for */

/* Timestamps matter for attribution: after a cold restore there are two
 * candidates for who lit the panel -- the kernel's own unblank (#142) and this
 * watchdog's missed-edge unblank -- and the coldwarp replay audit only gets to
 * run about two minutes after the kernel's tail.  The clock here tells which
 * one acted first. */
static void logmsg(const char *fmt, ...)
{
    char buf[512];
    struct tm tm;
    time_t t = time(NULL);
    localtime_r(&t, &tm);
    size_t n = strftime(buf, sizeof buf, "%F %T ", &tm);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + n, sizeof buf - n, fmt, ap);
    va_end(ap);
    fputs(buf, stderr);
}

static void blank_fb(int blank)
{
    int v = blank ? FB_BLANK_POWERDOWN : FB_BLANK_UNBLANK;
    if (ioctl(fb, FBIOBLANK, v) < 0) {
        logmsg("lidscreen: FBIOBLANK=%d failed: %s\n", v, strerror(errno));
        return;
    }
    if (blank != last_blank) {
        logmsg("lidscreen: blank=%d\n", blank);
        last_blank = blank;
    }
}

static int sysfs_write(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        logmsg("lidscreen: open %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (write(fd, val, strlen(val)) < 0) {
        logmsg("lidscreen: write %s <- %s: %s\n", path, val, strerror(errno));
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static int read_gpio_val(int fd)
{
    char b[8] = {0};
    if (lseek(fd, 0, SEEK_SET) < 0) return -1;
    if (read(fd, b, sizeof(b) - 1) < 1) return -1;
    return atoi(b);
}

int main(int argc, char **argv)
{
    int gpio = GPIONUM;
    if (argc > 1) gpio = atoi(argv[1]);

    char base[128], path[160];

    /* Boot race: udev may not have gpio sysfs up yet when runit starts us.
     * Retry export until the value node exists (~15s cap). */
    char num[8];
    snprintf(num, sizeof num, "%d", gpio);
    snprintf(path, sizeof path, GPIO_DIR "/gpio%d/value", gpio);
    int up = 0;
    for (int i = 0; i < 30; i++) {
        if (access(path, R_OK) == 0) { up = 1; break; }
        sysfs_write(GPIO_DIR "/export", num);
        usleep(500000);
    }
    if (!up) {
        logmsg("lidscreen: gpio%d never became available, giving up\n", gpio);
        return 1;
    }

    snprintf(base, sizeof base, GPIO_DIR "/gpio%d", gpio);
    snprintf(path, sizeof path, "%s/direction", base);
    sysfs_write(path, "in");
    snprintf(path, sizeof path, "%s/edge", base);
    if (sysfs_write(path, "both") < 0) {
        logmsg("lidscreen: gpio%d no 'both' edge support?\n", gpio);
    }

    snprintf(path, sizeof path, "%s/value", base);
    int vfd;
    for (int i = 0; i < 30; i++) {
        vfd = open(path, O_RDONLY);
        if (vfd >= 0) break;
        usleep(500000);
    }
    if (vfd < 0) {
        logmsg("lidscreen: open %s: %s\n", path, strerror(errno));
        return 1;
    }

    for (int i = 0; i < 30; i++) {
        fb = open(FBDEV, O_RDWR);
        if (fb >= 0) break;
        usleep(500000);
    }
    if (fb < 0) {
        logmsg("lidscreen: open %s: %s\n", FBDEV, strerror(errno));
        return 1;
    }

    int val = read_gpio_val(vfd);
    int prev = val;
    logmsg("lidscreen: gpio%d initial value=%d (0=closed,1=open)\n", gpio, val);
    if (val == 0)
        blank_fb(1); /* boot with lid closed: blank now */

    struct pollfd pfd;
    pfd.fd = vfd;
    pfd.events = POLLPRI | POLLERR;

    for (;;) {
        /* 30s watchdog: re-blank if the lid is closed but we missed an edge. */
        int r = poll(&pfd, 1, 30000);
        if (r < 0) {
            if (errno == EINTR) continue;
            logmsg("lidscreen: poll: %s\n", strerror(errno));
            break;
        }
        val = read_gpio_val(vfd);
        if (val < 0) {
            logmsg("lidscreen: read gpio failed: %s\n", strerror(errno));
            usleep(500000);
            continue;
        }
        if (r > 0) {
            /* genuine edge. debounce: settle then confirm. */
            usleep(150000);
            val = read_gpio_val(vfd);
            if (val == prev) { /* bounce, ignore */
                logmsg("lidscreen: bounce (still %d), ignore\n", val);
                continue;
            }
            prev = val;
            logmsg("lidscreen: lid %s\n", val ? "OPEN" : "CLOSED");
            if (val == 0) blank_fb(1);
            else          blank_fb(0);
        } else {
            /* Watchdog tick.  A closed lid is always re-blanked: fbblank
             * unblanks on any input regardless of the lid, and the panel has
             * no business being lit inside a shut lid.  An open lid is only
             * unblanked when we were the ones who blanked it -- i.e. the
             * CLOSED->OPEN edge was missed (cold restore: the lid opened
             * while the SoC was off).  After an idle blank by fbblank,
             * last_blank is 0, so this never fights it. */
            if (val == 0) {
                if (prev != 0) {
                    prev = 0;
                    logmsg("lidscreen: watchdog sees CLOSED, re-blank\n");
                }
                blank_fb(1);
            } else if (last_blank == 1) {
                prev = 1;
                logmsg("lidscreen: watchdog sees OPEN (missed edge), unblank\n");
                blank_fb(0);
            }
        }
    }
    return 0;
}
