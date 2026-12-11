// "Is a finger on the screen?" without ever being woken by the touchscreen.
//
// The touchscreen is opened once, but the fd is never polled: EVIOCSMASK lets only BTN_TOUCH
// (finger down / last finger up) into its queue, the kernel keeps that queue in a fixed buffer
// and wakes nobody (no reader waits on it). When a tap arrives the queue is drained to find the
// newest lift, and EVIOCGKEY / EVIOCGMTSLOTS give the fingers that are down right now.
//
// Same rule as HyperOS (MiuiBackTapGestureService.BackTapTouchHelper): ignore the tap while a
// finger is down inside the screen minus 50 px at the left and right edges and 100 px at the
// top (a gripping palm or a finger on the status bar does not count), or within
// TOUCH_EVENT_DEBOUNCE (1000 ms on fuxi) after a finger lifted. Edges are taken in panel
// coordinates (portrait); HyperOS rotates them, which only matters in landscape.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "taptap.h"

#define BITS_PER_LONG (sizeof(long) * 8)
#define NLONGS(x) (((x) + BITS_PER_LONG - 1) / BITS_PER_LONG)
static bool test_bit(int bit, const unsigned long *a) { return (a[bit / BITS_PER_LONG] >> (bit % BITS_PER_LONG)) & 1; }

static bool is_touchscreen(int fd) {
    unsigned long ev[NLONGS(EV_CNT)] = {0}, abs[NLONGS(ABS_CNT)] = {0}, key[NLONGS(KEY_CNT)] = {0},
                  prop[NLONGS(INPUT_PROP_CNT)] = {0};
    if (ioctl(fd, EVIOCGBIT(0, sizeof ev), ev) < 0) return false;
    if (!test_bit(EV_ABS, ev) || !test_bit(EV_KEY, ev)) return false;
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs) < 0) return false;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof key), key) < 0) return false;
    ioctl(fd, EVIOCGPROP(sizeof prop), prop);
    return test_bit(ABS_MT_SLOT, abs) && test_bit(ABS_MT_POSITION_X, abs) && test_bit(ABS_MT_POSITION_Y, abs) &&
           test_bit(ABS_MT_TRACKING_ID, abs) && test_bit(BTN_TOUCH, key) && test_bit(INPUT_PROP_DIRECT, prop);
}

int touch_open(struct touch *t) {
    memset(t, 0, sizeof *t);
    t->fd = -1;
    DIR *d = opendir("/dev/input");
    if (!d) return -1;
    struct dirent *e;
    int best = -1;  // lowest event number: the built-in panel ("fts", event6 on fuxi)
    while ((e = readdir(d))) {
        int num;
        if (sscanf(e->d_name, "event%d", &num) != 1) continue;
        char p[32];
        snprintf(p, sizeof p, "/dev/input/event%d", num);
        int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        if (is_touchscreen(fd) && (best < 0 || num < best)) best = num;
        close(fd);
    }
    closedir(d);
    if (best < 0) return -1;

    snprintf(t->path, sizeof t->path, "/dev/input/event%d", best);
    int fd = open(t->path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    if (ioctl(fd, EVIOCGNAME(sizeof t->name - 1), t->name) < 0) snprintf(t->name, sizeof t->name, "?");

    struct input_absinfo ax, ay, as;
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) < 0 || ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) < 0 ||
        ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &as) < 0 || ax.maximum <= ax.minimum || ay.maximum <= ay.minimum) {
        close(fd);
        return -1;
    }
    t->xmin = ax.minimum;
    t->xmax = ax.maximum;
    t->ymin = ay.minimum;
    t->ymax = ay.maximum;
    t->nslots = as.maximum + 1;
    if (t->nslots < 1 || t->nslots > 32) t->nslots = 10;

    // timestamps in CLOCK_BOOTTIME, like the sensor events
    int clk = CLOCK_BOOTTIME;
    ioctl(fd, EVIOCSCLOCKID, &clk);

    // queue only EV_KEY/BTN_TOUCH (EV_SYN is never filtered, empty SYN_REPORTs are dropped)
    unsigned long types[NLONGS(EV_CNT)] = {0};
    types[EV_KEY / BITS_PER_LONG] |= 1UL << (EV_KEY % BITS_PER_LONG);
    struct input_mask m = {.type = EV_SYN, .codes_size = sizeof types, .codes_ptr = (uintptr_t)types};
    unsigned long keys[NLONGS(KEY_CNT)] = {0};
    keys[BTN_TOUCH / BITS_PER_LONG] |= 1UL << (BTN_TOUCH % BITS_PER_LONG);
    struct input_mask mk = {.type = EV_KEY, .codes_size = sizeof keys, .codes_ptr = (uintptr_t)keys};
    if (ioctl(fd, EVIOCSMASK, &m) < 0 || ioctl(fd, EVIOCSMASK, &mk) < 0) {
        // without the mask every touch sample would be queued (still no wake-ups, as nobody
        // polls, but the queue overflows constantly): better not to use the touchscreen at all
        close(fd);
        return -1;
    }
    // start clean: anything queued before the mask was set
    struct input_event ev[64];
    while (read(fd, ev, sizeof ev) > 0) {
    }
    t->fd = fd;
    return 0;
}

