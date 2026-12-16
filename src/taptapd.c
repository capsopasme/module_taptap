/*
 * taptapd v2.0.0 — Back-tap daemon & CLI for Xiaomi / HyperOS 3 (Android 16)
 *
 * Design principles:
 *  - Zero polling in idle: ALooper_pollOnce(-1) sleeps until sensor hub wakes AP.
 *  - Dual-mode sensor hub power saving: automatically switches to Non-wakeup
 *    dbtap_v2 when no screen-off action is bound, and supports optional overnight
 *    QUIET_HOURS via CLOCK_REALTIME_ALARM timerfd (0 timers when disabled).
 *  - Zero flash wear by default: 32 KiB static RAM ring buffer for logs; UFS log
 *    file is only opened/written when LOG_PERSIST=1 is explicitly enabled.
 *  - Lazy dlopen("libandroid.so"): CLI/WebUI commands link only libc + libdl,
 *    avoiding 60 MB of graphics/media library loading on every WebUI refresh.
 *  - Temp-root & soft-reboot resilience: distinguishes genuine missing hardware
 *    (exit 2) from transient sensorservice restart (exit 75).
 *  - Safe arbitrary App & dual-app launching: app:<pkg>[/<cls>][@<uid>] via
 *    posix_spawn("/system/bin/cmd", ...) with strict whitelist & zero shell.
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <android/looper.h>
#include <android/sensor.h>

extern char **environ;

#define TAPTAP_VERSION     "2.0.0"

/* tests/integration.py redirects these; production uses the defaults. */
#ifndef DATA_DIR
#define DATA_DIR           "/data/adb/taptap"
#endif
#ifndef SOCK_NAME
#define SOCK_NAME          "taptapd"
#endif
#ifndef CMD_BIN
#define CMD_BIN            "/system/bin/cmd"
#endif
#ifndef SYS_ROOT
#define SYS_ROOT           ""
#endif
#ifndef MODULES_DIR
#define MODULES_DIR        "/data/adb/modules"
#endif
#define CONFIG_PATH        DATA_DIR "/config.conf"
#define CONFIG_TMP_PATH    DATA_DIR "/config.conf.tmp"
#define LOG_PATH           DATA_DIR "/taptap.log"
#define LOG_OLD_PATH       DATA_DIR "/taptap.log.1"

#define TYPE_XIAOMI_DBTAP  33171045  /* xiaomi.sensor.dbtap (0x1fa2665) */
#define TYPE_XIAOMI_POCKET 33171095  /* xiaomi.sensor.oem_pocket (0x1fa2697) */

#define LOG_RING_SIZE      (32 * 1024)
#define LOG_FILE_MAX       (128 * 1024)
#define MAX_ACTION_LEN     320
#define MAX_CMD_LEN        1024
#define MAX_STATUS_RESP    8192

#define IDENT_DBTAP        1
#define IDENT_POCKET       2
#define IDENT_SOCK         3
#define IDENT_SIGNAL       4
#define IDENT_QUIET        5

#define ACTION_STEP_TIMEOUT_MS  6000
/* A non-wakeup sensor keeps events in the hub while the AP sleeps and flushes them when it wakes,
 * so such a tap is old news. Wake-up events arrive at once and are never filtered. */
#define STALE_EVENT_MS          1500
#define HAPTIC_TIMEOUT_MS       4000
/* While sensorservice is not up yet (soft reboot, early boot) the daemon retries STARTUP_TRIES
 * times, STARTUP_STEP_MS apart, then exits 75 and service.sh retries with back-off. */
#ifndef STARTUP_STEP_MS
#define STARTUP_STEP_MS         2000
#endif
#ifndef STARTUP_TRIES
#define STARTUP_TRIES           15
#endif
/* "age of the event unknown" (simulated taps, or an event without a timestamp) */
#define AGE_UNKNOWN             (-1)
#define POCKET_OCCLUDED_THRESH  4.0f

#ifndef TFD_TIMER_CANCEL_ON_SET
#define TFD_TIMER_CANCEL_ON_SET (1 << 1)
#endif
#ifndef CLOCK_REALTIME_ALARM
#define CLOCK_REALTIME_ALARM 8
#endif

/* -------------------------------------------------------------------------- */
/* Lazy-loaded libandroid.so NDK symbols                                      */
/* -------------------------------------------------------------------------- */

struct android_api {
    void *handle;
    ALooper *(*ALooper_prepare)(int opts);
    int (*ALooper_addFd)(ALooper *, int, int, int, ALooper_callbackFunc, void *);
    int (*ALooper_pollOnce)(int, int *, int *, void **);
    ASensorManager *(*ASensorManager_getInstanceForPackage)(const char *);
    ASensor const *(*ASensorManager_getDefaultSensorEx)(ASensorManager *, int, bool);
    ASensor const *(*ASensorManager_getDefaultSensor)(ASensorManager *, int);
    ASensorEventQueue *(*ASensorManager_createEventQueue)(ASensorManager *, ALooper *, int, ALooper_callbackFunc, void *);
    int (*ASensorEventQueue_registerSensor)(ASensorEventQueue *, ASensor const *, int32_t, int64_t);
    int (*ASensorEventQueue_enableSensor)(ASensorEventQueue *, ASensor const *);
    int (*ASensorEventQueue_disableSensor)(ASensorEventQueue *, ASensor const *);
    ssize_t (*ASensorEventQueue_getEvents)(ASensorEventQueue *, ASensorEvent *, size_t);
    const char *(*ASensor_getName)(ASensor const *);
    int (*ASensor_getHandle)(ASensor const *);
    bool (*ASensor_isWakeUpSensor)(ASensor const *);
};

static struct android_api g_api;

static int load_android_api(void) {
    if (g_api.handle) return 0;
    void *h = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) return -1;
#define LOAD_SYM(name) do { \
    *(void **)(&g_api.name) = dlsym(h, #name); \
    if (!g_api.name) { dlclose(h); memset(&g_api, 0, sizeof(g_api)); return -1; } \
} while (0)
    LOAD_SYM(ALooper_prepare);
    LOAD_SYM(ALooper_addFd);
    LOAD_SYM(ALooper_pollOnce);
    LOAD_SYM(ASensorManager_getInstanceForPackage);
    LOAD_SYM(ASensorManager_getDefaultSensorEx);
    LOAD_SYM(ASensorManager_getDefaultSensor);
    LOAD_SYM(ASensorManager_createEventQueue);
    LOAD_SYM(ASensorEventQueue_registerSensor);
    LOAD_SYM(ASensorEventQueue_enableSensor);
    LOAD_SYM(ASensorEventQueue_disableSensor);
    LOAD_SYM(ASensorEventQueue_getEvents);
    LOAD_SYM(ASensor_getName);
    LOAD_SYM(ASensor_getHandle);
    LOAD_SYM(ASensor_isWakeUpSensor);
#undef LOAD_SYM
    g_api.handle = h;
    return 0;
}

/* -------------------------------------------------------------------------- */
/* String Builder & JSON Helpers                                              */
/* -------------------------------------------------------------------------- */

struct sbuf {
    char *buf;
    size_t len;
    size_t cap;
    bool overflow;
};

static void sb_init(struct sbuf *sb, char *buf, size_t cap) {
    sb->buf = buf;
    sb->len = 0;
    sb->cap = cap;
    sb->overflow = false;
    if (cap > 0) buf[0] = '\0';
}

static void sb_printf(struct sbuf *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_printf(struct sbuf *sb, const char *fmt, ...) {
    if (sb->len + 1 >= sb->cap) {
        sb->overflow = true;
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(sb->buf + sb->len, sb->cap - sb->len, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sb->cap - sb->len) {
        sb->len = sb->cap - 1;
        sb->overflow = true;
    } else {
        sb->len += (size_t)n;
    }
}

static void sb_json_str(struct sbuf *sb, const char *s) {
    sb_printf(sb, "\"");
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            unsigned char c = *p;
            if (c == '\n') sb_printf(sb, "\\n");
            else if (c == '\r') sb_printf(sb, "\\r");
            else if (c == '\t') sb_printf(sb, "\\t");
            else if (c == '"' || c == '\\') sb_printf(sb, "\\%c", c);
            else if (c < 0x20) sb_printf(sb, "\\u%04x", (unsigned)c);
            else sb_printf(sb, "%c", c);
        }
    }
    sb_printf(sb, "\"");
}

/* -------------------------------------------------------------------------- */
/* Time Helpers                                                               */
/* -------------------------------------------------------------------------- */

static int64_t now_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int64_t now_boot_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int64_t now_real_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* -------------------------------------------------------------------------- */
/* Built-in Actions & Custom App Actions                                      */
/* -------------------------------------------------------------------------- */

enum builtin_act_id {
    ACT_NONE = 0,
    ACT_OCR = 1,
    ACT_WECHAT_SCAN = 2,
    ACT_WECHAT_PAY = 3,
    ACT_ALIPAY_SCAN = 4,
    ACT_ALIPAY_PAY = 5,
    ACT_PLAY_PAUSE = 6,
    ACT_BUILTIN_COUNT = 7,
    ACT_CUSTOM_APP = 100
};

struct builtin_act_info {
    const char *id;
    const char *label;
    bool allow_off;
    bool needs_unlock;
    char *const *argv;
};

static char *const ARGV_OCR[] = {
    CMD_BIN, "activity", "broadcast", "--user", "current",
    "-a", "io.github.capsopasme.assistant.action.OCR",
    "-p", "io.github.capsopasme.assistant",
    "-f", "0x10000000", NULL
};

static char *const ARGV_WECHAT_SCAN[] = {
    CMD_BIN, "activity", "start-activity", "--user", "current",
    "-a", "android.intent.action.MAIN",
    "-c", "android.intent.category.LAUNCHER",
    "-n", "com.tencent.mm/.plugin.scanner.ui.BaseScanUI",
    "-f", "0x14800000", NULL
};

static char *const ARGV_WECHAT_PAY[] = {
    CMD_BIN, "activity", "start-activity", "--user", "current",
    "-a", "android.intent.action.VIEW",
    "-n", "com.tencent.mm/.plugin.offline.ui.WalletOfflineCoinPurseUI",
    "--ei", "key_entry_scene", "2",
    "-f", "0x14800000", NULL
};

static char *const ARGV_ALIPAY_SCAN[] = {
    CMD_BIN, "activity", "start-activity", "--user", "current",
    "-a", "android.intent.action.VIEW",
    "-p", "com.eg.android.AlipayGphone",
    "-d", "alipays://platformapi/startapp?saId=10000007",
    "-f", "0x14800000", NULL
};

static char *const ARGV_ALIPAY_PAY[] = {
    CMD_BIN, "activity", "start-activity", "--user", "current",
    "-a", "android.intent.action.VIEW",
    "-n", "com.eg.android.AlipayGphone/.FastStartActivity",
    "-d", "alipayss://platformapi/startapp?appId=20000056&source=shortcut",
    "-f", "0x14800000", NULL
};

static char *const ARGV_PLAY_PAUSE[] = {
    CMD_BIN, "media_session", "dispatch", "play-pause", NULL
};

static char *const ARGV_WAKEUP[] = {
    CMD_BIN, "input", "keyevent", "224", NULL
};

static char *const ARGV_DISMISS_KG[] = {
    CMD_BIN, "window", "dismiss-keyguard", NULL
};

static const struct builtin_act_info BUILTIN_ACTS[ACT_BUILTIN_COUNT] = {
    [ACT_NONE]        = { "none",        "无",           true,  false, NULL },
    [ACT_OCR]         = { "ocr",         "识别屏幕文字", false, false, ARGV_OCR },
    [ACT_WECHAT_SCAN] = { "wechat_scan", "微信扫一扫",   true,  true,  ARGV_WECHAT_SCAN },
    [ACT_WECHAT_PAY]  = { "wechat_pay",  "微信付款码",   true,  true,  ARGV_WECHAT_PAY },
    [ACT_ALIPAY_SCAN] = { "alipay_scan", "支付宝扫一扫", true,  true,  ARGV_ALIPAY_SCAN },
    [ACT_ALIPAY_PAY]  = { "alipay_pay",  "支付宝付款码", true,  true,  ARGV_ALIPAY_PAY },
    [ACT_PLAY_PAUSE]  = { "play_pause",  "播放/暂停",    true,  false, ARGV_PLAY_PAUSE },
};

static const char *const SLOT_KEYS[4] = {
    "ON_DOUBLE", "ON_TRIPLE", "OFF_DOUBLE", "OFF_TRIPLE"
};
static const char *const SLOT_LABELS[4] = {
    "亮屏双击", "亮屏三击", "息屏双击", "息屏三击"
};

enum off_unlock_mode {
    UNLOCK_PRELOAD = 0,     /* wake -> start-activity -> dismiss-keyguard */
    UNLOCK_FIRST = 1,       /* wake -> dismiss-keyguard -> start-activity */
    UNLOCK_WAKE_ONLY = 2,   /* wake -> start-activity */
};

static const char *unlock_mode_name(int m) {
    switch (m) {
        case UNLOCK_FIRST:     return "unlock_first";
        case UNLOCK_WAKE_ONLY: return "wake_only";
        default:               return "preload";
    }
}

struct parsed_app {
    char pkg[128];
    char component[296];  /* empty if package-only, else "pkg/cls" */
    char user[16];        /* "current" or digits e.g. "999" */
    int user_id;          /* -1 for current, >= 0 for explicit user */
};

