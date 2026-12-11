// Config file, action table and small string helpers. No Android dependency (host-tested).
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "taptap.h"

const struct action_info ACTIONS[ACT_COUNT] = {
    [ACT_NONE]        = {"none",        "无",           true,  false},
    [ACT_OCR]         = {"ocr",         "识别屏幕文字", false, false},
    [ACT_WECHAT_SCAN] = {"wechat_scan", "微信扫一扫",   true,  true},
    [ACT_WECHAT_PAY]  = {"wechat_pay",  "微信付款码",   true,  true},
    [ACT_ALIPAY_SCAN] = {"alipay_scan", "支付宝扫一扫", true,  true},
    [ACT_ALIPAY_PAY]  = {"alipay_pay",  "支付宝付款码", true,  true},
    [ACT_PLAY_PAUSE]  = {"play_pause",  "播放/暂停",    true,  false},
};

const char *const SLOT_KEYS[SLOT_COUNT] = {"ON_DOUBLE", "ON_TRIPLE", "OFF_DOUBLE", "OFF_TRIPLE"};
const char *const SLOT_LABELS[SLOT_COUNT] = {"亮屏双击", "亮屏三击", "息屏双击", "息屏三击"};

int action_parse(const char *s) {
    for (int i = 0; i < ACT_COUNT; i++)
        if (!strcmp(s, ACTIONS[i].id)) return i;
    return -1;
}

// ---- string buffer -------------------------------------------------------------------------

void sb_init(struct sb *b, char *buf, size_t cap) {
    b->p = buf;
    b->len = 0;
    b->cap = cap;
    b->overflow = false;
    if (cap) buf[0] = 0;
}

void sb_printf(struct sb *b, const char *fmt, ...) {
    if (b->len + 1 >= b->cap) {
        b->overflow = true;
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= b->cap - b->len) {
        b->overflow = true;
        b->len = b->cap - 1;
    } else {
        b->len += (size_t)n;
    }
}

void sb_json_str(struct sb *b, const char *s) {
    sb_printf(b, "\"");
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') sb_printf(b, "\\%c", *p);
        else if (*p == '\n') sb_printf(b, "\\n");
        else if (*p < 0x20) sb_printf(b, "\\u%04x", *p);
        else sb_printf(b, "%c", *p);
    }
    sb_printf(b, "\"");
}

// ---- config --------------------------------------------------------------------------------

void config_default(struct config *c) {
    c->enabled = true;
    c->bind[SLOT_ON_DOUBLE] = ACT_OCR;
    c->bind[SLOT_ON_TRIPLE] = ACT_WECHAT_SCAN;
    c->bind[SLOT_OFF_DOUBLE] = ACT_ALIPAY_PAY;
    c->bind[SLOT_OFF_TRIPLE] = ACT_PLAY_PAUSE;
    c->haptic = true;
    c->haptic_effect = 0;  // EFFECT_CLICK, picked on the device
    c->touch_check = true;
    c->touch_debounce_ms = 1000;  // HyperOS: BackTapTouchHelper TOUCH_EVENT_DEBOUNCE
    c->pocket_check = true;
    c->pocket_timeout_ms = 400;
    c->log_events = true;
}

bool config_any_binding(const struct config *c) {
    for (int i = 0; i < SLOT_COUNT; i++)
        if (c->bind[i] != ACT_NONE) return true;
    return false;
}

static int parse_bool(const char *v, bool *out) {
    if (!strcmp(v, "1") || !strcmp(v, "true") || !strcmp(v, "on")) return *out = true, 0;
    if (!strcmp(v, "0") || !strcmp(v, "false") || !strcmp(v, "off")) return *out = false, 0;
    return -1;
}

static int parse_int(const char *v, int lo, int hi, int *out) {
    if (!*v) return -1;
    char *end;
    errno = 0;
    long n = strtol(v, &end, 10);
    if (errno || *end || n < lo || n > hi) return -1;
    *out = (int)n;
    return 0;
}

static char *trim(char *s);

