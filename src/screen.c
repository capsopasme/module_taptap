// Screen on/off, read once per tap from sysfs (no subscription, no polling).
//
// Measured on fuxi / OS3.0.307 (probe 2):
//   screen on : card0-DSI-1/dpms=On   panel0-backlight/bl_power=0  brightness=450
//   screen off: card0-DSI-1/dpms=Off  panel0-backlight/bl_power=4  brightness=0
// "On" needs both: the panel powered (dpms) and the backlight not blanked (bl_power). Anything
// else counts as off, so a doze/AOD state never gets the screen-on actions (those assume the
// user is looking at an unlocked screen). The raw values go into the log of every tap.
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "taptap.h"

static int read_small(const char *path, char *buf, size_t len) {
    if (!path[0]) return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (n < 0) return -1;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' ')) n--;
    buf[n] = 0;
    return 0;
}

static int first_match(const char *dir, const char *prefix, const char *contains, const char *leaf, char *out,
                       size_t outlen) {
    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *e;
    char best[512] = "";
    while ((e = readdir(d))) {
        if (prefix && strncmp(e->d_name, prefix, strlen(prefix))) continue;
        if (contains && !strstr(e->d_name, contains)) continue;
        char p[512];
        snprintf(p, sizeof p, "%s/%s/%s", dir, e->d_name, leaf);
        if (access(p, R_OK)) continue;
        if (!best[0] || strcmp(p, best) < 0) snprintf(best, sizeof best, "%s", p);  // stable: lowest name
    }
    closedir(d);
    if (!best[0]) return -1;
    snprintf(out, outlen, "%s", best);
    return 0;
}

int screen_init(struct screen_nodes *n) {
    memset(n, 0, sizeof *n);
    // the built-in panel is a DSI connector; Virtual-* are writeback / secondary outputs
    int r = first_match(SYS_ROOT "/sys/class/drm", "card", "-DSI-", "dpms", n->dpms, sizeof n->dpms);
    if (first_match(SYS_ROOT "/sys/class/backlight", "panel0", NULL, "bl_power", n->bl_power, sizeof n->bl_power))
        first_match(SYS_ROOT "/sys/class/backlight", NULL, NULL, "bl_power", n->bl_power, sizeof n->bl_power);
    if (n->bl_power[0]) {
        snprintf(n->bright, sizeof n->bright, "%s", n->bl_power);
        char *slash = strrchr(n->bright, '/');
        snprintf(slash + 1, sizeof n->bright - (size_t)(slash + 1 - n->bright), "brightness");
    }
    return r;
}

void screen_read(const struct screen_nodes *n, struct screen_state *s) {
    char v[32];
    s->dpms[0] = 0;
    s->bl_power = -1;
    s->brightness = -1;
    if (read_small(n->dpms, v, sizeof v) == 0) snprintf(s->dpms, sizeof s->dpms, "%.11s", v);
    if (read_small(n->bl_power, v, sizeof v) == 0) s->bl_power = atoi(v);
    if (read_small(n->bright, v, sizeof v) == 0) s->brightness = atoi(v);
    if (s->dpms[0]) s->on = !strcmp(s->dpms, "On") && s->bl_power <= 0;  // bl_power unreadable: trust dpms
    else if (s->bl_power >= 0) s->on = s->bl_power == 0;
    else s->on = false;  // nothing readable: the screen-off flow still works with the screen on
}