/* Strict validation for app:<pkg>[/<cls>][@<uid>] */
static bool parse_app_spec(const char *val, struct parsed_app *out) {
    if (!val || strncmp(val, "app:", 4) != 0) return false;
    const char *s = val + 4;
    size_t total = strlen(s);
    if (total < 3 || total >= MAX_ACTION_LEN - 4) return false;

    char tmp[MAX_ACTION_LEN];
    memcpy(tmp, s, total + 1);

    /* Optional @userId suffix */
    char user_buf[16] = "current";
    int uid = -1;
    char *at = strchr(tmp, '@');
    if (at) {
        if (strchr(at + 1, '@')) return false;
        *at = '\0';
        const char *u = at + 1;
        if (!*u || strlen(u) > 5) return false;
        for (const char *p = u; *p; p++) {
            if (!isdigit((unsigned char)*p)) return false;
        }
        long v = strtol(u, NULL, 10);
        if (v < 0 || v > 9999) return false;
        uid = (int)v;
        snprintf(user_buf, sizeof(user_buf), "%d", uid);
    }

    /* Split optional /activity */
    char *slash = strchr(tmp, '/');
    const char *pkg = tmp;
    const char *cls = NULL;
    if (slash) {
        if (strchr(slash + 1, '/')) return false;
        *slash = '\0';
        cls = slash + 1;
        if (!*cls || strlen(cls) > 160) return false;
    }

    size_t plen = strlen(pkg);
    if (plen < 3 || plen >= sizeof(out->pkg)) return false;
    if (!isalpha((unsigned char)pkg[0])) return false;
    bool has_dot = false;
    char prev = 0;
    for (size_t i = 0; i < plen; i++) {
        char c = pkg[i];
        if (c == '.') {
            if (prev == '.' || i + 1 == plen) return false;
            has_dot = true;
        } else if (!isalnum((unsigned char)c) && c != '_') {
            return false;
        }
        prev = c;
    }
    if (!has_dot) return false;

    if (cls) {
        prev = 0;
        for (const char *p = cls; *p; p++) {
            char c = *p;
            if (c == '.' && prev == '.') return false;
            if (!isalnum((unsigned char)c) && c != '.' && c != '_' && c != '$') return false;
            prev = c;
        }
        if (prev == '.') return false;
    }

    if (out) {
        memset(out, 0, sizeof(*out));
        snprintf(out->pkg, sizeof(out->pkg), "%s", pkg);
        if (cls) snprintf(out->component, sizeof(out->component), "%s/%s", pkg, cls);
        snprintf(out->user, sizeof(out->user), "%s", user_buf);
        out->user_id = uid;
    }
    return true;
}

static int resolve_action_kind(const char *s) {
    if (!s || !*s) return -1;
    for (int i = 0; i < ACT_BUILTIN_COUNT; i++) {
        if (strcmp(s, BUILTIN_ACTS[i].id) == 0) return i;
    }
    if (parse_app_spec(s, NULL)) return ACT_CUSTOM_APP;
    return -1;
}

static bool action_is_none(const char *s) {
    return !s || !*s || strcmp(s, "none") == 0;
}

static bool action_allow_off(const char *s) {
    int k = resolve_action_kind(s);
    if (k == ACT_CUSTOM_APP) return true;
    if (k >= 0 && k < ACT_BUILTIN_COUNT) return BUILTIN_ACTS[k].allow_off;
    return false;
}

static bool action_needs_unlock(const char *s) {
    int k = resolve_action_kind(s);
    if (k == ACT_CUSTOM_APP) return true;
    if (k >= 0 && k < ACT_BUILTIN_COUNT) return BUILTIN_ACTS[k].needs_unlock;
    return false;
}

static void format_action_label(const char *s, char *out, size_t cap) {
    int k = resolve_action_kind(s);
    if (k >= 0 && k < ACT_BUILTIN_COUNT) {
        snprintf(out, cap, "%s", BUILTIN_ACTS[k].label);
        return;
    }
    struct parsed_app pa;
    if (parse_app_spec(s, &pa)) {
        const char *short_name = strrchr(pa.pkg, '.');
        short_name = (short_name && short_name[1]) ? short_name + 1 : pa.pkg;
        if (pa.user_id == 999) {
            snprintf(out, cap, "应用(%s·双开)", short_name);
        } else if (pa.user_id > 0) {
            snprintf(out, cap, "应用(%s@%d)", short_name, pa.user_id);
        } else {
            snprintf(out, cap, "应用(%s)", short_name);
        }
        return;
    }
    snprintf(out, cap, "%s", s ? s : "?");
}

/* -------------------------------------------------------------------------- */
/* Quiet Hours Helper                                                         */
/* -------------------------------------------------------------------------- */

struct quiet_cfg {
    bool enabled;
    int start_min;  /* 0..1439 */
    int end_min;    /* 0..1439 */
    char raw[16];   /* "none" or "HH:MM-HH:MM" */
};

static bool parse_quiet_hours(const char *val, struct quiet_cfg *out) {
    if (!val) return false;
    if (strcmp(val, "none") == 0 || strcmp(val, "off") == 0 || strcmp(val, "0") == 0) {
        if (out) {
            out->enabled = false;
            out->start_min = 0;
            out->end_min = 0;
            snprintf(out->raw, sizeof(out->raw), "none");
        }
        return true;
    }
    int sh = -1, sm = -1, eh = -1, em = -1;
    char extra = 0;
    if (sscanf(val, "%d:%d-%d:%d%c", &sh, &sm, &eh, &em, &extra) != 4) return false;
    if (sh < 0 || sh > 23 || sm < 0 || sm > 59 || eh < 0 || eh > 23 || em < 0 || em > 59)
        return false;
    int smin = sh * 60 + sm;
    int emin = eh * 60 + em;
    if (smin == emin) return false;
    if (out) {
        out->enabled = true;
        out->start_min = smin;
        out->end_min = emin;
        snprintf(out->raw, sizeof(out->raw), "%02d:%02d-%02d:%02d", sh, sm, eh, em);
    }
    return true;
}

static bool quiet_is_active_at(const struct quiet_cfg *q, time_t now, time_t *next_change_out) {
    if (!q || !q->enabled) {
        if (next_change_out) *next_change_out = 0;
        return false;
    }
    struct tm lt;
    localtime_r(&now, &lt);
    int cur = lt.tm_hour * 60 + lt.tm_min;
    bool active;
    if (q->start_min < q->end_min) {
        active = (cur >= q->start_min && cur < q->end_min);
    } else {
        active = (cur >= q->start_min || cur < q->end_min);
    }
    if (next_change_out) {
        int target = active ? q->end_min : q->start_min;
        struct tm nxt = lt;
        nxt.tm_hour = target / 60;
        nxt.tm_min = target % 60;
        nxt.tm_sec = 0;
        nxt.tm_isdst = -1;
        time_t t = mktime(&nxt);
        if (t <= now) {
            nxt.tm_mday += 1;
            nxt.tm_isdst = -1;
            t = mktime(&nxt);
        }
        *next_change_out = t;
    }
    return active;
}

/* -------------------------------------------------------------------------- */
/* Configuration Struct & Persistence                                         */
/* -------------------------------------------------------------------------- */

struct config {
    bool enabled;
    char slots[4][MAX_ACTION_LEN]; /* 0:ON_DBL, 1:ON_TPL, 2:OFF_DBL, 3:OFF_TPL */
    int off_unlock;                /* enum off_unlock_mode */
    bool haptic;
    int haptic_effect;
    bool touch_check;
    int touch_debounce_ms;
    bool pocket_check;
    int pocket_timeout_ms;
    struct quiet_cfg quiet;
    bool log;                      /* RAM ring buffer logging (0 flash wear) */
    bool log_persist;              /* Optional UFS file logging (default 0) */
};

static void cfg_defaults(struct config *c) {
    memset(c, 0, sizeof(*c));
    c->enabled = true;
    snprintf(c->slots[0], MAX_ACTION_LEN, "ocr");
    snprintf(c->slots[1], MAX_ACTION_LEN, "wechat_scan");
    snprintf(c->slots[2], MAX_ACTION_LEN, "alipay_pay");
    snprintf(c->slots[3], MAX_ACTION_LEN, "play_pause");
    c->off_unlock = UNLOCK_PRELOAD;
    c->haptic = true;
    c->haptic_effect = 0;
    c->touch_check = true;
    c->touch_debounce_ms = 1000;
    c->pocket_check = true;
    c->pocket_timeout_ms = 400;
    parse_quiet_hours("none", &c->quiet);
    c->log = true;
    c->log_persist = false;
}

static bool cfg_has_any_action(const struct config *c) {
    for (int i = 0; i < 4; i++) {
        if (!action_is_none(c->slots[i])) return true;
    }
    return false;
}

static bool cfg_has_off_action(const struct config *c) {
    return !action_is_none(c->slots[2]) || !action_is_none(c->slots[3]);
}

static int parse_bool(const char *v, bool *out) {
    if (strcmp(v, "1") == 0 || strcmp(v, "true") == 0 || strcmp(v, "on") == 0) {
        *out = true; return 0;
    }
    if (strcmp(v, "0") == 0 || strcmp(v, "false") == 0 || strcmp(v, "off") == 0) {
        *out = false; return 0;
    }
    return -1;
}

static int parse_int_range(const char *v, int lo, int hi, int *out) {
    if (!v || !*v) return -1;
    errno = 0;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (errno || !end || *end != '\0' || n < lo || n > hi) return -1;
    *out = (int)n;
    return 0;
}

static char *trim_ws(char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
    return s;
}

static int cfg_apply_kv(struct config *c, const char *kv, char *err, size_t err_cap) {
    if (strlen(kv) >= 512) {
        if (err) snprintf(err, err_cap, "太长：%.40s…", kv);
        return -1;
    }
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", kv);
    char *eq = strchr(buf, '=');
    if (!eq) {
        if (err) snprintf(err, err_cap, "不是 KEY=VALUE：%s", kv);
        return -1;
    }
    *eq = '\0';
    char *k = trim_ws(buf);
    char *v = trim_ws(eq + 1);
    if (!*k) {
        if (err) snprintf(err, err_cap, "不是 KEY=VALUE：%s", kv);
        return -1;
    }

    for (int i = 0; i < 4; i++) {
        if (strcmp(k, SLOT_KEYS[i]) == 0) {
            int kind = resolve_action_kind(v);
            if (kind < 0) {
                if (err) snprintf(err, err_cap, "%s：无效动作 %s", k, v);
                return -1;
            }
            if (i >= 2 && !action_allow_off(v)) {
                char lbl[64];
                format_action_label(v, lbl, sizeof(lbl));
                if (err) snprintf(err, err_cap, "%s：%s 不能在息屏时使用", k, lbl);
                return -1;
            }
            snprintf(c->slots[i], MAX_ACTION_LEN, "%s", v);
            return 0;
        }
    }

    if (strcmp(k, "ENABLED") == 0) {
        if (parse_bool(v, &c->enabled) != 0) goto bad_val;
        return 0;
    }
    if (strcmp(k, "OFF_UNLOCK") == 0) {
        if (strcmp(v, "preload") == 0) c->off_unlock = UNLOCK_PRELOAD;
        else if (strcmp(v, "unlock_first") == 0) c->off_unlock = UNLOCK_FIRST;
        else if (strcmp(v, "wake_only") == 0) c->off_unlock = UNLOCK_WAKE_ONLY;
        else goto bad_val;
        return 0;
    }
    if (strcmp(k, "HAPTIC") == 0) {
        if (parse_bool(v, &c->haptic) != 0) goto bad_val;
        return 0;
    }
    if (strcmp(k, "HAPTIC_EFFECT") == 0) {
        if (parse_int_range(v, 0, 31, &c->haptic_effect) != 0) goto bad_val;
        return 0;
    }
    if (strcmp(k, "TOUCH_CHECK") == 0) {
        if (parse_bool(v, &c->touch_check) != 0) goto bad_val;
        return 0;
    }
    if (strcmp(k, "TOUCH_DEBOUNCE_MS") == 0) {
        if (parse_int_range(v, 0, 5000, &c->touch_debounce_ms) != 0) goto bad_val;
        return 0;
    }
    if (strcmp(k, "POCKET_CHECK") == 0) {
        if (parse_bool(v, &c->pocket_check) != 0) goto bad_val;
        return 0;
    }
    if (strcmp(k, "POCKET_TIMEOUT_MS") == 0) {
        if (parse_int_range(v, 50, 2000, &c->pocket_timeout_ms) != 0) goto bad_val;
        return 0;
    }
    if (strcmp(k, "QUIET_HOURS") == 0) {
        if (!parse_quiet_hours(v, &c->quiet)) goto bad_val;
        return 0;
    }
    if (strcmp(k, "LOG") == 0) {
        if (parse_bool(v, &c->log) != 0) goto bad_val;
        return 0;
    }
    if (strcmp(k, "LOG_PERSIST") == 0) {
        if (parse_bool(v, &c->log_persist) != 0) goto bad_val;
        return 0;
    }

    if (err) snprintf(err, err_cap, "未知配置项 %s", k);
    return -1;

bad_val:
    if (err) snprintf(err, err_cap, "%s：无效的值 %s", k, v);
    return -1;
}

/* Returns 0 if loaded, 1 if file missing (defaults applied). */
static int cfg_load(struct config *c, char *first_err, size_t err_cap) {
    cfg_defaults(c);
    if (first_err && err_cap) first_err[0] = '\0';
    FILE *f = fopen(CONFIG_PATH, "re");
    if (!f) return 1;
    char line[600];
    while (fgets(line, sizeof(line), f)) {
        char *s = trim_ws(line);
        if (!*s || *s == '#') continue;
        char ebuf[192];
        if (cfg_apply_kv(c, s, ebuf, sizeof(ebuf)) != 0) {
            if (first_err && err_cap && !first_err[0]) {
                snprintf(first_err, err_cap, "%s", ebuf);
            }
        }
    }
    fclose(f);
    return 0;
}

/* Serializes the read-modify-write of config.conf between taptapd processes (WebUI toggles
 * that are clicked in quick succession start several `taptapd set` at once). The lock is held
 * on the data directory itself, so no lock file is left behind. Returns the fd to pass to
 * cfg_unlock, or -1 (no lock: carry on, a lost update beats a stuck UI). */
