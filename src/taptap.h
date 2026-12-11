// taptapd — back double/triple tap for Xiaomi 13 (fuxi) / HyperOS 3, KernelSU Next.
//
// The tap is detected by Xiaomi's own algorithm on the sensor hub (xiaomi.sensor.dbtap,
// "dbtap_v2"); this daemon only registers its wake-up variant and sleeps until a tap arrives.
// Shared declarations of the daemon's parts.
#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define TAPTAP_VERSION "1.0.0"

#ifndef DATA_DIR  // overridden by the host tests
#define DATA_DIR  "/data/adb/taptap"
#endif
#define CONF_PATH DATA_DIR "/config.conf"
#define LOG_PATH  DATA_DIR "/taptap.log"
#define LOG_OLD   DATA_DIR "/taptap.log.1"
#define LOG_MAX   (128 * 1024)  // then rotated once: at most 256 KiB on flash
#ifndef SOCK_NAME
#define SOCK_NAME "taptapd"  // abstract unix socket, root peers only
#endif
// paths the host tests point elsewhere
#ifndef SYS_ROOT
#define SYS_ROOT ""
#endif
#ifndef CMD_PATH
#define CMD_PATH "/system/bin/cmd"
#endif

// ---- actions -------------------------------------------------------------------------------

enum action {
    ACT_NONE,
    ACT_OCR,          // Assistant: recognise text on screen
    ACT_WECHAT_SCAN,
    ACT_WECHAT_PAY,
    ACT_ALIPAY_SCAN,
    ACT_ALIPAY_PAY,
    ACT_PLAY_PAUSE,
    ACT_COUNT
};

struct action_info {
    const char *id;     // config value
    const char *label;  // shown in the log, the module description and the WebUI
    bool off_ok;        // allowed while the screen is off
    bool opens_app;     // wakes the screen and asks for unlock when needed
};
extern const struct action_info ACTIONS[ACT_COUNT];
int action_parse(const char *s);  // -1 when unknown

// one binding per screen state and tap count
enum { SLOT_ON_DOUBLE, SLOT_ON_TRIPLE, SLOT_OFF_DOUBLE, SLOT_OFF_TRIPLE, SLOT_COUNT };
extern const char *const SLOT_KEYS[SLOT_COUNT];
extern const char *const SLOT_LABELS[SLOT_COUNT];

// ---- config (config.c) ---------------------------------------------------------------------

struct config {
    bool enabled;
    int bind[SLOT_COUNT];
    bool haptic;
    int haptic_effect;      // prebaked effect id for `cmd vibrator_manager`
    bool touch_check;       // screen on: ignore a tap while / right after a finger is on the screen
    int touch_debounce_ms;
    bool pocket_check;      // screen off: ignore a tap in a pocket or face down on something
    int pocket_timeout_ms;
    bool log_events;
};

void config_default(struct config *c);
// 0 = loaded, 1 = no file (defaults). Bad lines are skipped and reported in err (if non-NULL).
int config_load(struct config *c, char *err, size_t errlen);
// applies one KEY=VALUE; 0 or -1 with a message in err
int config_set(struct config *c, const char *kv, char *err, size_t errlen);
int config_save(const struct config *c);  // atomic: temp file, fsync, rename
bool config_any_binding(const struct config *c);

// ---- small string buffer -------------------------------------------------------------------

struct sb {
    char *p;
    size_t len, cap;
    bool overflow;
};
void sb_init(struct sb *b, char *buf, size_t cap);
void sb_printf(struct sb *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_json_str(struct sb *b, const char *s);  // quoted, escaped

void config_json(const struct config *c, struct sb *b);

// ---- log (log.c) ---------------------------------------------------------------------------

void log_init(bool to_stderr);
void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// ---- time ----------------------------------------------------------------------------------

int64_t boot_ns(void);  // CLOCK_BOOTTIME: the clock of sensor and (configured) input timestamps
int64_t mono_ms(void);

// ---- screen (screen.c) ---------------------------------------------------------------------

struct screen_nodes {
    char dpms[128];      // /sys/class/drm/card0-DSI-1/dpms: "On" / "Off"
    char bl_power[128];  // /sys/class/backlight/panel0-backlight/bl_power: 0 on, 4 off
    char bright[128];    // .../brightness (logged only)
};
struct screen_state {
    bool on;
    char dpms[12];
    int bl_power;    // -1 unknown
    int brightness;  // -1 unknown
};
int screen_init(struct screen_nodes *n);  // 0 when the dpms node was found
void screen_read(const struct screen_nodes *n, struct screen_state *s);

// ---- touch (touch.c) -----------------------------------------------------------------------

struct touch {
    int fd;  // -1 when no touchscreen was found
    char path[32];
    char name[64];
    int xmin, xmax, ymin, ymax;
    int nslots;
    int64_t last_up_ns;  // CLOCK_BOOTTIME of the newest finger lift seen
};
enum { TOUCH_FREE, TOUCH_DOWN, TOUCH_RECENT, TOUCH_UNKNOWN };
struct touch_result {
    int status;
    int x, y;           // raw panel coordinates of the finger that blocked (TOUCH_DOWN)
    int64_t since_up_ms;  // TOUCH_RECENT: time since the finger lifted
};
int touch_open(struct touch *t);
void touch_close(struct touch *t);
void touch_check(struct touch *t, int64_t now, int debounce_ms, struct touch_result *r);
// pure helper, unit-tested: is a finger at (x, y) inside the area that counts as "touching"
bool touch_in_region(const struct touch *t, int x, int y);

// ---- actions (actions.c) -------------------------------------------------------------------

#define JOB_MAX_STEPS 4
struct job {
    bool active;
    enum action act;
    bool screen_on;
    int nsteps, cur;
    const char *const *steps[JOB_MAX_STEPS];
    pid_t pid;          // running step
    int64_t step_deadline_ms;
    int64_t started_ms;
    int rc[JOB_MAX_STEPS];
    pid_t haptic_pid;   // runs beside the steps
    int64_t haptic_deadline_ms;
    bool failed;
};
#define STEP_TIMEOUT_MS 6000

void actions_init(int devnull_fd);
// fills in the steps; the caller then calls job_next() to spawn the first one
void job_prepare(struct job *j, enum action act, bool screen_on);
int job_next(struct job *j);  // spawns step j->cur; 0 ok, -1 spawn failed (job ended)
pid_t spawn_haptic(int effect);
pid_t spawn_argv(const char *const argv[]);
// call after SIGCHLD; returns true when the job has just finished
bool job_reap(struct job *j);
void job_kill(struct job *j);
void job_summary(const struct job *j, struct sb *b);
