// Host tests for the parts without Android dependencies: config parsing / saving, the touch
// region rule, JSON escaping. Built and run by scripts/test-host.sh (and CI).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../src/taptap.h"

static int fails;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            fails++;                                                \
        }                                                           \
    } while (0)

static void write_file(const char *path, const char *s) {
    FILE *f = fopen(path, "w");
    fputs(s, f);
    fclose(f);
}

int main(void) {
    char err[160];
    struct config c;

    // defaults when there is no file
    unlink(CONF_PATH);
    CHECK(config_load(&c, err, sizeof err) == 1);
    CHECK(c.enabled && c.bind[SLOT_ON_DOUBLE] == ACT_OCR && c.bind[SLOT_OFF_DOUBLE] == ACT_ALIPAY_PAY);
    CHECK(c.bind[SLOT_OFF_TRIPLE] == ACT_PLAY_PAUSE && c.haptic && c.haptic_effect == 0);
    CHECK(c.touch_debounce_ms == 1000 && c.pocket_timeout_ms == 400);

    // set: valid and invalid values
    CHECK(config_set(&c, "ON_TRIPLE=alipay_scan", err, sizeof err) == 0 && c.bind[SLOT_ON_TRIPLE] == ACT_ALIPAY_SCAN);
    CHECK(config_set(&c, "OFF_DOUBLE=ocr", err, sizeof err) == -1 && c.bind[SLOT_OFF_DOUBLE] == ACT_ALIPAY_PAY);
    CHECK(strstr(err, "息屏") != NULL);
    CHECK(config_set(&c, "OFF_DOUBLE=wechat_pay", err, sizeof err) == 0 && c.bind[SLOT_OFF_DOUBLE] == ACT_WECHAT_PAY);
    CHECK(config_set(&c, "ON_DOUBLE=nope", err, sizeof err) == -1);
    CHECK(config_set(&c, "HAPTIC_EFFECT=5", err, sizeof err) == 0 && c.haptic_effect == 5);
    CHECK(config_set(&c, "HAPTIC_EFFECT=99", err, sizeof err) == -1 && c.haptic_effect == 5);
    CHECK(config_set(&c, "TOUCH_DEBOUNCE_MS=-1", err, sizeof err) == -1);
    CHECK(config_set(&c, "TOUCH_DEBOUNCE_MS=12x", err, sizeof err) == -1);
    CHECK(config_set(&c, "POCKET_CHECK=0", err, sizeof err) == 0 && !c.pocket_check);
    CHECK(config_set(&c, "ENABLED=maybe", err, sizeof err) == -1 && c.enabled);
    CHECK(config_set(&c, "BOGUS=1", err, sizeof err) == -1);
    CHECK(config_set(&c, "=1", err, sizeof err) == -1);
    CHECK(config_set(&c, "NOEQUALS", err, sizeof err) == -1);

    // save → load round trip
    CHECK(config_save(&c) == 0);
    struct config d;
    CHECK(config_load(&d, err, sizeof err) == 0 && err[0] == 0);
    CHECK(!memcmp(d.bind, c.bind, sizeof c.bind) && d.haptic_effect == 5 && !d.pocket_check && d.enabled);

    // a hand-edited file: comments, spaces, a bad line (skipped, reported, rest kept)
    write_file(CONF_PATH, "# x\n  ON_DOUBLE = none \nON_DOUBLE=none\nOFF_TRIPLE=ocr\n\nHAPTIC=0\n");
    CHECK(config_load(&d, err, sizeof err) == 0);
    CHECK(d.bind[SLOT_ON_DOUBLE] == ACT_NONE && d.bind[SLOT_OFF_TRIPLE] == ACT_PLAY_PAUSE && !d.haptic);
    CHECK(strstr(err, "OFF_TRIPLE") != NULL);  // spaces around '=' are fine; OFF_TRIPLE=ocr is refused

    struct config none;
    config_default(&none);
    for (int i = 0; i < SLOT_COUNT; i++) none.bind[i] = ACT_NONE;
    CHECK(!config_any_binding(&none));
    none.bind[SLOT_OFF_TRIPLE] = ACT_PLAY_PAUSE;
    CHECK(config_any_binding(&none));

    // JSON
    char buf[1024];
    struct sb b;
    sb_init(&b, buf, sizeof buf);
    sb_json_str(&b, "a\"b\\c\nd\x01");
    CHECK(!strcmp(buf, "\"a\\\"b\\\\c\\nd\\u0001\""));
    sb_init(&b, buf, sizeof buf);
    config_json(&c, &b);
    CHECK(!b.overflow && strstr(buf, "\"OFF_DOUBLE\":\"wechat_pay\"") && buf[b.len - 1] == '}');
    char small[8];
    sb_init(&b, small, sizeof small);
    sb_printf(&b, "%s", "0123456789");
    CHECK(b.overflow && strlen(small) == 7);

    // touch region: fuxi panel 0..10799 x 0..23999 (10x the 1080x2400 screen)
    struct touch t = {.fd = -1, .xmin = 0, .xmax = 10799, .ymin = 0, .ymax = 23999, .nslots = 10};
    CHECK(touch_in_region(&t, 5400, 12000));  // middle
    CHECK(!touch_in_region(&t, 300, 12000));  // 30 px from the left edge: grip
    CHECK(!touch_in_region(&t, 10600, 12000));  // right edge
    CHECK(touch_in_region(&t, 500, 12000));  // exactly 50 px
    CHECK(!touch_in_region(&t, 5400, 900));  // status bar (top 100 px)
    CHECK(touch_in_region(&t, 5400, 23999));  // bottom counts (no margin, as HyperOS)

    // action table: every id parses back, OCR is screen-on only
    for (int i = 0; i < ACT_COUNT; i++) CHECK(action_parse(ACTIONS[i].id) == i);
    CHECK(!ACTIONS[ACT_OCR].off_ok && ACTIONS[ACT_ALIPAY_PAY].opens_app && !ACTIONS[ACT_PLAY_PAUSE].opens_app);

    if (fails) {
        fprintf(stderr, "%d failed\n", fails);
        return 1;
    }
    puts("host tests: ok");
    return 0;
}