static int cfg_lock(void) {
    mkdir(DATA_DIR, 0700);
    int fd = open(DATA_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    for (int i = 0; i < 300; i++) { /* up to 3 s */
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
        if (errno != EWOULDBLOCK && errno != EINTR) break;
        usleep(10000);
    }
    close(fd);
    return -1;
}

static void cfg_unlock(int fd) {
    if (fd >= 0) close(fd); /* closing drops the lock */
}

static int cfg_save(const struct config *c) {
    char out[4096];
    struct sbuf sb;
    sb_init(&sb, out, sizeof(out));
    sb_printf(&sb,
        "# taptap v%s 背部轻敲配置。WebUI 会改写此文件；手改后执行 taptapd reload。\n"
        "# 内置动作：none(无) ocr(识别屏幕文字) wechat_scan(微信扫一扫) wechat_pay(微信付款码)\n"
        "#          alipay_scan(支付宝扫一扫) alipay_pay(支付宝付款码) play_pause(播放/暂停)\n"
        "# 打开应用：app:<包名>/<Activity>[@用户ID]（如 app:com.tencent.mm/.ui.LauncherUI@999）\n"
        "# 息屏不可用：ocr\n"
        "ENABLED=%d\n"
        "ON_DOUBLE=%s\n"
        "ON_TRIPLE=%s\n"
        "OFF_DOUBLE=%s\n"
        "OFF_TRIPLE=%s\n"
        "# 打开应用时的解锁策略（息屏，或亮屏停在锁屏界面时）：\n"
        "#   preload(先打开页面再弹指纹) | unlock_first(先解锁后打开) | wake_only(只点亮不解锁)\n"
        "OFF_UNLOCK=%s\n"
        "# 识别成功轻震；HAPTIC_EFFECT 为预置振感编号（0 轻点 1 双击 2 滴答 5 重击）\n"
        "HAPTIC=%d\n"
        "HAPTIC_EFFECT=%d\n"
        "# 亮屏：屏幕上有手指或手指抬起不足 TOUCH_DEBOUNCE_MS 毫秒时忽略敲击\n"
        "TOUCH_CHECK=%d\n"
        "TOUCH_DEBOUNCE_MS=%d\n"
        "# 息屏：先读一次口袋传感器，在口袋里/扣在桌上时忽略敲击\n"
        "POCKET_CHECK=%d\n"
        "POCKET_TIMEOUT_MS=%d\n"
        "# 可选夜间休眠（如 23:30-07:00，休眠期卸载传感器中枢零功耗；none 为关闭）\n"
        "QUIET_HOURS=%s\n"
        "# 内存日志（纯 RAM 32KiB 环形缓冲，零闪存写入）；排错时可设 LOG_PERSIST=1 写盘\n"
        "LOG=%d\n"
        "LOG_PERSIST=%d\n",
        TAPTAP_VERSION,
        c->enabled ? 1 : 0,
        c->slots[0], c->slots[1], c->slots[2], c->slots[3],
        unlock_mode_name(c->off_unlock),
        c->haptic ? 1 : 0,
        c->haptic_effect,
        c->touch_check ? 1 : 0,
        c->touch_debounce_ms,
        c->pocket_check ? 1 : 0,
        c->pocket_timeout_ms,
        c->quiet.raw,
        c->log ? 1 : 0,
        c->log_persist ? 1 : 0);

    if (sb.overflow) { errno = EMSGSIZE; return -1; }

    /* Skip disk write if identical to existing config.conf (zero unnecessary UFS wear) */
    int old_fd = open(CONFIG_PATH, O_RDONLY | O_CLOEXEC);
    if (old_fd >= 0) {
        char existing[4096];
        ssize_t n = read(old_fd, existing, sizeof(existing));
        close(old_fd);
        if (n == (ssize_t)sb.len && memcmp(existing, out, sb.len) == 0) {
            return 0;
        }
    }

    mkdir(DATA_DIR, 0700);
    int fd = open(CONFIG_TMP_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    ssize_t w = write(fd, out, sb.len);
    int fs_rc = (w == (ssize_t)sb.len) ? fsync(fd) : -1;
    close(fd);
    if (w != (ssize_t)sb.len || fs_rc != 0) {
        unlink(CONFIG_TMP_PATH);
        return -1;
    }
    if (rename(CONFIG_TMP_PATH, CONFIG_PATH) != 0) {
        unlink(CONFIG_TMP_PATH);
        return -1;
    }
    return 0;
}

static void cfg_to_json(const struct config *c, struct sbuf *sb);

/* What `status` prints when the daemon does not answer — or is still starting up. */
static void status_offline_json(struct sbuf *sb, const struct config *c, bool starting) {
    sb_printf(sb, "{\"running\":false,%s\"version\":\"%s\",\"config\":",
              starting ? "\"starting\":true," : "", TAPTAP_VERSION);
    cfg_to_json(c, sb);
    sb_printf(sb, "}\n");
}

static void cfg_to_json(const struct config *c, struct sbuf *sb) {
    sb_printf(sb, "{\"ENABLED\":%d", c->enabled ? 1 : 0);
    for (int i = 0; i < 4; i++) {
        sb_printf(sb, ",\"%s\":", SLOT_KEYS[i]);
        sb_json_str(sb, c->slots[i]);
    }
    sb_printf(sb, ",\"OFF_UNLOCK\":");
    sb_json_str(sb, unlock_mode_name(c->off_unlock));
    sb_printf(sb,
        ",\"HAPTIC\":%d,\"HAPTIC_EFFECT\":%d"
        ",\"TOUCH_CHECK\":%d,\"TOUCH_DEBOUNCE_MS\":%d"
        ",\"POCKET_CHECK\":%d,\"POCKET_TIMEOUT_MS\":%d"
        ",\"QUIET_HOURS\":",
        c->haptic ? 1 : 0, c->haptic_effect,
        c->touch_check ? 1 : 0, c->touch_debounce_ms,
        c->pocket_check ? 1 : 0, c->pocket_timeout_ms);
    sb_json_str(sb, c->quiet.raw);
    sb_printf(sb, ",\"LOG\":%d,\"LOG_PERSIST\":%d}",
              c->log ? 1 : 0, c->log_persist ? 1 : 0);
}

/* -------------------------------------------------------------------------- */
/* Zero-Flash RAM Ring Buffer Logger (Optional Disk Persistence)              */
/* -------------------------------------------------------------------------- */

static char g_log_ring[LOG_RING_SIZE];

static struct {
    size_t head;
    size_t len;
    int file_fd;
    bool to_stderr;
    bool persist;
} g_log = { .file_fd = -1 };

static void log_close_file(void) {
    if (g_log.file_fd >= 0) {
        close(g_log.file_fd);
        g_log.file_fd = -1;
    }
}

static void log_sync_persist(bool persist) {
    g_log.persist = persist;
    if (!persist) {
        log_close_file();
    }
}

static void log_ring_append(const char *data, size_t n) {
    if (n == 0) return;
    if (n >= LOG_RING_SIZE) {
        data += (n - (LOG_RING_SIZE - 1));
        n = LOG_RING_SIZE - 1;
    }
    if (g_log.len + n > LOG_RING_SIZE) {
        size_t drop = (g_log.len + n) - LOG_RING_SIZE;
        g_log.head = (g_log.head + drop) % LOG_RING_SIZE;
        g_log.len -= drop;
        /* Advance to next newline to keep top line clean */
        while (g_log.len > 0) {
            char ch = g_log_ring[g_log.head];
            g_log.head = (g_log.head + 1) % LOG_RING_SIZE;
            g_log.len--;
            if (ch == '\n') break;
        }
    }
    size_t tail = (g_log.head + g_log.len) % LOG_RING_SIZE;
    size_t first = LOG_RING_SIZE - tail;
    if (first > n) first = n;
    memcpy(g_log_ring + tail, data, first);
    if (n > first) memcpy(g_log_ring, data + first, n - first);
    g_log.len += n;
}

static void log_ring_clear(void) {
    g_log.head = 0;
    g_log.len = 0;
}

static void log_write_file(const char *line, size_t n) {
    if (!g_log.persist) return;
    if (g_log.file_fd < 0) {
        mkdir(DATA_DIR, 0700);
        g_log.file_fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (g_log.file_fd < 0) return;
    }
    struct stat st;
    if (fstat(g_log.file_fd, &st) == 0 && (size_t)st.st_size + n > LOG_FILE_MAX) {
        rename(LOG_PATH, LOG_OLD_PATH);
        close(g_log.file_fd);
        g_log.file_fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (g_log.file_fd < 0) return;
    }
    ssize_t unused = write(g_log.file_fd, line, n);
    (void)unused;
}

static void log_msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void log_msg(const char *fmt, ...) {
    char line[768];
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm lt;
    localtime_r(&tv.tv_sec, &lt);
    size_t pos = strftime(line, sizeof(line), "%m-%d %H:%M:%S", &lt);
    int ms = (int)(tv.tv_usec / 1000);
    int r = snprintf(line + pos, sizeof(line) - pos, ".%03d ", ms);
    if (r > 0) pos += (size_t)r;
    if (pos >= sizeof(line) - 2) pos = sizeof(line) - 2;

    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + pos, sizeof(line) - 1 - pos, fmt, ap);
    va_end(ap);
    if (m > 0) {
        pos += (size_t)m;
        if (pos > sizeof(line) - 2) pos = sizeof(line) - 2;
    }
    line[pos++] = '\n';

    log_ring_append(line, pos);
    if (g_log.to_stderr) {
        ssize_t unused = write(STDERR_FILENO, line, pos);
        (void)unused;
    }
    log_write_file(line, pos);
}

static void write_all_fd(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        off += (size_t)n;
    }
}

static void log_ring_dump_fd(int fd, int max_lines) {
    if (g_log.len == 0) return;
    if (max_lines <= 0) max_lines = 100;

    /* Linearize ring into stack-free static scratch? No, only called on socket read:
       compute start offset inside ring directly without extra copies! */
    size_t n = g_log.len;
    size_t skip = 0;
    int lines = 0;
    for (size_t i = n; i > 0; i--) {
        size_t idx = (g_log.head + i - 1) % LOG_RING_SIZE;
        if (g_log_ring[idx] == '\n' && i < n) {
            lines++;
            if (lines >= max_lines) {
                skip = i;
                break;
            }
        }
    }
    size_t start = (g_log.head + skip) % LOG_RING_SIZE;
    size_t rem = n - skip;
    size_t first = LOG_RING_SIZE - start;
    if (first > rem) first = rem;
    write_all_fd(fd, g_log_ring + start, first);
    if (rem > first) write_all_fd(fd, g_log_ring, rem - first);
}

/* -------------------------------------------------------------------------- */
/* Screen state                                                               */
/* -------------------------------------------------------------------------- */

struct screen_nodes {
    char dpms_path[128];
    char bl_power_path[128];
    char brightness_path[128];
};

struct screen_state {
    bool on;
    char dpms[16];
    int bl_power;
    int brightness;
};

static int find_sysfs_file(const char *dir_path, const char *prefix, const char *substr,
                           const char *leaf, char *out, size_t out_cap) {
    DIR *d = opendir(dir_path);
    if (!d) return -1;
    char best[256] = "";
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (prefix && strncmp(de->d_name, prefix, strlen(prefix)) != 0) continue;
        if (substr && !strstr(de->d_name, substr)) continue;
        char cand[256];
        snprintf(cand, sizeof(cand), "%s/%s/%s", dir_path, de->d_name, leaf);
        if (access(cand, R_OK) == 0) {
            if (!best[0] || strcmp(cand, best) < 0) {
                snprintf(best, sizeof(best), "%s", cand);
            }
        }
    }
    closedir(d);
    if (!best[0]) return -1;
    snprintf(out, out_cap, "%s", best);
    return 0;
}

static int screen_init(struct screen_nodes *sn) {
    memset(sn, 0, sizeof(*sn));
    int dpms_rc = find_sysfs_file(SYS_ROOT "/sys/class/drm", "card", "-DSI-", "dpms",
                                  sn->dpms_path, sizeof(sn->dpms_path));
    if (find_sysfs_file(SYS_ROOT "/sys/class/backlight", "panel0", NULL, "bl_power",
                        sn->bl_power_path, sizeof(sn->bl_power_path)) != 0) {
        find_sysfs_file(SYS_ROOT "/sys/class/backlight", NULL, NULL, "bl_power",
                        sn->bl_power_path, sizeof(sn->bl_power_path));
    }
    if (sn->bl_power_path[0]) {
        snprintf(sn->brightness_path, sizeof(sn->brightness_path), "%s", sn->bl_power_path);
        char *sl = strrchr(sn->brightness_path, '/');
        if (sl) {
            snprintf(sl + 1, sizeof(sn->brightness_path) - (size_t)(sl + 1 - sn->brightness_path),
                     "brightness");
            if (access(sn->brightness_path, R_OK) != 0) sn->brightness_path[0] = '\0';
        }
    }
    return dpms_rc;
}

static bool read_sysfs_trim(const char *path, char *out, size_t cap) {
    if (!path || !*path) return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    if (n < 0) return false;
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' '))
        out[--n] = '\0';
    return true;
}

static void screen_read(const struct screen_nodes *sn, struct screen_state *st) {
    memset(st, 0, sizeof(*st));
    st->bl_power = -1;
    st->brightness = -1;

    char tmp[32];
    if (read_sysfs_trim(sn->dpms_path, tmp, sizeof(tmp))) {
        snprintf(st->dpms, sizeof(st->dpms), "%.15s", tmp);
    }
    if (read_sysfs_trim(sn->bl_power_path, tmp, sizeof(tmp))) {
        st->bl_power = atoi(tmp);
    }
    if (read_sysfs_trim(sn->brightness_path, tmp, sizeof(tmp))) {
        st->brightness = atoi(tmp);
    }

    /* Measured on the Xiaomi 13: on = dpms "On" and bl_power 0; off = dpms "Off" and bl_power 4 */
    if (st->dpms[0]) {
        st->on = (strcmp(st->dpms, "On") == 0) && st->bl_power < 1;
    } else {
        st->on = (st->bl_power == 0);
    }
}

/* -------------------------------------------------------------------------- */
/* Touchscreen Palm / Finger Anti-Mistouch (Kernel EVIOCSMASK filtered)       */
/* -------------------------------------------------------------------------- */

struct touch_dev {
    int fd;
    char path[32];
    char name[64];
    int x_min, x_max;
    int y_min, y_max;
    int slots;
    bool use_boottime;
    int64_t last_up_ns;
};

