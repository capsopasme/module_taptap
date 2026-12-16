// Host tests of the pieces of taptapd that need no phone. The daemon source is included, so
// static functions are tested as they are. Built and run by scripts/test-host.sh with
// ASan / UBSan.
#define main taptapd_main
#include "../src/taptapd.c"
#undef main

#include <assert.h>

static int fails;

static void check(bool cond, const char *what) {
    printf("  %s %s\n", cond ? "ok  " : "FAIL", what);
    if (!cond) fails++;
}

// --- configuration -------------------------------------------------------------------------

static void test_config(void) {
    printf("config\n");
    struct config c;
    char err[192];
    cfg_defaults(&c);
    check(!strcmp(c.slots[0], "ocr") && !strcmp(c.slots[1], "wechat_scan") && !strcmp(c.slots[2], "alipay_pay") &&
              !strcmp(c.slots[3], "play_pause"),
          "default bindings");
    check(c.haptic && c.haptic_effect == 0 && c.touch_debounce_ms == 1000 && c.pocket_timeout_ms == 400 && c.log &&
              !c.log_persist && !c.quiet.enabled,
          "default options");

    check(cfg_apply_kv(&c, "ON_DOUBLE=wechat_pay", err, sizeof err) == 0 && !strcmp(c.slots[0], "wechat_pay"), "set a slot");
    check(cfg_apply_kv(&c, "  OFF_DOUBLE =  none ", err, sizeof err) == 0 && !strcmp(c.slots[2], "none"), "spaces around key and value");
    check(cfg_apply_kv(&c, "OFF_DOUBLE=ocr", err, sizeof err) != 0 && strstr(err, "息屏"), "ocr refused with the screen off");
    check(cfg_apply_kv(&c, "ON_DOUBLE=nonsense", err, sizeof err) != 0, "unknown action refused");
    check(cfg_apply_kv(&c, "HAPTIC_EFFECT=32", err, sizeof err) != 0 && cfg_apply_kv(&c, "HAPTIC_EFFECT=31", err, sizeof err) == 0,
          "HAPTIC_EFFECT range 0..31");
    check(cfg_apply_kv(&c, "TOUCH_DEBOUNCE_MS=5001", err, sizeof err) != 0 && cfg_apply_kv(&c, "TOUCH_DEBOUNCE_MS=0", err, sizeof err) == 0,
          "TOUCH_DEBOUNCE_MS range 0..5000");
    check(cfg_apply_kv(&c, "POCKET_TIMEOUT_MS=49", err, sizeof err) != 0 && cfg_apply_kv(&c, "POCKET_TIMEOUT_MS=2000", err, sizeof err) == 0,
          "POCKET_TIMEOUT_MS range 50..2000");
    check(cfg_apply_kv(&c, "ENABLED=maybe", err, sizeof err) != 0 && cfg_apply_kv(&c, "ENABLED=off", err, sizeof err) == 0 && !c.enabled,
          "booleans");
    check(cfg_apply_kv(&c, "NOPE=1", err, sizeof err) != 0 && cfg_apply_kv(&c, "no equals sign", err, sizeof err) != 0, "unknown key / no '='");

    // save and load back
    cfg_defaults(&c);
    cfg_apply_kv(&c, "ON_TRIPLE=app:com.tencent.mm/.ui.LauncherUI@999", err, sizeof err);
    cfg_apply_kv(&c, "OFF_UNLOCK=unlock_first", err, sizeof err);
    cfg_apply_kv(&c, "QUIET_HOURS=23:30-07:00", err, sizeof err);
    cfg_apply_kv(&c, "LOG_PERSIST=1", err, sizeof err);
    check(cfg_save(&c) == 0, "save");
    struct config d;
    check(cfg_load(&d, err, sizeof err) == 0 && !err[0], "load back without errors");
    check(!strcmp(d.slots[1], "app:com.tencent.mm/.ui.LauncherUI@999") && d.off_unlock == UNLOCK_FIRST && d.quiet.enabled &&
              !strcmp(d.quiet.raw, "23:30-07:00") && d.log_persist,
          "values survive a round trip");
    struct stat st;
    check(stat(CONFIG_PATH, &st) == 0 && (st.st_mode & 0777) == 0600, "config file is 0600");
    time_t m1 = st.st_mtime;
    sleep(1);
    check(cfg_save(&c) == 0 && stat(CONFIG_PATH, &st) == 0 && st.st_mtime == m1, "saving an unchanged config does not write the file");
    check(access(CONFIG_TMP_PATH, F_OK) != 0, "no temp file left behind");

    // a file written by the first v1 draft: only the keys it knew, comments, a bad line
    FILE *f = fopen(CONFIG_PATH, "w");
    fputs("# old\nENABLED=1\nON_DOUBLE=ocr\nON_TRIPLE=wechat_scan\nOFF_DOUBLE=alipay_pay\nOFF_TRIPLE=play_pause\n"
          "HAPTIC=1\nHAPTIC_EFFECT=0\nTOUCH_CHECK=1\nTOUCH_DEBOUNCE_MS=1000\nPOCKET_CHECK=1\nPOCKET_TIMEOUT_MS=400\nLOG=1\n"
          "BOGUS=1\nOFF_TRIPLE=ocr\n",
          f);
    fclose(f);
    check(cfg_load(&d, err, sizeof err) == 0 && strstr(err, "BOGUS") && !strcmp(d.slots[3], "play_pause") && !d.log_persist,
          "v1 file loads; first bad line reported, bad lines skipped");
    unlink(CONFIG_PATH);
    check(cfg_load(&d, err, sizeof err) == 1, "missing file -> defaults, rc 1");

    char buf[2048];
    struct sbuf sb;
    sb_init(&sb, buf, sizeof buf);
    cfg_to_json(&d, &sb);
    check(!sb.overflow && strstr(buf, "\"ON_DOUBLE\":\"ocr\"") && strstr(buf, "\"QUIET_HOURS\":\"none\""), "config JSON");
    sb_init(&sb, buf, sizeof buf);
    sb_json_str(&sb, "a\"b\\c\n\t\x01");
    check(!strcmp(buf, "\"a\\\"b\\\\c\\n\\t\\u0001\""), "JSON string escaping");
    char tiny[8];
    sb_init(&sb, tiny, sizeof tiny);
    sb_printf(&sb, "0123456789");
    check(sb.overflow && strlen(tiny) == 7, "string builder stops at its capacity");
}