void touch_close(struct touch *t) {
    if (t->fd >= 0) close(t->fd);
    t->fd = -1;
}

bool touch_in_region(const struct touch *t, int x, int y) {
    // HyperOS: left 50, right width-50, top 100, bottom height (pixels of a 1080x2400 screen)
    long xr = (long)t->xmax - t->xmin + 1, yr = (long)t->ymax - t->ymin + 1;
    long mx = xr * 50 / 1080, my = yr * 100 / 2400;
    return x >= t->xmin + mx && x <= t->xmax - mx && y >= t->ymin + my;
}

void touch_check(struct touch *t, int64_t now, int debounce_ms, struct touch_result *r) {
    memset(r, 0, sizeof *r);
    if (t->fd < 0) {
        r->status = TOUCH_UNKNOWN;
        return;
    }
    // newest lift in the queue
    struct input_event ev[64];
    ssize_t n;
    while ((n = read(t->fd, ev, sizeof ev)) > 0) {
        for (size_t i = 0; i < (size_t)n / sizeof ev[0]; i++)
            if (ev[i].type == EV_KEY && ev[i].code == BTN_TOUCH && ev[i].value == 0)
                t->last_up_ns = (int64_t)ev[i].input_event_sec * 1000000000LL + (int64_t)ev[i].input_event_usec * 1000;
    }

    unsigned long key[NLONGS(KEY_CNT)] = {0};
    if (ioctl(t->fd, EVIOCGKEY(sizeof key), key) >= 0 && test_bit(BTN_TOUCH, key)) {
        size_t len = sizeof(uint32_t) + sizeof(int32_t) * (size_t)t->nslots;
        int32_t id[1 + 32], xs[1 + 32], ys[1 + 32];
        id[0] = ABS_MT_TRACKING_ID;
        xs[0] = ABS_MT_POSITION_X;
        ys[0] = ABS_MT_POSITION_Y;
        if (ioctl(t->fd, EVIOCGMTSLOTS(len), id) < 0 || ioctl(t->fd, EVIOCGMTSLOTS(len), xs) < 0 ||
            ioctl(t->fd, EVIOCGMTSLOTS(len), ys) < 0) {
            r->status = TOUCH_DOWN;  // a finger is down, position unknown: be safe
            r->x = r->y = -1;
            return;
        }
        for (int s = 0; s < t->nslots; s++) {
            if (id[1 + s] < 0) continue;
            if (touch_in_region(t, xs[1 + s], ys[1 + s])) {
                r->status = TOUCH_DOWN;
                r->x = xs[1 + s];
                r->y = ys[1 + s];
                return;
            }
        }
    }

    if (t->last_up_ns > 0) {
        int64_t since = (now - t->last_up_ns) / 1000000;
        if (since >= 0 && since < debounce_ms) {
            r->status = TOUCH_RECENT;
            r->since_up_ms = since;
            return;
        }
    }
    r->status = TOUCH_FREE;
}