enum touch_result_code {
    TOUCH_OK = 0,
    TOUCH_FINGER_DOWN = 1,
    TOUCH_RECENT_UP = 2,
    TOUCH_UNAVAILABLE = 3,
};

struct touch_check_res {
    int code;
    int x;
    int y;
    int64_t ago_ms;
};

static bool test_bit(const uint8_t *bits, int bit) {
    return (bits[bit / 8] & (1u << (bit % 8))) != 0;
}

static int touch_open(struct touch_dev *td) {
    memset(td, 0, sizeof(*td));
    td->fd = -1;

    DIR *d = opendir("/dev/input");
    if (!d) return -1;

    int best_ev = -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        int ev_num = -1;
        if (sscanf(de->d_name, "event%d", &ev_num) != 1 || ev_num < 0) continue;
        char p[32];
        snprintf(p, sizeof(p), "/dev/input/event%d", ev_num);
        int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        uint8_t ev_bits[8] = {0};
        uint8_t abs_bits[8] = {0};
        uint8_t key_bits[96] = {0};
        uint8_t prop_bits[8] = {0};

        bool ok =
            ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) >= 0 &&
            test_bit(ev_bits, EV_KEY) && test_bit(ev_bits, EV_ABS) &&
            ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) >= 0 &&
            test_bit(abs_bits, ABS_MT_SLOT) &&
            test_bit(abs_bits, ABS_MT_POSITION_X) &&
            test_bit(abs_bits, ABS_MT_POSITION_Y) &&
            test_bit(abs_bits, ABS_MT_TRACKING_ID) &&
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) >= 0 &&
            test_bit(key_bits, BTN_TOUCH) &&
            ioctl(fd, EVIOCGPROP(sizeof(prop_bits)), prop_bits) >= 0 &&
            test_bit(prop_bits, INPUT_PROP_DIRECT);

        close(fd);
        if (ok && (best_ev < 0 || ev_num < best_ev)) {
            best_ev = ev_num;
        }
    }
    closedir(d);

    if (best_ev < 0) return -1;
    snprintf(td->path, sizeof(td->path), "/dev/input/event%d", best_ev);
    int fd = open(td->path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;

    if (ioctl(fd, EVIOCGNAME(sizeof(td->name) - 1), td->name) < 0) {
        snprintf(td->name, sizeof(td->name), "?");
    }

    struct input_absinfo ax = {0}, ay = {0}, as = {0};
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) < 0 ||
        ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) < 0 ||
        ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &as) < 0 ||
        ax.maximum <= ax.minimum || ay.maximum <= ay.minimum) {
        close(fd);
        return -1;
    }

    td->x_min = ax.minimum;
    td->x_max = ax.maximum;
    td->y_min = ay.minimum;
    td->y_max = ay.maximum;
    td->slots = (as.maximum >= 0 && as.maximum < 32) ? (as.maximum + 1) : 10;

    int clkid = CLOCK_BOOTTIME;
    td->use_boottime = (ioctl(fd, EVIOCSCLOCKID, &clkid) == 0);

    /* Filter in kernel: ONLY queue EV_KEY/BTN_TOUCH (zero 240Hz EV_ABS overhead!) */
    uint64_t ev_mask = (1ULL << EV_KEY);
    struct input_mask m_ev = {
        .type = EV_SYN,
        .codes_size = sizeof(ev_mask),
        .codes_ptr = (uint64_t)(uintptr_t)&ev_mask
    };
    uint8_t key_mask[96] = {0};
    key_mask[BTN_TOUCH / 8] |= (uint8_t)(1u << (BTN_TOUCH % 8));
    struct input_mask m_key = {
        .type = EV_KEY,
        .codes_size = sizeof(key_mask),
        .codes_ptr = (uint64_t)(uintptr_t)key_mask
    };
    if (ioctl(fd, EVIOCSMASK, &m_ev) < 0 || ioctl(fd, EVIOCSMASK, &m_key) < 0) {
        close(fd);
        return -1;
    }

    /* Drain any stale events */
    struct input_event evs[64];
    for (int i = 0; i < 32; i++) {
        if (read(fd, evs, sizeof(evs)) <= 0) break;
    }

    td->fd = fd;
    return 0;
}

static void touch_close(struct touch_dev *td) {
    if (td->fd >= 0) {
        close(td->fd);
        td->fd = -1;
    }
}

/* HyperOS ignores touches in the 50 px left and right margins and the top 100 px of a 1080x2400
 * screen (palm and edge-gesture area); the same proportions here, whatever the touch resolution. */
static bool touch_in_region(const struct touch_dev *td, int64_t x, int64_t y) {
    int64_t x_span = (int64_t)td->x_max - td->x_min + 1;
    int64_t y_span = (int64_t)td->y_max - td->y_min + 1;
    int64_t x_margin = (x_span * 50) / 1080;
    int64_t y_top_margin = (y_span * 100) / 2400;
    if (x < td->x_min + x_margin || x > td->x_max - x_margin) return false;
    if (y < td->y_min + y_top_margin) return false;
    return true;
}

static void touch_check(struct touch_dev *td, int debounce_ms, struct touch_check_res *res) {
    memset(res, 0, sizeof(*res));
    if (td->fd < 0) {
        res->code = TOUCH_UNAVAILABLE;
        return;
    }

    /* 1. Drain queued BTN_TOUCH events (bounded loop) to capture latest finger-up timestamp */
    struct input_event evs[64];
    for (int iter = 0; iter < 64; iter++) {
        ssize_t n = read(td->fd, evs, sizeof(evs));
        if (n < (ssize_t)sizeof(struct input_event)) break;
        size_t cnt = (size_t)n / sizeof(struct input_event);
        for (size_t i = 0; i < cnt; i++) {
            if (evs[i].type == EV_KEY && evs[i].code == BTN_TOUCH && evs[i].value == 0) {
                td->last_up_ns = (int64_t)evs[i].time.tv_sec * 1000000000LL +
                                 (int64_t)evs[i].time.tv_usec * 1000LL;
            }
        }
    }

    /* 2. Check current BTN_TOUCH state + MT slot coordinates */
    uint8_t key_state[96] = {0};
    if (ioctl(td->fd, EVIOCGKEY(sizeof(key_state)), key_state) >= 0 &&
        test_bit(key_state, BTN_TOUCH)) {
        struct { uint32_t code; int32_t val[32]; } q_id = {0}, q_x = {0}, q_y = {0};
        int slots = td->slots;
        if (slots > 32) slots = 32;
        size_t qsz = sizeof(uint32_t) + (size_t)slots * sizeof(int32_t);
        q_id.code = ABS_MT_TRACKING_ID;
        q_x.code  = ABS_MT_POSITION_X;
        q_y.code  = ABS_MT_POSITION_Y;

        if (ioctl(td->fd, EVIOCGMTSLOTS(qsz), &q_id) < 0 ||
            ioctl(td->fd, EVIOCGMTSLOTS(qsz), &q_x) < 0 ||
            ioctl(td->fd, EVIOCGMTSLOTS(qsz), &q_y) < 0) {
            res->code = TOUCH_FINGER_DOWN;
            res->x = -1;
            res->y = -1;
            return;
        }

        for (int i = 0; i < slots; i++) {
            if (q_id.val[i] < 0) continue;
            int64_t x = q_x.val[i];
            int64_t y = q_y.val[i];
            if (!touch_in_region(td, x, y)) continue;
            res->code = TOUCH_FINGER_DOWN;
            res->x = (int)x;
            res->y = (int)y;
            return;
        }
    }

    /* 3. Debounce after finger lift */
    if (td->last_up_ns > 0 && debounce_ms > 0) {
        int64_t now_ns = td->use_boottime ? now_boot_ns() : now_real_ns();
        int64_t diff_ns = now_ns - td->last_up_ns;
        if (diff_ns >= -1000000LL) {
            int64_t ago_ms = diff_ns / 1000000LL;
            if (ago_ms < 0) ago_ms = 0;
            if (ago_ms < debounce_ms) {
                res->code = TOUCH_RECENT_UP;
                res->ago_ms = ago_ms;
                return;
            }
        }
    }

    res->code = TOUCH_OK;
}

/* -------------------------------------------------------------------------- */
/* Child Process Spawner & Action State Machine                               */
/* -------------------------------------------------------------------------- */

static int g_devnull_fd = -1;

static pid_t spawn_cmd(char *const argv[]) {
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&attr);

    if (g_devnull_fd >= 0) {
        posix_spawn_file_actions_adddup2(&fa, g_devnull_fd, 0);
        posix_spawn_file_actions_adddup2(&fa, g_devnull_fd, 1);
        posix_spawn_file_actions_adddup2(&fa, g_devnull_fd, 2);
    }

    sigset_t empty, def;
    sigemptyset(&empty);
    sigemptyset(&def);
    sigaddset(&def, SIGPIPE);
    sigaddset(&def, SIGCHLD);
    sigaddset(&def, SIGTERM);
    sigaddset(&def, SIGINT);
    sigaddset(&def, SIGHUP);
    posix_spawnattr_setsigmask(&attr, &empty);
    posix_spawnattr_setsigdefault(&attr, &def);
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setflags(&attr,
        POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);

    pid_t pid = -1;
    int rc = posix_spawn(&pid, argv[0], &fa, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    return pid;
}

static pid_t spawn_haptic(int effect) {
    char eff_s[16];
    snprintf(eff_s, sizeof(eff_s), "%d", effect);
    char *argv[] = { CMD_BIN, "vibrator_manager", "synced", "-f", "prebaked", eff_s, NULL };
    return spawn_cmd(argv);
}

struct action_runner {
    bool active;
    char action_str[MAX_ACTION_LEN];
    char label[64];
    bool screen_on;
    int step_count;
    int step_idx;
    char *const *steps[4];
    int step_rc[4];
    pid_t child_pid;
    int64_t step_deadline_ms;
    int64_t start_ms;
    pid_t haptic_pid;
    int64_t haptic_deadline_ms;
    bool failed;
    bool unlock_ignored; /* the closing dismiss-keyguard did not succeed; the action itself ran */

    /* Static storage for dynamically built app: start-activity argv */
    struct parsed_app app_buf;
    char *app_argv[16];
};

static char *const *build_app_argv(struct action_runner *ar, const char *spec) {
    if (!parse_app_spec(spec, &ar->app_buf)) return NULL;
    int i = 0;
    ar->app_argv[i++] = CMD_BIN;
    ar->app_argv[i++] = "activity";
    ar->app_argv[i++] = "start-activity";
    ar->app_argv[i++] = "--user";
    ar->app_argv[i++] = ar->app_buf.user;
    ar->app_argv[i++] = "-a";
    ar->app_argv[i++] = "android.intent.action.MAIN";
    ar->app_argv[i++] = "-c";
    ar->app_argv[i++] = "android.intent.category.LAUNCHER";
    if (ar->app_buf.component[0]) {
        ar->app_argv[i++] = "-n";
        ar->app_argv[i++] = ar->app_buf.component;
    } else {
        ar->app_argv[i++] = "-p";
        ar->app_argv[i++] = ar->app_buf.pkg;
    }
    /* Standard launcher flags: NEW_TASK | RESET_TASK_IF_NEEDED (preserves recents & task stack) */
    ar->app_argv[i++] = "-f";
    ar->app_argv[i++] = "0x10200000";
    ar->app_argv[i++] = NULL;
    return ar->app_argv;
}

static bool action_prepare(struct action_runner *ar, const char *act_str,
                           bool screen_on, int off_unlock) {
    /* Preserve active haptic_pid across resets only if somehow still running? No, callers check busy. */
    pid_t prev_haptic = ar->haptic_pid;
    int64_t prev_haptic_dl = ar->haptic_deadline_ms;

    memset(ar, 0, sizeof(*ar));
    ar->child_pid = -1;
    ar->haptic_pid = prev_haptic;
    ar->haptic_deadline_ms = prev_haptic_dl;
    for (int i = 0; i < 4; i++) ar->step_rc[i] = -1;

    snprintf(ar->action_str, sizeof(ar->action_str), "%s", act_str);
    format_action_label(act_str, ar->label, sizeof(ar->label));
    ar->screen_on = screen_on;

    int kind = resolve_action_kind(act_str);
    char *const *main_argv = NULL;
    if (kind > ACT_NONE && kind < ACT_BUILTIN_COUNT) {
        main_argv = BUILTIN_ACTS[kind].argv;
    } else if (kind == ACT_CUSTOM_APP) {
        main_argv = build_app_argv(ar, act_str);
    }
    if (!main_argv) return false;

    if (action_needs_unlock(act_str)) {
        /* Screen off: wake first. Screen on but locked: the same without the wake, because the
         * app would otherwise open behind the lock screen. When the phone is already unlocked,
         * dismiss-keyguard does nothing. */
        if (!screen_on) ar->steps[ar->step_count++] = ARGV_WAKEUP;
        if (off_unlock == UNLOCK_FIRST) {
            ar->steps[ar->step_count++] = ARGV_DISMISS_KG;
            ar->steps[ar->step_count++] = main_argv;
        } else if (off_unlock == UNLOCK_WAKE_ONLY) {
            ar->steps[ar->step_count++] = main_argv;
        } else {
            /* UNLOCK_PRELOAD: open the page behind the lock screen, then ask for unlock */
            ar->steps[ar->step_count++] = main_argv;
            ar->steps[ar->step_count++] = ARGV_DISMISS_KG;
        }
    } else {
        ar->steps[ar->step_count++] = main_argv;
    }

    ar->active = true;
    return true;
}

static int action_launch_step(struct action_runner *ar) {
    if (ar->step_idx >= ar->step_count) {
        ar->active = false;
        return 0;
    }
    pid_t pid = spawn_cmd(ar->steps[ar->step_idx]);
    ar->child_pid = pid;
    if (pid < 1) {
        log_msg("错误：无法启动 %s %s：%s",
                ar->steps[ar->step_idx][1] ? ar->steps[ar->step_idx][1] : "",
                ar->steps[ar->step_idx][2] ? ar->steps[ar->step_idx][2] : "",
                strerror(errno));
        ar->active = false;
        ar->failed = true;
        return -1;
    }
    ar->step_deadline_ms = now_mono_ms() + ACTION_STEP_TIMEOUT_MS;
    return 0;
}