// --- app actions ---------------------------------------------------------------------------

static void test_app_spec(void) {
    printf("app specs\n");
    struct parsed_app pa;
    check(parse_app_spec("app:com.tencent.mm", &pa) && !pa.component[0] && !strcmp(pa.pkg, "com.tencent.mm") && pa.user_id == -1 &&
              !strcmp(pa.user, "current"),
          "package only");
    check(parse_app_spec("app:com.tencent.mm/.ui.LauncherUI@999", &pa) && !strcmp(pa.component, "com.tencent.mm/.ui.LauncherUI") &&
              pa.user_id == 999 && !strcmp(pa.user, "999"),
          "component and user 999");
    check(parse_app_spec("app:a.b/c.D$Inner@0", &pa) && pa.user_id == 0, "inner class, user 0");

    const char *bad[] = {"", "app:", "app:a", "app:com", "app:com.a.b;reboot", "app:com.a.b -n x", "app:com.a.b\n", "app:com.a.b/../c",
                         "app:com.a.b@99999", "app:com.a.b@-1", "app:com.a.b@", "app:com.a.b@1@2", "app:.com.a", "app:com.a.", "app:com..a",
                         "app:1com.a", "app:com.a.b/", "app:com.a.b/x/y", "app:com.a.b/$(id)", "app:com.a.b/`id`", "app:com.a.b/-x",
                         "app:com.a.b/x..y", "app:com.a.b/x.", "app:com.a b", "tcom.a.b", NULL};
    bool all = true;
    for (int i = 0; bad[i]; i++) {
        if (parse_app_spec(bad[i], NULL)) {
            printf("       accepted: %s\n", bad[i]);
            all = false;
        }
    }
    check(all, "malformed and injection-like specs rejected");

    char longspec[600];
    char pkg[128], cls[161];
    memset(pkg, 'a', 127);
    pkg[3] = '.';
    pkg[127] = 0;
    memset(cls, 'B', 160);
    cls[160] = 0;
    snprintf(longspec, sizeof longspec, "app:%s/%s", pkg, cls);
    check(parse_app_spec(longspec, &pa) && strlen(pa.component) == 127 + 1 + 160, "longest legal spec is not truncated");
    snprintf(longspec, sizeof longspec, "app:%s/%sB", pkg, cls);
    check(!parse_app_spec(longspec, NULL), "one character more is refused");
    memset(longspec, 'a', sizeof longspec);
    longspec[sizeof longspec - 1] = 0;
    memcpy(longspec, "app:", 4);
    check(!parse_app_spec(longspec, NULL), "600 characters refused");

    check(resolve_action_kind("ocr") == ACT_OCR && resolve_action_kind("none") == ACT_NONE &&
              resolve_action_kind("app:com.a.b") == ACT_CUSTOM_APP && resolve_action_kind("x") == -1 && resolve_action_kind("") == -1,
          "resolve_action_kind");
    check(!action_allow_off("ocr") && action_allow_off("alipay_pay") && action_allow_off("app:com.a.b") && action_allow_off("none"),
          "ocr is the only action refused with the screen off");
    char lbl[64];
    format_action_label("app:com.tencent.mm/.ui.LauncherUI@999", lbl, sizeof lbl);
    check(!strcmp(lbl, "应用(mm·双开)"), "label of a dual app");
    format_action_label("alipay_pay", lbl, sizeof lbl);
    check(!strcmp(lbl, "支付宝付款码"), "label of a built-in action");
}