int config_set(struct config *c, const char *kv, char *err, size_t errlen) {
    char line[128];
    if (strlen(kv) >= sizeof line) {
        snprintf(err, errlen, "太长：%.40s…", kv);
        return -1;
    }
    snprintf(line, sizeof line, "%s", kv);
    char *eq = strchr(line, '=');
    if (!eq) {
        snprintf(err, errlen, "不是 KEY=VALUE：%s", kv);
        return -1;
    }
    *eq = 0;
    const char *key = trim(line), *v = trim(eq + 1);
    if (!*key) {
        snprintf(err, errlen, "不是 KEY=VALUE：%s", kv);
        return -1;
    }

    for (int s = 0; s < SLOT_COUNT; s++) {
        if (strcmp(key, SLOT_KEYS[s])) continue;
        int a = action_parse(v);
        if (a < 0) {
            snprintf(err, errlen, "%s：未知动作 %s", key, v);
            return -1;
        }
        if ((s == SLOT_OFF_DOUBLE || s == SLOT_OFF_TRIPLE) && !ACTIONS[a].off_ok) {
            snprintf(err, errlen, "%s：%s 不能在息屏时使用", key, ACTIONS[a].label);
            return -1;
        }
        c->bind[s] = a;
        return 0;
    }

    int r = -1;
    if (!strcmp(key, "ENABLED")) r = parse_bool(v, &c->enabled);
    else if (!strcmp(key, "HAPTIC")) r = parse_bool(v, &c->haptic);
    else if (!strcmp(key, "HAPTIC_EFFECT")) r = parse_int(v, 0, 31, &c->haptic_effect);
    else if (!strcmp(key, "TOUCH_CHECK")) r = parse_bool(v, &c->touch_check);
    else if (!strcmp(key, "TOUCH_DEBOUNCE_MS")) r = parse_int(v, 0, 5000, &c->touch_debounce_ms);
    else if (!strcmp(key, "POCKET_CHECK")) r = parse_bool(v, &c->pocket_check);
    else if (!strcmp(key, "POCKET_TIMEOUT_MS")) r = parse_int(v, 50, 2000, &c->pocket_timeout_ms);
    else if (!strcmp(key, "LOG")) r = parse_bool(v, &c->log_events);
    else {
        snprintf(err, errlen, "未知配置项 %s", key);
        return -1;
    }
    if (r) snprintf(err, errlen, "%s：无效的值 %s", key, v);
    return r;
}

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

int config_load(struct config *c, char *err, size_t errlen) {
    config_default(c);
    if (err && errlen) err[0] = 0;
    FILE *f = fopen(CONF_PATH, "re");
    if (!f) return 1;
    char line[256], e[160];
    while (fgets(line, sizeof line, f)) {
        char *s = trim(line);
        if (!*s || *s == '#') continue;
        if (config_set(c, s, e, sizeof e) && err && !err[0]) snprintf(err, errlen, "%s", e);
    }
    fclose(f);
    return 0;
}

int config_save(const struct config *c) {
    char buf[2048];
    struct sb b;
    sb_init(&b, buf, sizeof buf);
    sb_printf(&b,
              "# taptap 背部轻敲 配置。WebUI 会改写此文件；手改后执行 taptapd reload。\n"
              "# 动作：");
    for (int i = 0; i < ACT_COUNT; i++)
        sb_printf(&b, "%s%s(%s)", i ? " " : "", ACTIONS[i].id, ACTIONS[i].label);
    sb_printf(&b, "\n# 息屏不可用：ocr\n");
    sb_printf(&b, "ENABLED=%d\n", c->enabled);
    for (int s = 0; s < SLOT_COUNT; s++) sb_printf(&b, "%s=%s\n", SLOT_KEYS[s], ACTIONS[c->bind[s]].id);
    sb_printf(&b,
              "# 识别成功轻震；HAPTIC_EFFECT 为预置振感编号（0 轻点 1 双击 2 滴答 5 重击）\n"
              "HAPTIC=%d\nHAPTIC_EFFECT=%d\n"
              "# 亮屏：屏幕上有手指或手指抬起不足 TOUCH_DEBOUNCE_MS 毫秒时忽略敲击\n"
              "TOUCH_CHECK=%d\nTOUCH_DEBOUNCE_MS=%d\n"
              "# 息屏：先读一次口袋传感器，在口袋里/扣在桌上时忽略敲击\n"
              "POCKET_CHECK=%d\nPOCKET_TIMEOUT_MS=%d\n"
              "# 每次敲击记一行日志（上限 2×128 KiB）\n"
              "LOG=%d\n",
              c->haptic, c->haptic_effect, c->touch_check, c->touch_debounce_ms, c->pocket_check,
              c->pocket_timeout_ms, c->log_events);
    if (b.overflow) return -1;

    mkdir(DATA_DIR, 0700);
    const char *tmp = CONF_PATH ".tmp";
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    ssize_t w = write(fd, buf, b.len);
    int ok = w == (ssize_t)b.len && fsync(fd) == 0;
    close(fd);
    if (!ok || rename(tmp, CONF_PATH)) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

void config_json(const struct config *c, struct sb *b) {
    sb_printf(b, "{\"ENABLED\":%d", c->enabled);
    for (int s = 0; s < SLOT_COUNT; s++) sb_printf(b, ",\"%s\":\"%s\"", SLOT_KEYS[s], ACTIONS[c->bind[s]].id);
    sb_printf(b,
              ",\"HAPTIC\":%d,\"HAPTIC_EFFECT\":%d,\"TOUCH_CHECK\":%d,\"TOUCH_DEBOUNCE_MS\":%d,"
              "\"POCKET_CHECK\":%d,\"POCKET_TIMEOUT_MS\":%d,\"LOG\":%d}",
              c->haptic, c->haptic_effect, c->touch_check, c->touch_debounce_ms, c->pocket_check,
              c->pocket_timeout_ms, c->log_events);
}

// ---- time ----------------------------------------------------------------------------------

int64_t boot_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}