/* The dismiss-keyguard that closes a preloaded action is best effort: the app is already open,
 * and when the phone was unlocked anyway there is nothing for it to do. */
static bool step_is_soft(const struct action_runner *ar) {
    return ar->step_idx > 0 && ar->step_idx == ar->step_count - 1 &&
           ar->steps[ar->step_idx] == ARGV_DISMISS_KG;
}

/* Reap exited children; returns true if the active action just finished. */
static bool action_reap(struct action_runner *ar) {
    bool finished = false;
    int status = 0;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (pid == ar->haptic_pid) {
            ar->haptic_pid = -1;
            continue;
        }
        if (!ar->active || pid != ar->child_pid) continue;

        int rc;
        if (WIFEXITED(status)) rc = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) rc = 128 + WTERMSIG(status);
        else rc = 128;

        ar->step_rc[ar->step_idx] = rc;
        ar->child_pid = -1;

        if (rc != 0) {
            if (step_is_soft(ar)) ar->unlock_ignored = true;
            else ar->failed = true;
            ar->active = false;
            finished = true;
        } else {
            ar->step_idx++;
            if (ar->step_idx < ar->step_count) {
                if (action_launch_step(ar) < 0) finished = true;
            } else {
                ar->active = false;
                finished = true;
            }
        }
    }
    return finished;
}

static void action_timeout(struct action_runner *ar) {
    if (ar->child_pid > 0) {
        kill(-ar->child_pid, SIGKILL);
        int st = 0;
        waitpid(ar->child_pid, &st, WNOHANG);
        ar->child_pid = -1;
    }
    if (ar->haptic_pid > 0) {
        kill(-ar->haptic_pid, SIGKILL);
        int st = 0;
        waitpid(ar->haptic_pid, &st, WNOHANG);
        ar->haptic_pid = -1;
    }
    int idx = ar->step_idx < 4 ? ar->step_idx : 3;
    ar->step_rc[idx] = 124;
    if (step_is_soft(ar)) ar->unlock_ignored = true;
    else ar->failed = true;
    ar->active = false;
}

static void action_format_result(const struct action_runner *ar, struct sbuf *sb) {
    int64_t dur = now_mono_ms() - ar->start_ms;
    sb_printf(sb, "%s %s，%lldms", ar->failed ? "失败" : "完成", ar->label, (long long)dur);
    if (!ar->failed) {
        if (ar->unlock_ignored) {
            int rc = ar->step_rc[ar->step_count - 1];
            if (rc == 124) sb_printf(sb, "（请求解锁超时，已忽略）");
            else sb_printf(sb, "（请求解锁退出码 %d，已忽略）", rc);
        }
        return;
    }
    sb_printf(sb, "（");
    for (int i = 0; i < ar->step_count; i++) {
        const char *s1 = ar->steps[i][1] ? ar->steps[i][1] : "";
        const char *s2 = ar->steps[i][2] ? ar->steps[i][2] : "";
        sb_printf(sb, "%s%s %s ", i > 0 ? "，" : "", s1, s2);
        if (ar->step_rc[i] == -1) sb_printf(sb, "未执行");
        else if (ar->step_rc[i] == 124) sb_printf(sb, "超时");
        else sb_printf(sb, "退出码 %d", ar->step_rc[i]);
    }
    sb_printf(sb, "）");
}

/* -------------------------------------------------------------------------- */
/* Daemon Global State                                                        */
/* -------------------------------------------------------------------------- */

static struct {
    struct config cfg;

    ALooper *looper;
    ASensorManager *mgr;
    ASensor const *dbtap_wake;
    ASensor const *dbtap_nonwake;
    ASensor const *dbtap_active; /* currently selected/registered sensor */
    ASensorEventQueue *dbtap_q;
    bool dbtap_registered;

    ASensor const *pocket_sensor;
    ASensorEventQueue *pocket_q;

    struct touch_dev touch;
    struct screen_nodes screen;

    int sock_fd;
    int sig_fd;
    int quiet_tfd;
    bool quiet_active;
    bool quiet_armed; /* the alarm timer is set (timerfd_gettime cannot tell: an expiry stays after a disarm) */

    int wl_fd;
    int wul_fd;
    bool wl_held;

    struct action_runner runner;

    bool pocket_pending;
    char pocket_action[MAX_ACTION_LEN];
    int64_t pocket_start_ms;
    int64_t pocket_deadline_ms;

    bool sim_pending;
    int sim_event;
    int64_t sim_deadline_ms;

    struct {
        uint32_t dbl, tpl, other, executed, failed, touch, pocket, unbound, busy, stale;
    } counts;

    char last[512];
    time_t last_ts;
    time_t start_ts;
    char moddir[200];
    char pending_prefix[256];
} g;

/* -------------------------------------------------------------------------- */
/* WakeLock Helpers                                                           */
/* -------------------------------------------------------------------------- */

static void wl_acquire_ms(int64_t ms) {
    if (g.wl_fd < 0) return;
    char buf[48];
    int n = snprintf(buf, sizeof(buf), "taptapd %lld", (long long)(ms * 1000000LL));
    if (n > 0 && write(g.wl_fd, buf, (size_t)n) == n) {
        g.wl_held = true;
    }
}

static void wl_release_if_idle(void) {
    if (!g.wl_held || g.wul_fd < 0) return;
    if (g.runner.active || g.runner.haptic_pid > 0 || g.pocket_pending || g.sim_pending)
        return;
    ssize_t unused = write(g.wul_fd, "taptapd", 7);
    (void)unused;
    g.wl_held = false;
}

/* -------------------------------------------------------------------------- */
/* module.prop Sync (memcmp skip-if-unchanged -> zero unnecessary flash I/O)  */
/* -------------------------------------------------------------------------- */

static void sync_module_prop(void) {
    if (!g.moddir[0]) return;
    char prop_path[256], tmp_path[264];
    snprintf(prop_path, sizeof(prop_path), "%s/module.prop", g.moddir);
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", prop_path);

    int fd = open(prop_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char orig[2048];
    ssize_t orig_len = read(fd, orig, sizeof(orig) - 1);
    close(fd);
    if (orig_len < 1) return;
    orig[orig_len] = '\0';

    char desc[512];
    struct sbuf dsb;
    sb_init(&dsb, desc, sizeof(desc));

    if (!g.dbtap_wake && !g.dbtap_nonwake) {
        sb_printf(&dsb, "❌ 未找到背部轻敲传感器（xiaomi.sensor.dbtap）");
    } else if (!g.cfg.enabled) {
        sb_printf(&dsb, "⏸ 已暂停（WebUI 或执行按钮恢复）");
    } else if (!cfg_has_any_action(&g.cfg)) {
        sb_printf(&dsb, "⏹ 未绑定动作（在 WebUI 里选择）");
    } else if (g.quiet_active) {
        sb_printf(&dsb, "🌙 夜间休眠中（%s）", g.cfg.quiet.raw);
    } else {
        char l0[64], l1[64], l2[64], l3[64];
        format_action_label(g.cfg.slots[0], l0, sizeof(l0));
        format_action_label(g.cfg.slots[1], l1, sizeof(l1));
        format_action_label(g.cfg.slots[2], l2, sizeof(l2));
        format_action_label(g.cfg.slots[3], l3, sizeof(l3));
        sb_printf(&dsb, "✅ 亮屏 双击·%s 三击·%s ｜ 息屏 双击·%s 三击·%s", l0, l1, l2, l3);
    }
    const char *mode_tag = (!g.dbtap_registered) ? " · 传感器已卸载"
        : (g.dbtap_active && g_api.ASensor_isWakeUpSensor(g.dbtap_active))
            ? " · 传感器中枢识别，平时零唤醒"
            : " · 亮屏专用非唤醒，息屏零唤醒";
    sb_printf(&dsb, "%s", mode_tag);

    char out[2560];
    struct sbuf osb;
    sb_init(&osb, out, sizeof(out));
    bool replaced = false;
    char *cur = orig;
    while (*cur) {
        char *nl = strchr(cur, '\n');
        if (nl) *nl = '\0';
        if (strncmp(cur, "description=", 12) == 0) {
            sb_printf(&osb, "description=%s\n", desc);
            replaced = true;
        } else {
            sb_printf(&osb, "%s\n", cur);
        }
        if (!nl) break;
        cur = nl + 1;
    }
    if (!replaced) sb_printf(&osb, "description=%s\n", desc);
    if (osb.overflow) return;

    /* Skip rewrite if byte-for-byte identical */
    int check_fd = open(prop_path, O_RDONLY | O_CLOEXEC);
    if (check_fd >= 0) {
        char cur_disk[2560];
        ssize_t dn = read(check_fd, cur_disk, sizeof(cur_disk));
        close(check_fd);
        if (dn == (ssize_t)osb.len && memcmp(cur_disk, out, osb.len) == 0) return;
    }

    int wfd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (wfd < 0) return;
    ssize_t wn = write(wfd, out, osb.len);
    int prop_sync = (wn == (ssize_t)osb.len) ? fsync(wfd) : -1;
    close(wfd);
    if (wn != (ssize_t)osb.len || prop_sync != 0 || rename(tmp_path, prop_path) != 0) {
        unlink(tmp_path);
    }
}

/* -------------------------------------------------------------------------- */
/* Smart Sensor Registration & Quiet Timer                                    */
/* -------------------------------------------------------------------------- */

static void arm_quiet_timer(void) {
    if (g.quiet_tfd < 0) return;
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    /* No alarm (it would wake the AP at both boundaries) while paused or with nothing bound */
    if (!g.cfg.quiet.enabled || !g.cfg.enabled || !cfg_has_any_action(&g.cfg)) {
        g.quiet_active = false;
        g.quiet_armed = false;
        timerfd_settime(g.quiet_tfd, 0, &its, NULL);
        return;
    }
    time_t now = time(NULL);
    time_t next = 0;
    g.quiet_active = quiet_is_active_at(&g.cfg.quiet, now, &next);
    g.quiet_armed = next > 0;
    if (next > 0) {
        its.it_value.tv_sec = next;
        its.it_value.tv_nsec = 50000000; /* +50ms guard past boundary second */
        if (timerfd_settime(g.quiet_tfd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &its, NULL) != 0) {
            timerfd_settime(g.quiet_tfd, TFD_TIMER_ABSTIME, &its, NULL);
        }
    }
}

static void sync_sensor_state(void) {
    ASensor const *want = NULL;
    if (g.cfg.enabled && !g.quiet_active && cfg_has_any_action(&g.cfg)) {
        if (cfg_has_off_action(&g.cfg)) {
            want = g.dbtap_wake ? g.dbtap_wake : g.dbtap_nonwake;
        } else {
            /* Screen-on only: downgrade to Non-wakeup -> 0 AP wakeups when screen off! */
            want = g.dbtap_nonwake ? g.dbtap_nonwake : g.dbtap_wake;
        }
    }

    if (g.dbtap_registered && g.dbtap_active != want) {
        if (g.dbtap_q && g.dbtap_active) {
            g_api.ASensorEventQueue_disableSensor(g.dbtap_q, g.dbtap_active);
        }
        g.dbtap_registered = false;
        g.dbtap_active = NULL;
    }

    if (want && !g.dbtap_registered && g.dbtap_q) {
        int rc = g_api.ASensorEventQueue_registerSensor(g.dbtap_q, want, 0, 0);
        if (rc < 0) rc = g_api.ASensorEventQueue_enableSensor(g.dbtap_q, want);
        if (rc < 0) {
            log_msg("错误：注册背部轻敲传感器失败 (%d)", rc);
        } else {
            g.dbtap_active = want;
            g.dbtap_registered = true;
        }
    }
    sync_module_prop();
}

/* -------------------------------------------------------------------------- */
/* Recording Results & Trigger Dispatch                                       */
/* -------------------------------------------------------------------------- */

static void record_event(const char *prefix, const char *outcome) {
    snprintf(g.last, sizeof(g.last), "%s → %s", prefix, outcome);
    g.last_ts = time(NULL);
    if (g.cfg.log) log_msg("%s", g.last);
}

static void on_action_finished(void) {
    char res[320];
    struct sbuf sb;
    sb_init(&sb, res, sizeof(res));
    action_format_result(&g.runner, &sb);
    if (g.runner.failed) g.counts.failed++;
    else g.counts.executed++;
    record_event(g.pending_prefix, res);
}

static void execute_action(const char *act_str, bool screen_on) {
    wl_acquire_ms(26000);
    if (!action_prepare(&g.runner, act_str, screen_on, g.cfg.off_unlock)) {
        g.counts.failed++;
        record_event(g.pending_prefix, "启动失败（无效动作）");
        return;
    }
    g.runner.start_ms = now_mono_ms();
    if (g.runner.haptic_pid > 0) {
        /* action_prepare kept the previous one's pid; it would lose its timeout otherwise */
        kill(-g.runner.haptic_pid, SIGKILL);
        waitpid(g.runner.haptic_pid, NULL, WNOHANG);
        g.runner.haptic_pid = -1;
    }
    if (g.cfg.haptic) {
        g.runner.haptic_pid = spawn_haptic(g.cfg.haptic_effect);
        if (g.runner.haptic_pid > 0) {
            g.runner.haptic_deadline_ms = g.runner.start_ms + HAPTIC_TIMEOUT_MS;
        }
    }
    if (action_launch_step(&g.runner) < 0) {
        g.counts.failed++;
        record_event(g.pending_prefix, "启动失败");
    }
}

static void handle_tap(int tap_type, bool simulated, int64_t age_ms) {
    const char *tap_name = (tap_type == 2) ? "双击" : (tap_type == 3) ? "三击" : NULL;
    if (!tap_name) {
        g.counts.other++;
        if (g.cfg.log) log_msg("未知事件 %d，忽略", tap_type);
        return;
    }
    if (tap_type == 2) g.counts.dbl++;
    else g.counts.tpl++;

    struct screen_state ss;
    screen_read(&g.screen, &ss);

    char prefix[256];
    size_t pl = (size_t)snprintf(prefix, sizeof(prefix), "%s%s %s(dpms=%s bl=%d br=%d)",
                                 simulated ? "模拟" : "", tap_name, ss.on ? "亮屏" : "息屏",
                                 ss.dpms[0] ? ss.dpms : "?", ss.bl_power, ss.brightness);
    if (age_ms != AGE_UNKNOWN && pl < sizeof(prefix)) {
        /* How long the sensor event waited before we read it: shows whether the hub ever lags. */
        snprintf(prefix + pl, sizeof(prefix) - pl, " 事件延迟 %lldms", (long long)age_ms);
    }

    if (g.runner.active || g.pocket_pending) {
        g.counts.busy++;
        record_event(prefix, "上一个动作还在执行，忽略");
        return;
    }
    if (!g.cfg.enabled && !simulated) {
        record_event(prefix, "已暂停，忽略");
        return;
    }

    int slot = (ss.on ? 0 : 2) + (tap_type == 3 ? 1 : 0);
    const char *act = g.cfg.slots[slot];
    if (action_is_none(act)) {
        g.counts.unbound++;
        record_event(prefix, "未绑定");
        return;
    }

    if (ss.on && g.cfg.touch_check && !simulated) {
        struct touch_check_res tr;
        touch_check(&g.touch, g.cfg.touch_debounce_ms, &tr);
        if (tr.code == TOUCH_FINGER_DOWN) {
            char msg[96];
            snprintf(msg, sizeof(msg), "拦截：屏幕上有手指 (%d,%d)", tr.x, tr.y);
            g.counts.touch++;
            record_event(prefix, msg);
            return;
        }
        if (tr.code == TOUCH_RECENT_UP) {
            char msg[96];
            snprintf(msg, sizeof(msg), "拦截：手指抬起才 %lldms", (long long)tr.ago_ms);
            g.counts.touch++;
            record_event(prefix, msg);
            return;
        }
    }

    snprintf(g.pending_prefix, sizeof(g.pending_prefix), "%s", prefix);

    if (!ss.on && g.cfg.pocket_check && g.pocket_sensor && g.pocket_q) {
        wl_acquire_ms(g.cfg.pocket_timeout_ms + 3000);
        if (g_api.ASensorEventQueue_registerSensor(g.pocket_q, g.pocket_sensor, 0, 0) < 0 &&
            g_api.ASensorEventQueue_enableSensor(g.pocket_q, g.pocket_sensor) < 0) {
            size_t len = strlen(g.pending_prefix);
            snprintf(g.pending_prefix + len, sizeof(g.pending_prefix) - len, " 口袋传感器无法启用");
            execute_action(act, false);
            return;
        }
        g.pocket_pending = true;
        snprintf(g.pocket_action, sizeof(g.pocket_action), "%s", act);
        g.pocket_start_ms = now_mono_ms();
        g.pocket_deadline_ms = g.pocket_start_ms + g.cfg.pocket_timeout_ms;
        return;
    }

    execute_action(act, ss.on);
}

/* -------------------------------------------------------------------------- */
/* Control Socket Server & Client                                             */
/* -------------------------------------------------------------------------- */

static socklen_t make_sock_addr(struct sockaddr_un *sa) {
    memset(sa, 0, sizeof(*sa));
    sa->sun_family = AF_UNIX;
    sa->sun_path[0] = '\0';
    memcpy(sa->sun_path + 1, SOCK_NAME, sizeof(SOCK_NAME) - 1);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (sizeof(SOCK_NAME) - 1));
}