static const char *join_steps(const struct action_runner *ar, char *out, size_t cap) {
    out[0] = 0;
    for (int i = 0; i < ar->step_count; i++) {
        const char *a = ar->steps[i][1], *b = ar->steps[i][2];
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%s %s", i ? " | " : "", a, b ? b : "");
    }
    return out;
}

static void test_steps(void) {
    printf("action steps\n");
    struct action_runner ar;
    char buf[512];
    memset(&ar, 0, sizeof ar);

    action_prepare(&ar, "wechat_scan", false, UNLOCK_PRELOAD);
    check(!strcmp(join_steps(&ar, buf, sizeof buf), "input keyevent | activity start-activity | window dismiss-keyguard"), "screen off, preload: wake, start, unlock");
    action_prepare(&ar, "wechat_scan", true, UNLOCK_PRELOAD);
    check(!strcmp(join_steps(&ar, buf, sizeof buf), "activity start-activity | window dismiss-keyguard"), "screen on (locked), preload: start, unlock");
    action_prepare(&ar, "wechat_scan", true, UNLOCK_FIRST);
    check(!strcmp(join_steps(&ar, buf, sizeof buf), "window dismiss-keyguard | activity start-activity"), "screen on, unlock_first: unlock, start");
    action_prepare(&ar, "wechat_scan", false, UNLOCK_WAKE_ONLY);
    check(!strcmp(join_steps(&ar, buf, sizeof buf), "input keyevent | activity start-activity"), "screen off, wake_only: wake, start");
    action_prepare(&ar, "wechat_scan", true, UNLOCK_WAKE_ONLY);
    check(!strcmp(join_steps(&ar, buf, sizeof buf), "activity start-activity"), "screen on, wake_only: start");
    action_prepare(&ar, "ocr", true, UNLOCK_PRELOAD);
    check(ar.step_count == 1 && !strcmp(ar.steps[0][2], "broadcast"), "ocr: one step, no unlock");
    action_prepare(&ar, "play_pause", false, UNLOCK_PRELOAD);
    check(ar.step_count == 1, "play/pause with the screen off: one step, no wake");
    action_prepare(&ar, "app:com.tencent.mm/.ui.LauncherUI@999", false, UNLOCK_PRELOAD);
    check(ar.step_count == 3 && !strcmp(ar.app_buf.user, "999"), "custom app with the screen off: wake, start, unlock");
    check(!action_prepare(&ar, "app:bad", true, UNLOCK_PRELOAD), "invalid action refused");
}

// --- log ring ------------------------------------------------------------------------------

static unsigned long long rng = 88172645463325252ULL;
static unsigned rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (unsigned)(rng >> 11);
}

static void test_ring(void) {
    log_ring_clear();
    printf("log ring\n");
    static char model[16 * 1024 * 1024];
    size_t mlen = 0;
    int bad = 0, dumps = 0;
    for (int it = 0; it < 20000; it++) {
        char line[800];
        int n = 1 + (int)(rnd() % 700);
        if (it % 997 == 0) n = 760;
        for (int i = 0; i < n - 1; i++) line[i] = (char)('a' + rnd() % 26);
        line[n - 1] = '\n';
        log_ring_append(line, (size_t)n);
        memcpy(model + mlen, line, (size_t)n);
        mlen += (size_t)n;
        if (it % 501 == 0) {
            int p[2];
            assert(pipe(p) == 0);
            int want = 1 + (int)(rnd() % 40);
            log_ring_dump_fd(p[1], want);
            close(p[1]);
            static char got[LOG_RING_SIZE + 16];
            ssize_t g = 0, k;
            while ((k = read(p[0], got + g, sizeof got - (size_t)g - 1)) > 0) g += k;
            close(p[0]);
            // the dump must be a suffix of everything written, whole lines only, at most `want` of them
            int lines = 0;
            for (ssize_t i = 0; i < g; i++) lines += got[i] == '\n';
            if (g <= 0 || (size_t)g > mlen || memcmp(got, model + mlen - (size_t)g, (size_t)g) != 0 || got[g - 1] != '\n' || lines > want ||
                (mlen - (size_t)g > 0 && model[mlen - (size_t)g - 1] != '\n'))
                bad++;
            // and it must hold `want` lines whenever the ring has that many
            if (lines < want && g_log.len > 40 * 800) bad++;
            dumps++;
        }
    }
    check(bad == 0, "40 random dumps are exact suffixes of the written lines");
    static char big[40000];
    memset(big, 'x', sizeof big);
    big[sizeof big - 1] = '\n';
    log_ring_append(big, sizeof big);
    check(g_log.len <= LOG_RING_SIZE, "an oversized append stays inside the ring");
    log_ring_clear();
    check(g_log.len == 0, "clear");
    (void)dumps;
}

// --- quiet hours ---------------------------------------------------------------------------

static void test_quiet(void) {
    printf("quiet hours\n");
    setenv("TZ", "Asia/Shanghai", 1);
    tzset();
    struct quiet_cfg q;
    check(parse_quiet_hours("23:30-07:00", &q) && q.enabled && q.start_min == 23 * 60 + 30 && q.end_min == 7 * 60, "parse");
    check(!parse_quiet_hours("07:00-07:00", NULL) && !parse_quiet_hours("24:00-01:00", NULL) && !parse_quiet_hours("1:2", NULL) &&
              !parse_quiet_hours("23:30-07:00x", NULL) && parse_quiet_hours("off", NULL) && parse_quiet_hours("none", &q) && !q.enabled,
          "invalid and off values");
    parse_quiet_hours("23:30-07:00", &q);
    struct {
        int h, m;
        bool active;
        int nh, nm;
    } cases[] = {{23, 29, 0, 23, 30}, {23, 30, 1, 7, 0}, {3, 0, 1, 7, 0}, {6, 59, 1, 7, 0}, {7, 0, 0, 23, 30}, {12, 0, 0, 23, 30}, {0, 0, 1, 7, 0}};
    bool ok = true;
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        struct tm tm = {0};
        tm.tm_year = 126, tm.tm_mon = 11, tm.tm_mday = 16, tm.tm_hour = cases[i].h, tm.tm_min = cases[i].m, tm.tm_sec = 30, tm.tm_isdst = -1;
        time_t t = mktime(&tm), next;
        bool a = quiet_is_active_at(&q, t, &next);
        struct tm lt;
        localtime_r(&next, &lt);
        if (a != cases[i].active || lt.tm_hour != cases[i].nh || lt.tm_min != cases[i].nm || next <= t) {
            printf("       %02d:%02d -> active=%d next=%02d:%02d\n", cases[i].h, cases[i].m, a, lt.tm_hour, lt.tm_min);
            ok = false;
        }
    }
    check(ok, "window across midnight: active state and next change");
    parse_quiet_hours("01:00-05:00", &q);
    struct tm tm = {0};
    tm.tm_year = 126, tm.tm_mon = 11, tm.tm_mday = 16, tm.tm_hour = 3, tm.tm_min = 0, tm.tm_isdst = -1;
    time_t t = mktime(&tm), next;
    check(quiet_is_active_at(&q, t, &next) && next - t == 2 * 3600, "window inside one day");
}