static void daemon_cleanup(void) {
    if (g.runner.child_pid > 0) kill(-g.runner.child_pid, SIGKILL);
    if (g.runner.haptic_pid > 0) kill(-g.runner.haptic_pid, SIGKILL);
    if (g.dbtap_registered && g.dbtap_q && g.dbtap_active) {
        g_api.ASensorEventQueue_disableSensor(g.dbtap_q, g.dbtap_active);
        g.dbtap_registered = false;
    }
    if (g.pocket_pending && g.pocket_q && g.pocket_sensor) {
        g_api.ASensorEventQueue_disableSensor(g.pocket_q, g.pocket_sensor);
        g.pocket_pending = false;
    }
    if (g.wl_held && g.wul_fd >= 0) {
        ssize_t unused = write(g.wul_fd, "taptapd", 7);
        (void)unused;
        g.wl_held = false;
    }
    touch_close(&g.touch);
    log_close_file();
}

/* Reads the request line of an accepted control connection into req. Only root may talk to the
 * daemon: returns false (nothing read) for anyone else. */
static bool client_read_request(int cfd, char *req, size_t cap) {
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct ucred cred;
    socklen_t clen = sizeof(cred);
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 || cred.uid != 0) return false;

    size_t rlen = 0;
    while (rlen + 1 < cap) {
        ssize_t n = read(cfd, req + rlen, cap - 1 - rlen);
        if (n <= 0) break;
        rlen += (size_t)n;
        if (memchr(req, '\n', rlen)) break;
    }
    req[rlen] = '\0';
    char *nl = strchr(req, '\n');
    if (nl) *nl = '\0';
    return true;
}

static void handle_client(int cfd) {
    char req[MAX_CMD_LEN];
    if (!client_read_request(cfd, req, sizeof(req))) {
        close(cfd);
        return;
    }

    /* Streaming RAM ring log command */
    if (strcmp(req, "log") == 0 || strncmp(req, "log ", 4) == 0) {
        int lines = 100;
        if (req[3] == ' ') {
            int n = atoi(req + 4);
            if (n > 0) lines = n;
        }
        log_ring_dump_fd(cfd, lines);
        close(cfd);
        return;
    }

    char resp[MAX_STATUS_RESP];
    struct sbuf sb;
    sb_init(&sb, resp, sizeof(resp));

    if (strcmp(req, "ping") == 0) {
        sb_printf(&sb, "pong\n");
    } else if (strcmp(req, "log-clear") == 0) {
        log_ring_clear();
        sb_printf(&sb, "ok\n");
    } else if (strcmp(req, "quit") == 0) {
        sb_printf(&sb, "ok\n");
        write_all_fd(cfd, resp, sb.len);
        close(cfd);
        log_msg("收到退出命令");
        daemon_cleanup();
        exit(0);
    } else if (strcmp(req, "reload") == 0) {
        char ebuf[192];
        cfg_load(&g.cfg, ebuf, sizeof(ebuf));
        if (ebuf[0]) log_msg("配置有误（已用默认值）：%s", ebuf);
        log_sync_persist(g.cfg.log_persist);
        arm_quiet_timer();
        sync_sensor_state();
        log_msg("配置已更新：%s 亮屏 %s/%s 息屏 %s/%s（静默=%s）",
                g.cfg.enabled ? "启用" : "暂停",
                g.cfg.slots[0], g.cfg.slots[1], g.cfg.slots[2], g.cfg.slots[3],
                g.cfg.quiet.raw);
        sb_printf(&sb, "ok\n");
    } else if (strcmp(req, "status") == 0) {
        struct screen_state ss;
        screen_read(&g.screen, &ss);
        time_t now = time(NULL);
        ASensor const *rep = g.dbtap_active ? g.dbtap_active
                           : (g.dbtap_wake ? g.dbtap_wake : g.dbtap_nonwake);
        const char *mode = !g.cfg.enabled ? "paused"
                         : g.quiet_active ? "quiet"
                         : !g.dbtap_registered ? "off"
                         : (rep && g_api.ASensor_isWakeUpSensor(rep)) ? "wakeup"
                         : "non_wakeup";

        sb_printf(&sb, "{\"running\":true,\"version\":\"%s\",\"pid\":%d,\"uptime\":%lld,",
                  TAPTAP_VERSION, (int)getpid(), (long long)(now - g.start_ts));
        sb_printf(&sb, "\"sensor\":{\"found\":%s,\"name\":", rep ? "true" : "false");
        sb_json_str(&sb, rep ? g_api.ASensor_getName(rep) : "");
        sb_printf(&sb, ",\"wakeup\":%s,\"handle\":\"0x%08x\",\"registered\":%s,"
                       "\"mode\":\"%s\",\"has_wakeup\":%s,\"has_non_wakeup\":%s},",
                  (rep && g_api.ASensor_isWakeUpSensor(rep)) ? "true" : "false",
                  rep ? (unsigned)g_api.ASensor_getHandle(rep) : 0u,
                  g.dbtap_registered ? "true" : "false",
                  mode,
                  g.dbtap_wake ? "true" : "false",
                  g.dbtap_nonwake ? "true" : "false");
        sb_printf(&sb, "\"quiet_active\":%s,", g.quiet_active ? "true" : "false");
        sb_printf(&sb, "\"quiet_timer_armed\":%s,", g.quiet_armed ? "true" : "false");
        sb_printf(&sb, "\"pocket\":{\"found\":%s},", g.pocket_sensor ? "true" : "false");
        sb_printf(&sb, "\"touch\":{\"found\":%s,\"path\":\"%s\",\"name\":",
                  g.touch.fd >= 0 ? "true" : "false", g.touch.path);
        sb_json_str(&sb, g.touch.name);
        sb_printf(&sb, "},\"screen\":{\"node\":");
        sb_json_str(&sb, g.screen.dpms_path[0] ? g.screen.dpms_path : g.screen.bl_power_path);
        sb_printf(&sb, ",\"on\":%s,\"dpms\":", ss.on ? "true" : "false");
        sb_json_str(&sb, ss.dpms);
        sb_printf(&sb, ",\"bl_power\":%d,\"brightness\":%d},",
                  ss.bl_power, ss.brightness);
        sb_printf(&sb, "\"counts\":{\"double\":%u,\"triple\":%u,\"other\":%u,"
                       "\"executed\":%u,\"failed\":%u,\"touch\":%u,\"pocket\":%u,"
                       "\"unbound\":%u,\"busy\":%u,\"stale\":%u},",
                  g.counts.dbl, g.counts.tpl, g.counts.other,
                  g.counts.executed, g.counts.failed, g.counts.touch, g.counts.pocket,
                  g.counts.unbound, g.counts.busy, g.counts.stale);
        sb_printf(&sb, "\"last\":");
        sb_json_str(&sb, g.last);
        sb_printf(&sb, ",\"last_ago\":%lld,\"busy\":%s,\"config\":",
                  g.last_ts ? (long long)(now - g.last_ts) : -1LL,
                  (g.runner.active || g.pocket_pending || g.sim_pending) ? "true" : "false");
        cfg_to_json(&g.cfg, &sb);
        sb_printf(&sb, "}\n");
    } else if (strncmp(req, "test ", 5) == 0) {
        const char *act = req + 5;
        while (*act == ' ') act++;
        int kind = resolve_action_kind(act);
        if (kind <= ACT_NONE) {
            sb_printf(&sb, "error: 未知或无效动作 %s\n", act);
        } else if (g.runner.active || g.pocket_pending || g.sim_pending) {
            sb_printf(&sb, "error: 上一个动作还在执行\n");
        } else {
            struct screen_state ss;
            screen_read(&g.screen, &ss);
            if (!ss.on && !action_allow_off(act)) {
                char lbl[64];
                format_action_label(act, lbl, sizeof(lbl));
                sb_printf(&sb, "error: 息屏时不能%s\n", lbl);
            } else {
                snprintf(g.pending_prefix, sizeof(g.pending_prefix), "试用 %s",
                         ss.on ? "亮屏" : "息屏");
                execute_action(act, ss.on);
                sb_printf(&sb, "ok\n");
            }
        }
    } else if (strncmp(req, "sim ", 4) == 0) {
        int ev = 0, sec = 0;
        int got = sscanf(req + 4, "%d %d", &ev, &sec);
        if (got < 1 || (ev != 2 && ev != 3) || sec < 0 || sec > 60) {
            sb_printf(&sb, "error: 用法 sim 2|3 [0-60 秒]\n");
        } else {
            g.sim_pending = true;
            g.sim_event = ev;
            g.sim_deadline_ms = now_mono_ms() + (int64_t)sec * 1000LL;
            wl_acquire_ms((int64_t)sec * 1000LL + 5000LL);
            sb_printf(&sb, "ok\n");
        }
    } else {
        sb_printf(&sb, "error: 未知命令\n");
    }

    write_all_fd(cfd, resp, sb.len);
    close(cfd);
}

/* Client helper: returns 0 on response received, -1 if daemon not running/rejected. */
static int send_cmd(const char *cmd, char *resp, size_t resp_cap, size_t *out_len, bool allow_empty) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un sa;
    socklen_t slen = make_sock_addr(&sa);
    if (connect(fd, (struct sockaddr *)&sa, slen) != 0) {
        close(fd);
        return -1;
    }

    char line[MAX_CMD_LEN];
    int n = snprintf(line, sizeof(line), "%s\n", cmd);
    if (n <= 0 || (size_t)n >= sizeof(line) || write(fd, line, (size_t)n) != n) {
        close(fd);
        return -1;
    }

    size_t tot = 0;
    if (resp && resp_cap > 1) {
        while (tot + 1 < resp_cap) {
            ssize_t r = read(fd, resp + tot, resp_cap - 1 - tot);
            if (r <= 0) break;
            tot += (size_t)r;
        }
        resp[tot] = '\0';
    }
    close(fd);
    if (out_len) *out_len = tot;
    return (tot > 0 || allow_empty || !resp) ? 0 : -1;
}

/* -------------------------------------------------------------------------- */
/* Start-up wait for sensorservice                                            */
/* -------------------------------------------------------------------------- */

/* The only requests answered while the daemon is still starting: `ping` (so service.sh and the
 * Action button see a live daemon), `quit`, and `status` (a JSON that says "starting"). Returns
 * true when the daemon was asked to quit. */