// --- screen rule and touch region ------------------------------------------------------------

static void test_screen_touch(void) {
    printf("screen and touch\n");
    // the rule, from the two states measured on the Xiaomi 13
    char dir[512];
    snprintf(dir, sizeof dir, "%s/scr", DATA_DIR);
    mkdir(dir, 0700);
    struct screen_nodes sn;
    memset(&sn, 0, sizeof sn);
    snprintf(sn.dpms_path, sizeof sn.dpms_path, "%s/dpms", dir);
    snprintf(sn.bl_power_path, sizeof sn.bl_power_path, "%s/bl_power", dir);
    snprintf(sn.brightness_path, sizeof sn.brightness_path, "%s/brightness", dir);
    struct {
        const char *dpms, *bl, *br;
        bool on;
    } rows[] = {{"On\n", "0\n", "450\n", true}, {"Off\n", "4\n", "0\n", false}, {"On\n", "4\n", "0\n", false},
                {"Off\n", "0\n", "450\n", false}, {"On\n", "0\n", "1\n", true}};
    bool ok = true;
    for (unsigned i = 0; i < sizeof rows / sizeof *rows; i++) {
        FILE *f;
        f = fopen(sn.dpms_path, "w"), fputs(rows[i].dpms, f), fclose(f);
        f = fopen(sn.bl_power_path, "w"), fputs(rows[i].bl, f), fclose(f);
        f = fopen(sn.brightness_path, "w"), fputs(rows[i].br, f), fclose(f);
        struct screen_state st;
        screen_read(&sn, &st);
        if (st.on != rows[i].on) {
            printf("       dpms=%s bl=%s -> %d\n", rows[i].dpms, rows[i].bl, st.on);
            ok = false;
        }
    }
    check(ok, "on = dpms On and bl_power 0; everything else is off");
    sn.dpms_path[0] = 0;
    FILE *f = fopen(sn.bl_power_path, "w");
    fputs("0\n", f), fclose(f);
    struct screen_state st;
    screen_read(&sn, &st);
    check(st.on, "without a dpms node bl_power 0 means on");
    f = fopen(sn.bl_power_path, "w"), fputs("4\n", f), fclose(f);
    screen_read(&sn, &st);
    check(!st.on, "without a dpms node bl_power 4 means off");
    memset(&sn, 0, sizeof sn);
    screen_read(&sn, &st);
    check(!st.on, "no nodes at all counts as off");

    // the touch region, for the Xiaomi 13's touch panel (coordinates are 10x the pixels)
    struct touch_dev td = {.x_min = 0, .x_max = 10799, .y_min = 0, .y_max = 23999};
    check(touch_in_region(&td, 5400, 12000), "centre is inside");
    check(!touch_in_region(&td, 499, 12000) && touch_in_region(&td, 500, 12000), "50 px left margin");
    check(!touch_in_region(&td, 10300, 12000) && touch_in_region(&td, 10299, 12000), "50 px right margin");
    check(!touch_in_region(&td, 5400, 999) && touch_in_region(&td, 5400, 1000), "100 px top margin");
    check(touch_in_region(&td, 5400, 23999), "the bottom edge counts");
}

int main(void) {
    mkdir(DATA_DIR, 0700);
    test_config();
    test_app_spec();
    test_steps();
    test_ring();
    test_quiet();
    test_screen_touch();
    if (fails) {
        printf("host tests: %d FAILED\n", fails);
        return 1;
    }
    printf("host tests: ok\n");
    return 0;
}