static bool startup_client(int cfd) {
    char req[MAX_CMD_LEN];
    if (!client_read_request(cfd, req, sizeof(req))) {
        close(cfd);
        return false;
    }
    char resp[2560];
    struct sbuf sb;
    sb_init(&sb, resp, sizeof(resp));
    bool quit = false;
    if (strcmp(req, "ping") == 0) {
        sb_printf(&sb, "pong\n");
    } else if (strcmp(req, "quit") == 0) {
        sb_printf(&sb, "ok\n");
        quit = true;
    } else if (strcmp(req, "status") == 0) {
        status_offline_json(&sb, &g.cfg, true);
    } else {
        sb_printf(&sb, "error: 守护进程正在启动，请稍后再试\n");
    }
    write_all_fd(cfd, resp, sb.len);
    close(cfd);
    return quit;
}

/* Sleeps up to ms — but keeps answering startup_client() requests and honours SIGTERM / SIGINT
 * — so a daemon that waits for sensorservice never looks hung. Returns true when it should exit
 * now (nothing is registered yet, so there is nothing to clean up). */
static bool startup_wait(int ms) {
    int64_t end = now_mono_ms() + ms;
    for (;;) {
        int64_t left = end - now_mono_ms();
        if (left <= 0) return false;
        struct pollfd pf[2] = {
            { .fd = g.sock_fd, .events = POLLIN },
            { .fd = g.sig_fd, .events = POLLIN },
        };
        int r = poll(pf, 2, left > INT_MAX ? INT_MAX : (int)left);
        if (r < 0 && errno != EINTR) return false;
        if (r <= 0) continue;
        if (pf[1].revents & POLLIN) {
            struct signalfd_siginfo si;
            bool term = false;
            while (read(g.sig_fd, &si, sizeof(si)) == (ssize_t)sizeof(si)) {
                if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT) term = true;
            }
            if (term) {
                log_msg("收到信号，退出（启动中）");
                log_close_file();
                return true;
            }
        }
        if (pf[0].revents & POLLIN) {
            int cfd;
            while ((cfd = accept4(g.sock_fd, NULL, NULL, SOCK_CLOEXEC)) >= 0) {
                if (startup_client(cfd)) {
                    log_msg("收到退出命令（启动中）");
                    log_close_file();
                    return true;
                }
            }
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Daemon Main Loop                                                           */
/* -------------------------------------------------------------------------- */

static void set_all_cloexec(void) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return;
    int dfd = dirfd(d);
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        int fd = atoi(de->d_name);
        if (fd >= 3 && fd != dfd) {
            int fl = fcntl(fd, F_GETFD);
            if (fl >= 0) fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
        }
    }
    closedir(d);
}

static void detect_moddir(void) {
    char exe[200];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n < 1) return;
    exe[n] = '\0';
    char *s = strrchr(exe, '/');
    if (!s) return;
    *s = '\0';
    s = strrchr(exe, '/');
    if (!s || strcmp(s, "/bin") != 0) return;
    *s = '\0';
    if (strncmp(exe, MODULES_DIR "/", sizeof(MODULES_DIR)) == 0) {
        snprintf(g.moddir, sizeof(g.moddir), "%s", exe);
    }
}

static int run_daemon(void) {
    if (getuid() != 0) {
        fprintf(stderr, "需要 root\n");
        return 1;
    }
    if (load_android_api() != 0) {
        fprintf(stderr, "无法加载 libandroid.so\n");
        return 1;
    }

    prctl(PR_SET_NAME, "taptapd", 0, 0, 0);

    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
        fprintf(stderr, "控制套接字：%s\n", strerror(errno));
        return 1;
    }
    struct sockaddr_un sa;
    socklen_t slen = make_sock_addr(&sa);
    if (bind(sfd, (struct sockaddr *)&sa, slen) != 0 || listen(sfd, 8) != 0) {
        int e = errno;
        close(sfd);
        if (e == EADDRINUSE) {
            fprintf(stderr, "taptapd 已在运行\n");
            return 0;
        }
        fprintf(stderr, "控制套接字：%s\n", strerror(e));
        return 1;
    }

    g.sock_fd = sfd;
    g.start_ts = time(NULL);
    g.runner.child_pid = -1;
    g.runner.haptic_pid = -1;
    g_log.to_stderr = (isatty(STDERR_FILENO) != 0);

    detect_moddir();

    char ebuf[192];
    int cfg_lk = cfg_lock();
    if (cfg_load(&g.cfg, ebuf, sizeof(ebuf)) == 1) {
        cfg_save(&g.cfg);
    }
    cfg_unlock(cfg_lk);
    log_sync_persist(g.cfg.log_persist);
    if (ebuf[0]) log_msg("配置有误（已用默认值）：%s", ebuf);

    g_devnull_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    g.wl_fd = open(SYS_ROOT "/sys/power/wake_lock", O_WRONLY | O_CLOEXEC);
    g.wul_fd = open(SYS_ROOT "/sys/power/wake_unlock", O_WRONLY | O_CLOEXEC);
    if (g.wl_fd < 0) {
        log_msg("警告：无法使用 /sys/power/wake_lock，息屏时动作可能执行不完整");
    }

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGHUP);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    signal(SIGPIPE, SIG_IGN);
    g.sig_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);

    g.quiet_tfd = timerfd_create(CLOCK_REALTIME_ALARM, TFD_NONBLOCK | TFD_CLOEXEC);
    if (g.quiet_tfd < 0) {
        g.quiet_tfd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);
    }

    g.looper = g_api.ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);

    /* Resilient sensorservice connection (survives soft-reboot without false rc=2!) */
    for (int i = 0; i < STARTUP_TRIES && !g.mgr; i++) {
        g.mgr = g_api.ASensorManager_getInstanceForPackage("taptapd");
        if (!g.mgr && startup_wait(STARTUP_STEP_MS)) return 0;
    }
    if (!g.mgr) {
        log_msg("传感器服务暂未就绪（软重启/初始化中），等待退避重连");
        return 75;
    }

    for (int i = 0; i < STARTUP_TRIES; i++) {
        g.dbtap_wake = g_api.ASensorManager_getDefaultSensorEx(g.mgr, TYPE_XIAOMI_DBTAP, true);
        g.dbtap_nonwake = g_api.ASensorManager_getDefaultSensorEx(g.mgr, TYPE_XIAOMI_DBTAP, false);
        if (!g.dbtap_wake && !g.dbtap_nonwake) {
            ASensor const *any = g_api.ASensorManager_getDefaultSensor(g.mgr, TYPE_XIAOMI_DBTAP);
            if (any) {
                if (g_api.ASensor_isWakeUpSensor(any)) g.dbtap_wake = any;
                else g.dbtap_nonwake = any;
            }
        }
        if (g.dbtap_wake || g.dbtap_nonwake) break;
        if (startup_wait(STARTUP_STEP_MS)) return 0;
    }

    if (!g.dbtap_wake && !g.dbtap_nonwake) {
        /* Distinguish sensorservice still warming up (rc=75) vs genuinely unsupported device (rc=2) */
        ASensor const *accel = g_api.ASensorManager_getDefaultSensor(g.mgr, ASENSOR_TYPE_ACCELEROMETER);
        if (!accel) {
            log_msg("传感器服务列表尚未就绪（可能正在软重启），退避重试");
            return 75;
        }
        log_msg("错误：未找到背部轻敲传感器 xiaomi.sensor.dbtap (%d)", TYPE_XIAOMI_DBTAP);
        sync_module_prop();
        return 2;
    }

    if (!g.dbtap_wake) {
        log_msg("警告：只有非唤醒版背部轻敲传感器，息屏时不会响应");
    }

    g.dbtap_q = g_api.ASensorManager_createEventQueue(g.mgr, g.looper, IDENT_DBTAP, NULL, NULL);
    if (!g.dbtap_q) {
        log_msg("错误：无法创建传感器事件队列");
        return 75;
    }

    g.pocket_sensor = g_api.ASensorManager_getDefaultSensorEx(g.mgr, TYPE_XIAOMI_POCKET, false);
    if (!g.pocket_sensor) {
        g.pocket_sensor = g_api.ASensorManager_getDefaultSensor(g.mgr, TYPE_XIAOMI_POCKET);
    }
    if (g.pocket_sensor) {
        g.pocket_q = g_api.ASensorManager_createEventQueue(g.mgr, g.looper, IDENT_POCKET, NULL, NULL);
        if (!g.pocket_q) g.pocket_sensor = NULL;
    }

    if (touch_open(&g.touch) != 0) {
        log_msg("警告：未找到触摸屏，亮屏时不做触摸检查");
    }
    if (screen_init(&g.screen) != 0) {
        log_msg("警告：未找到屏幕 dpms 节点，改用背光 bl_power 判断亮灭屏");
    }

    g_api.ALooper_addFd(g.looper, g.sock_fd, IDENT_SOCK, ALOOPER_EVENT_INPUT, NULL, NULL);
    g_api.ALooper_addFd(g.looper, g.sig_fd, IDENT_SIGNAL, ALOOPER_EVENT_INPUT, NULL, NULL);
    if (g.quiet_tfd >= 0) {
        g_api.ALooper_addFd(g.looper, g.quiet_tfd, IDENT_QUIET, ALOOPER_EVENT_INPUT, NULL, NULL);
    }

    set_all_cloexec();

    int oom_fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
    if (oom_fd >= 0) {
        ssize_t unused = write(oom_fd, "-800", 4);
        (void)unused;
        close(oom_fd);
    }

    arm_quiet_timer();
    sync_sensor_state();

    ASensor const *rep = g.dbtap_active ? g.dbtap_active
                       : (g.dbtap_wake ? g.dbtap_wake : g.dbtap_nonwake);
    log_msg("启动 v%s：传感器 %s 0x%08x（%s），口袋%s，触摸屏 %s %s，屏幕 %s；%s",
            TAPTAP_VERSION,
            rep ? g_api.ASensor_getName(rep) : "-",
            rep ? (unsigned)g_api.ASensor_getHandle(rep) : 0u,
            (rep && g_api.ASensor_isWakeUpSensor(rep)) ? "唤醒版" : "非唤醒版",
            g.pocket_sensor ? "可用" : "不可用",
            g.touch.fd >= 0 ? g.touch.path : "-",
            g.touch.fd >= 0 ? g.touch.name : "-",
            g.screen.dpms_path[0] ? g.screen.dpms_path : g.screen.bl_power_path,
            g.dbtap_registered ? "已注册" : (g.quiet_active ? "夜间休眠" : "未注册"));

    /* Main event loop — sleeps indefinitely (-1) when idle */
    for (;;) {
        int64_t now = now_mono_ms();
        int64_t next_dl = -1;
        if (g.runner.active && g.runner.child_pid > 0) {
            next_dl = g.runner.step_deadline_ms;
        }
        if (g.runner.haptic_pid > 0) {
            if (next_dl < 0 || g.runner.haptic_deadline_ms < next_dl)
                next_dl = g.runner.haptic_deadline_ms;
        }
        if (g.pocket_pending) {
            if (next_dl < 0 || g.pocket_deadline_ms < next_dl)
                next_dl = g.pocket_deadline_ms;
        }
        if (g.sim_pending) {
            if (next_dl < 0 || g.sim_deadline_ms < next_dl)
                next_dl = g.sim_deadline_ms;
        }

        int timeout_ms = -1;
        if (next_dl >= 0) {
            int64_t diff = next_dl - now;
            timeout_ms = (diff <= 0) ? 0 : (diff > INT_MAX ? INT_MAX : (int)diff);
        }

        wl_release_if_idle();

        int out_fd = -1, out_events = 0;
        void *out_data = NULL;
        int ident = g_api.ALooper_pollOnce(timeout_ms, &out_fd, &out_events, &out_data);
        now = now_mono_ms();

        if (ident == ALOOPER_POLL_ERROR) {
            log_msg("错误：ALooper_pollOnce 失败");
            daemon_cleanup();
            return 1;
        }

        if (ident == IDENT_DBTAP) {
            if (out_events & (ALOOPER_EVENT_ERROR | ALOOPER_EVENT_HANGUP)) {
                log_msg("传感器服务连接断开（软重启/系统服务重启），重新连接守护进程");
                daemon_cleanup();
                return 75;
            }
            wl_acquire_ms(3000);
            ASensorEvent evs[8];
            ssize_t cnt;
            while ((cnt = g_api.ASensorEventQueue_getEvents(g.dbtap_q, evs, 8)) > 0) {
                for (ssize_t i = 0; i < cnt; i++) {
                    if (evs[i].type != TYPE_XIAOMI_DBTAP) continue;
                    /* An event without a timestamp has no known age and is never filtered; a
                     * slightly negative age (hub clock jitter) counts as 0. */
                    int64_t age_ms = AGE_UNKNOWN;
                    if (evs[i].timestamp > 0) {
                        age_ms = (now_boot_ns() - (int64_t)evs[i].timestamp) / 1000000LL;
                        if (age_ms < 0) age_ms = 0;
                    }
                    if (age_ms > STALE_EVENT_MS && g.dbtap_active &&
                        !g_api.ASensor_isWakeUpSensor(g.dbtap_active)) {
                        char pfx[96];
                        snprintf(pfx, sizeof(pfx), "过期的敲击事件（%lldms 前产生）", (long long)age_ms);
                        g.counts.stale++;
                        record_event(pfx, "忽略");
                        continue;
                    }
                    handle_tap((int)evs[i].data[0], false, age_ms);
                }
            }
        } else if (ident == IDENT_POCKET) {
            if (out_events & (ALOOPER_EVENT_ERROR | ALOOPER_EVENT_HANGUP)) {
                log_msg("传感器服务连接断开（软重启/系统服务重启），重新连接守护进程");
                daemon_cleanup();
                return 75;
            }
            ASensorEvent evs[8];
            ssize_t cnt;
            while ((cnt = g_api.ASensorEventQueue_getEvents(g.pocket_q, evs, 8)) > 0) {
                for (ssize_t i = 0; i < cnt; i++) {
                    if (evs[i].type != TYPE_XIAOMI_POCKET || !g.pocket_pending) continue;
                    float val = evs[i].data[0];
                    g_api.ASensorEventQueue_disableSensor(g.pocket_q, g.pocket_sensor);
                    g.pocket_pending = false;
                    int64_t dur = now_mono_ms() - g.pocket_start_ms;
                    size_t plen = strlen(g.pending_prefix);
                    snprintf(g.pending_prefix + plen, sizeof(g.pending_prefix) - plen,
                             " 口袋 %.1f/%lldms", (double)val, (long long)dur);
                    if (val >= 0.0f && val < POCKET_OCCLUDED_THRESH) {
                        g.counts.pocket++;
                        record_event(g.pending_prefix, "拦截：在口袋里或扣着");
                    } else {
                        execute_action(g.pocket_action, false);
                    }
                }
            }
        } else if (ident == IDENT_SOCK) {
            for (;;) {
                int cfd = accept4(g.sock_fd, NULL, NULL, SOCK_CLOEXEC);
                if (cfd < 0) break;
                handle_client(cfd);
            }
        } else if (ident == IDENT_SIGNAL) {
            struct signalfd_siginfo si;
            bool should_quit = false;
            bool should_reload = false;
            while (read(g.sig_fd, &si, sizeof(si)) == (ssize_t)sizeof(si)) {
                if (si.ssi_signo == SIGCHLD) {
                    continue;
                } else if (si.ssi_signo == SIGHUP) {
                    should_reload = true;
                } else {
                    should_quit = true;
                }
            }
            if (should_quit) {
                log_msg("收到信号，退出");
                daemon_cleanup();
                return 0;
            }
            if (should_reload) {
                char re[192];
                cfg_load(&g.cfg, re, sizeof(re));
                log_sync_persist(g.cfg.log_persist);
                arm_quiet_timer();
                sync_sensor_state();
            }
            if (action_reap(&g.runner)) {
                on_action_finished();
            }
        } else if (ident == IDENT_QUIET) {
            uint64_t exp = 0;
            ssize_t r = read(g.quiet_tfd, &exp, sizeof(exp));
            (void)r;
            wl_acquire_ms(3000); /* the sensor change below talks to sensorservice */
            bool was_quiet = g.quiet_active;
            arm_quiet_timer();
            if (was_quiet != g.quiet_active) {
                sync_sensor_state();
                log_msg("夜间休眠切换：%s", g.quiet_active ? "进入休眠（传感器已卸载）" : "恢复监听");
            }
        }

        /* Process deadlines */
        if (g.runner.active && g.runner.child_pid > 0 && now >= g.runner.step_deadline_ms) {
            action_timeout(&g.runner);
            on_action_finished();
        }
        if (g.runner.haptic_pid > 0 && now >= g.runner.haptic_deadline_ms) {
            kill(-g.runner.haptic_pid, SIGKILL);
            int st = 0;
            waitpid(g.runner.haptic_pid, &st, WNOHANG);
            /* Always clear haptic_pid to prevent infinite 4s wakeup loop */
            g.runner.haptic_pid = -1;
        }
        if (g.pocket_pending && now >= g.pocket_deadline_ms) {
            g_api.ASensorEventQueue_disableSensor(g.pocket_q, g.pocket_sensor);
            g.pocket_pending = false;
            int64_t dur = now_mono_ms() - g.pocket_start_ms;
            size_t plen = strlen(g.pending_prefix);
            snprintf(g.pending_prefix + plen, sizeof(g.pending_prefix) - plen,
                     " 口袋传感器 %lldms 无数据", (long long)dur);
            execute_action(g.pocket_action, false);
        }
        if (g.sim_pending && now >= g.sim_deadline_ms) {
            g.sim_pending = false;
            handle_tap(g.sim_event, true, AGE_UNKNOWN);
        }
    }
}

/* -------------------------------------------------------------------------- */
/* CLI Subcommands (Zero libandroid.so loading except `probe`!)               */
/* -------------------------------------------------------------------------- */

static int run_probe(void) {
    if (load_android_api() != 0) {
        printf("错误：无法加载 libandroid.so\n");
        return 1;
    }
    ASensorManager *mgr = g_api.ASensorManager_getInstanceForPackage("taptapd");
    ASensor const *wake = NULL, *nonwake = NULL, *pocket = NULL, *accel = NULL;
    if (mgr) {
        wake = g_api.ASensorManager_getDefaultSensorEx(mgr, TYPE_XIAOMI_DBTAP, true);
        nonwake = g_api.ASensorManager_getDefaultSensorEx(mgr, TYPE_XIAOMI_DBTAP, false);
        pocket = g_api.ASensorManager_getDefaultSensor(mgr, TYPE_XIAOMI_POCKET);
        accel = g_api.ASensorManager_getDefaultSensor(mgr, ASENSOR_TYPE_ACCELEROMETER);
    }

    if (wake && nonwake) printf("背部轻敲传感器：唤醒版 + 非唤醒版双全 ✓\n");
    else if (wake)       printf("背部轻敲传感器：唤醒版 ✓\n");
    else if (nonwake)    printf("背部轻敲传感器：只有非唤醒版（息屏不可用）\n");
    else                 printf("背部轻敲传感器：未找到 ✗\n");

    if (wake)    printf("  %s 0x%08x (Wakeup)\n", g_api.ASensor_getName(wake), (unsigned)g_api.ASensor_getHandle(wake));
    if (nonwake) printf("  %s 0x%08x (Non-wakeup)\n", g_api.ASensor_getName(nonwake), (unsigned)g_api.ASensor_getHandle(nonwake));

    printf("口袋传感器：%s\n", pocket ? g_api.ASensor_getName(pocket) : "未找到（息屏不做口袋检查）");

    struct touch_dev td;
    if (touch_open(&td) == 0) {
        printf("触摸屏：%s %s（%d 点，X:%d..%d Y:%d..%d，clock=%s）\n",
               td.path, td.name, td.slots, td.x_min, td.x_max, td.y_min, td.y_max,
               td.use_boottime ? "BOOTTIME" : "REALTIME");
        touch_close(&td);
    } else {
        printf("触摸屏：未找到（亮屏不做触摸检查）\n");
    }

    struct screen_nodes sn;
    struct screen_state ss;
    screen_init(&sn);
    screen_read(&sn, &ss);
    printf("屏幕：%s（当前 %s，dpms=%s bl=%d br=%d）\n",
           sn.dpms_path[0] ? sn.dpms_path : (sn.bl_power_path[0] ? sn.bl_power_path : "未找到"),
           ss.on ? "亮" : "灭", ss.dpms[0] ? ss.dpms : "-", ss.bl_power, ss.brightness);

    if (wake || nonwake) return 0;
    return accel ? 2 : 75;
}

static void cli_dump_disk_log(int max_lines) {
    char *buf = malloc(LOG_FILE_MAX * 2 + 1);
    if (!buf) return;
    size_t tot = 0;
    const char *paths[2] = { LOG_OLD_PATH, LOG_PATH };
    for (int p = 0; p < 2; p++) {
        int fd = open(paths[p], O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        while (tot < LOG_FILE_MAX * 2) {
            ssize_t n = read(fd, buf + tot, LOG_FILE_MAX * 2 - tot);
            if (n <= 0) break;
            tot += (size_t)n;
        }
        close(fd);
    }
    if (tot > 0) {
        size_t start = 0;
        int lines = 0;
        for (size_t i = tot; i > 0; i--) {
            if (buf[i - 1] == '\n' && i < tot) {
                lines++;
                if (lines >= max_lines) {
                    start = i;
                    break;
                }
            }
        }
        fwrite(buf + start, 1, tot - start, stdout);
    }
    free(buf);
}

static void print_help(void) {
    printf(
        "taptapd %s — 背部轻敲（Xiaomi 13 / HyperOS 3 · 零重启热启停）\n"
        "  daemon               运行守护进程（service.sh 启动）\n"
        "  status               状态（JSON）\n"
        "  get                  当前配置（JSON）\n"
        "  set KEY=VALUE ...    修改配置并立即生效\n"
        "  toggle               暂停 / 恢复\n"
        "  test <动作>          立即执行一个动作（支持内置动作与 app:包名/类名[@用户]）\n"
        "  sim 2|3 [秒]         若干秒后模拟一次双击 / 三击（可先锁屏）\n"
        "  log [行数]           查看内存环形日志（默认 100 行，零闪存写入）\n"
        "  log-clear            清空内存日志与历史磁盘日志\n"
        "  reload | quit | ping 重新加载配置 | 退出守护进程 | 存活检测\n"
        "  probe                检测传感器、触摸屏与屏幕节点\n"
        "  version              显示版本\n"
        "内置动作：none ocr wechat_scan wechat_pay alipay_scan alipay_pay play_pause\n"
        "应用动作：app:<package>[/<activity>][@<userId>]\n"
        "配置项：ENABLED ON_DOUBLE ON_TRIPLE OFF_DOUBLE OFF_TRIPLE OFF_UNLOCK\n"
        "        HAPTIC HAPTIC_EFFECT TOUCH_CHECK TOUCH_DEBOUNCE_MS\n"
        "        POCKET_CHECK POCKET_TIMEOUT_MS QUIET_HOURS LOG LOG_PERSIST\n",
        TAPTAP_VERSION);
}

static int cli_simple_cmd(const char *cmd) {
    char resp[MAX_STATUS_RESP];
    if (send_cmd(cmd, resp, sizeof(resp), NULL, false) != 0) {
        puts("taptapd 未运行");
        return 1;
    }
    fputs(resp, stdout);
    return (strncmp(resp, "error", 5) == 0) ? 2 : 0;
}

int main(int argc, char **argv) {
    const char *sub = (argc >= 2) ? argv[1] : "";

    if (strcmp(sub, "daemon") == 0) {
        return run_daemon();
    }
    if (strcmp(sub, "version") == 0) {
        printf("taptapd %s\n", TAPTAP_VERSION);
        return 0;
    }
    if (strcmp(sub, "probe") == 0) {
        return run_probe();
    }
    if (strcmp(sub, "status") == 0) {
        char resp[MAX_STATUS_RESP];
        if (send_cmd("status", resp, sizeof(resp), NULL, false) == 0) {
            fputs(resp, stdout);
            return 0;
        }
        struct config c;
        cfg_load(&c, NULL, 0);
        char out[2048];
        struct sbuf sb;
        sb_init(&sb, out, sizeof(out));
        status_offline_json(&sb, &c, false);
        fputs(out, stdout);
        return 1;
    }
    if (strcmp(sub, "get") == 0) {
        struct config c;
        char ebuf[192];
        cfg_load(&c, ebuf, sizeof(ebuf));
        char out[2048];
        struct sbuf sb;
        sb_init(&sb, out, sizeof(out));
        cfg_to_json(&c, &sb);
        puts(out);
        if (ebuf[0]) fprintf(stderr, "%s\n", ebuf);
        return 0;
    }
    if (strcmp(sub, "set") == 0 || strcmp(sub, "toggle") == 0) {
        struct config c;
        int lk = cfg_lock(); /* until this process exits: load, change and save as one step */
        cfg_load(&c, NULL, 0);
        if (strcmp(sub, "toggle") == 0) {
            c.enabled = !c.enabled;
        } else {
            if (argc < 3) {
                fprintf(stderr, "用法：set KEY=VALUE ...\n");
                return 2;
            }
            for (int i = 2; i < argc; i++) {
                char ebuf[192];
                if (cfg_apply_kv(&c, argv[i], ebuf, sizeof(ebuf)) != 0) {
                    printf("error: %s\n", ebuf);
                    return 2;
                }
            }
        }
        if (cfg_save(&c) != 0) {
            printf("error: 无法写入 %s：%s\n", CONFIG_PATH, strerror(errno));
            return 1;
        }
        cfg_unlock(lk);
        char resp[128];
        int rel = send_cmd("reload", resp, sizeof(resp), NULL, false);
        if (strcmp(sub, "toggle") == 0) {
            puts(c.enabled ? "▶ 已恢复" : "⏸ 已暂停");
            for (int i = 0; i < 4; i++) {
                char lbl[64];
                format_action_label(c.slots[i], lbl, sizeof(lbl));
                printf("  %s：%s\n", SLOT_LABELS[i], lbl);
            }
            if (rel != 0) puts("（守护进程未运行，点击「执行」可热启动）");
            return 0;
        }
        printf(rel == 0 ? "ok\n" : "ok（守护进程未运行，热启动后生效）\n");
        return 0;
    }
    if (strcmp(sub, "test") == 0 && argc == 3) {
        char cmd[MAX_CMD_LEN];
        snprintf(cmd, sizeof(cmd), "test %s", argv[2]);
        return cli_simple_cmd(cmd);
    }
    if (strcmp(sub, "sim") == 0 && argc >= 3) {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "sim %s %s", argv[2], argc >= 4 ? argv[3] : "0");
        return cli_simple_cmd(cmd);
    }
    if (strcmp(sub, "reload") == 0 || strcmp(sub, "quit") == 0 || strcmp(sub, "ping") == 0) {
        return cli_simple_cmd(sub);
    }
    if (strcmp(sub, "log") == 0) {
        int lines = 100;
        if (argc >= 3) {
            int n = atoi(argv[2]);
            if (n > 0) lines = n;
        }
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "log %d", lines);
        char *rbuf = malloc(LOG_RING_SIZE + 1);
        size_t got = 0;
        int rc = rbuf ? send_cmd(cmd, rbuf, LOG_RING_SIZE + 1, &got, true) : -1;
        if (rc == 0) {
            if (got > 0) fwrite(rbuf, 1, got, stdout);
            free(rbuf);
            return 0;
        }
        free(rbuf);
        /* Daemon not running: fall back to persisted log file if present */
        cli_dump_disk_log(lines);
        return 0;
    }
    if (strcmp(sub, "log-clear") == 0) {
        char resp[64];
        send_cmd("log-clear", resp, sizeof(resp), NULL, false);
        if (truncate(LOG_PATH, 0) != 0 && errno != ENOENT) puts("（无法清空磁盘日志）");
        unlink(LOG_OLD_PATH);
        puts("ok");
        return 0;
    }

    print_help();
    return (strcmp(sub, "help") == 0 || strcmp(sub, "-h") == 0 || strcmp(sub, "--help") == 0) ? 0 : 2;
}
