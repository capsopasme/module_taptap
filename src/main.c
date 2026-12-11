// taptapd: daemon and command line.
//
// The daemon is one thread around an ALooper. It waits with no timeout (no timers, no polling)
// on: the dbtap wake-up sensor queue, a root-only control socket and a signalfd. A tap wakes
// the AP once; the daemon then holds its own timed wakelock while it checks and runs the
// action, and releases it as soon as the action has finished.
#define _GNU_SOURCE  // accept4, struct ucred (glibc host build; bionic has them anyway)
#include <android/looper.h>
#include <android/sensor.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "taptap.h"

#define TYPE_DBTAP  33171045  // xiaomi.sensor.dbtap ("dbtap_v2"): values[0] = 2 double, 3 triple
#define TYPE_POCKET 33171095  // xiaomi.sensor.oem_pocket ("pocket_mode"): values[0] distance
#define POCKET_NEAR 4.0f      // HyperOS MiuiPocketModeInertialAndLightSensor.PROXIMITY_THRESHOLD

enum { ID_DBTAP = 1, ID_POCKET, ID_CTL, ID_SIG };

#define WL_NAME "taptapd"
#define EXIT_RESTART 75  // service.sh starts the daemon again at once

static struct {
    struct config cfg;
    ALooper *looper;
    ASensorManager *sm;
    const ASensor *dbtap;
    ASensorEventQueue *q;
    bool registered;
    const ASensor *pocket;
    ASensorEventQueue *pq;
    struct touch touch;
    struct screen_nodes scr;
    int ctl_fd, sig_fd, devnull, wl_fd, wul_fd;
    bool wl_held;
    struct job job;
    struct {
        bool active;
        enum action act;
        int64_t started_ms, deadline_ms;
    } pocket_wait;
    struct {
        bool active;
        int type;
        int64_t at_ms;
    } sim;
    struct {
        unsigned dbl, tpl, other, exec, fail, touch, pocket, unbound, busy;
    } n;
    char last[512];
    time_t last_at, started_at;
    char moddir[200];
    char pending[200];  // first half of the log line of the tap being handled
} D;

// ---- wakelock ------------------------------------------------------------------------------

static void wl_hold(int ms) {
    if (D.wl_fd < 0) return;
    char b[48];
    int n = snprintf(b, sizeof b, WL_NAME " %lld", (long long)ms * 1000000LL);
    if (write(D.wl_fd, b, (size_t)n) == n) D.wl_held = true;
}

static void wl_release(void) {
    if (!D.wl_held || D.wul_fd < 0) return;
    (void)!write(D.wul_fd, WL_NAME, sizeof WL_NAME - 1);
    D.wl_held = false;
}

// ---- module description (KernelSU manager list) --------------------------------------------

static void describe(struct sb *b) {
    if (!D.dbtap) {
        sb_printf(b, "❌ 未找到背部轻敲传感器（xiaomi.sensor.dbtap）");
        return;
    }
    if (!D.cfg.enabled) {
        sb_printf(b, "⏸ 已暂停（WebUI 或执行按钮恢复）");
        return;
    }
    if (!config_any_binding(&D.cfg)) {
        sb_printf(b, "⏹ 未绑定动作（在 WebUI 里选择）");
        return;
    }
    sb_printf(b, "✅ 亮屏 双击·%s 三击·%s ｜ 息屏 双击·%s 三击·%s", ACTIONS[D.cfg.bind[0]].label,
              ACTIONS[D.cfg.bind[1]].label, ACTIONS[D.cfg.bind[2]].label, ACTIONS[D.cfg.bind[3]].label);
}

static void update_description(void) {
    if (!D.moddir[0]) return;
    char path[256], tmp[264], old[2048], out[2560], desc[400];
    snprintf(path, sizeof path, "%s/module.prop", D.moddir);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    ssize_t n = read(fd, old, sizeof old - 1);
    close(fd);
    if (n <= 0) return;
    old[n] = 0;

    struct sb d;
    sb_init(&d, desc, sizeof desc);
    describe(&d);
    sb_printf(&d, " · 传感器中枢识别，平时零唤醒");

    struct sb o;
    sb_init(&o, out, sizeof out);
    bool found = false;
    for (char *line = old, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        if (!strncmp(line, "description=", 12)) {
            sb_printf(&o, "description=%s\n", desc);
            found = true;
        } else {
            sb_printf(&o, "%s\n", line);
        }
    }
    if (!found) sb_printf(&o, "description=%s\n", desc);
    if (o.overflow) return;
    // unchanged: no write at all
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char cur[2560];
        ssize_t m = read(fd, cur, sizeof cur);
        close(fd);
        if (m == (ssize_t)o.len && !memcmp(cur, out, o.len)) return;
    }
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    bool ok = write(fd, out, o.len) == (ssize_t)o.len;
    close(fd);
    if (!ok || rename(tmp, path)) unlink(tmp);
}

// ---- sensor registration -------------------------------------------------------------------

static void apply_config(void) {
    bool want = D.dbtap && D.cfg.enabled && config_any_binding(&D.cfg);
    if (want && !D.registered) {
        // special-trigger sensor: the rate is meaningless, 0 / no batching as HyperOS registers it
        int r = ASensorEventQueue_registerSensor(D.q, D.dbtap, 0, 0);
        if (r < 0) r = ASensorEventQueue_enableSensor(D.q, D.dbtap);
        D.registered = r >= 0;
        if (!D.registered) logmsg("错误：注册背部轻敲传感器失败 (%d)", r);
    } else if (!want && D.registered) {
        ASensorEventQueue_disableSensor(D.q, D.dbtap);
        D.registered = false;
    }
    update_description();
}

// ---- tap handling --------------------------------------------------------------------------

// one log line per tap: "<what was tapped, in which state> → <outcome>"
static void finish_tap(const char *prefix, const char *what) {
    snprintf(D.last, sizeof D.last, "%s → %s", prefix, what);
    D.last_at = time(NULL);
    if (D.cfg.log_events) logmsg("%s", D.last);
}

static void finish_line(const char *what) { finish_tap(D.pending, what); }

static void start_job(enum action act, bool screen_on) {
    wl_hold(JOB_MAX_STEPS * STEP_TIMEOUT_MS + 2000);  // released as soon as the job ends
    job_prepare(&D.job, act, screen_on);
    D.job.started_ms = mono_ms();
    if (D.cfg.haptic) {
        D.job.haptic_pid = spawn_haptic(D.cfg.haptic_effect);
        D.job.haptic_deadline_ms = D.job.started_ms + STEP_TIMEOUT_MS;
    }
    D.n.exec++;
    if (job_next(&D.job) < 0) {
        D.n.fail++;
        finish_line("启动失败");
    }
}

static void job_finished(void) {
    char buf[300];
    struct sb b;
    sb_init(&b, buf, sizeof buf);
    job_summary(&D.job, &b);
    if (D.job.failed) D.n.fail++;
    finish_line(buf);
}

static void handle_tap(int type, bool sim) {
    const char *tn = type == 2 ? "双击" : type == 3 ? "三击" : NULL;
    if (!tn) {
        D.n.other++;
        if (D.cfg.log_events) logmsg("未知事件 %d，忽略", type);
        return;
    }
    if (type == 2) D.n.dbl++;
    else D.n.tpl++;

    struct screen_state st;
    screen_read(&D.scr, &st);
    char pre[sizeof D.pending];  // becomes D.pending only once this tap is being handled
    snprintf(pre, sizeof pre, "%s%s %s(dpms=%s bl=%d br=%d)", sim ? "模拟" : "", tn, st.on ? "亮屏" : "息屏",
             st.dpms[0] ? st.dpms : "?", st.bl_power, st.brightness);

    if (D.job.active || D.pocket_wait.active) {
        D.n.busy++;
        finish_tap(pre, "上一个动作还在执行，忽略");
        return;
    }
    if (!D.cfg.enabled) {
        finish_tap(pre, "已暂停，忽略");
        return;
    }
    int slot = st.on ? (type == 2 ? SLOT_ON_DOUBLE : SLOT_ON_TRIPLE) : (type == 2 ? SLOT_OFF_DOUBLE : SLOT_OFF_TRIPLE);
    enum action act = (enum action)D.cfg.bind[slot];
    if (act == ACT_NONE) {
        D.n.unbound++;
        finish_tap(pre, "未绑定");
        return;
    }

    if (st.on && D.cfg.touch_check && !sim) {
        struct touch_result tr;
        touch_check(&D.touch, boot_ns(), D.cfg.touch_debounce_ms, &tr);
        char why[96];
        if (tr.status == TOUCH_DOWN) {
            snprintf(why, sizeof why, "拦截：屏幕上有手指 (%d,%d)", tr.x, tr.y);
        } else if (tr.status == TOUCH_RECENT) {
            snprintf(why, sizeof why, "拦截：手指抬起才 %lldms", (long long)tr.since_up_ms);
        } else {
            why[0] = 0;
        }
        if (why[0]) {
            D.n.touch++;
            finish_tap(pre, why);
            return;
        }
    }

    memcpy(D.pending, pre, sizeof D.pending);
    if (!st.on && D.cfg.pocket_check && D.pocket) {
        // the pocket sensor reports once when enabled; the answer comes back through the looper
        wl_hold(D.cfg.pocket_timeout_ms + 3000);
        if (ASensorEventQueue_registerSensor(D.pq, D.pocket, 0, 0) >= 0) {
            D.pocket_wait.active = true;
            D.pocket_wait.act = act;
            D.pocket_wait.started_ms = mono_ms();
            D.pocket_wait.deadline_ms = D.pocket_wait.started_ms + D.cfg.pocket_timeout_ms;
            return;
        }
        size_t l = strlen(D.pending);
        snprintf(D.pending + l, sizeof D.pending - l, " 口袋传感器无法启用");
    }
    start_job(act, st.on);
}

static void pocket_done(float dist, bool timeout) {
    ASensorEventQueue_disableSensor(D.pq, D.pocket);
    D.pocket_wait.active = false;
    int64_t ms = mono_ms() - D.pocket_wait.started_ms;
    size_t l = strlen(D.pending);
    if (timeout) {
        snprintf(D.pending + l, sizeof D.pending - l, " 口袋传感器 %lldms 无数据", (long long)ms);
    } else {
        snprintf(D.pending + l, sizeof D.pending - l, " 口袋 %.1f/%lldms", dist, (long long)ms);
        if (dist >= 0 && dist < POCKET_NEAR) {
            D.n.pocket++;
            finish_line("拦截：在口袋里或扣着");
            return;
        }
    }
    start_job(D.pocket_wait.act, false);
}

static void on_dbtap(int events) {
    if (events & (ALOOPER_EVENT_HANGUP | ALOOPER_EVENT_ERROR)) {
        logmsg("传感器服务连接断开（系统重启？），重新启动守护进程");
        exit(EXIT_RESTART);
    }
    wl_hold(3000);  // before reading: reading acknowledges the wake-up event
    ASensorEvent ev[8];
    ssize_t n;
    while ((n = ASensorEventQueue_getEvents(D.q, ev, 8)) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (ev[i].type != TYPE_DBTAP) continue;
            handle_tap((int)ev[i].data[0], false);
        }
    }
}

static void on_pocket(int events) {
    if (events & (ALOOPER_EVENT_HANGUP | ALOOPER_EVENT_ERROR)) {
        logmsg("传感器服务连接断开（系统重启？），重新启动守护进程");
        exit(EXIT_RESTART);
    }
    ASensorEvent ev[8];
    ssize_t n;
    while ((n = ASensorEventQueue_getEvents(D.pq, ev, 8)) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (ev[i].type != TYPE_POCKET || !D.pocket_wait.active) continue;  // late events: dropped
            pocket_done(ev[i].data[0], false);
        }
    }
}

// ---- control socket ------------------------------------------------------------------------

static void status_json(struct sb *b) {
    struct screen_state st;
    screen_read(&D.scr, &st);
    sb_printf(b, "{\"running\":true,\"version\":\"%s\",\"pid\":%d,\"uptime\":%lld,", TAPTAP_VERSION, getpid(),
              (long long)(time(NULL) - D.started_at));
    sb_printf(b, "\"sensor\":{\"found\":%s,\"name\":", D.dbtap ? "true" : "false");
    sb_json_str(b, D.dbtap ? ASensor_getName(D.dbtap) : "");
    sb_printf(b, ",\"wakeup\":%s,\"handle\":\"0x%08x\",\"registered\":%s},",
              D.dbtap && ASensor_isWakeUpSensor(D.dbtap) ? "true" : "false",
              D.dbtap ? (unsigned)ASensor_getHandle(D.dbtap) : 0u, D.registered ? "true" : "false");
    sb_printf(b, "\"pocket\":{\"found\":%s},", D.pocket ? "true" : "false");
    sb_printf(b, "\"touch\":{\"found\":%s,\"path\":\"%s\",\"name\":", D.touch.fd >= 0 ? "true" : "false",
              D.touch.path);
    sb_json_str(b, D.touch.name);
    sb_printf(b, "},\"screen\":{\"node\":");
    sb_json_str(b, D.scr.dpms);
    sb_printf(b, ",\"on\":%s,\"dpms\":", st.on ? "true" : "false");
    sb_json_str(b, st.dpms);
    sb_printf(b, ",\"bl_power\":%d,\"brightness\":%d},", st.bl_power, st.brightness);
    sb_printf(b,
              "\"counts\":{\"double\":%u,\"triple\":%u,\"other\":%u,\"executed\":%u,\"failed\":%u,"
              "\"touch\":%u,\"pocket\":%u,\"unbound\":%u,\"busy\":%u},",
              D.n.dbl, D.n.tpl, D.n.other, D.n.exec, D.n.fail, D.n.touch, D.n.pocket, D.n.unbound, D.n.busy);
    sb_printf(b, "\"last\":");
    sb_json_str(b, D.last);
    sb_printf(b, ",\"last_ago\":%lld,\"busy\":%s,\"config\":", D.last_at ? (long long)(time(NULL) - D.last_at) : -1LL,
              D.job.active || D.pocket_wait.active || D.sim.active ? "true" : "false");
    config_json(&D.cfg, b);
    sb_printf(b, "}");
}

static void cleanup(void) {
    if (D.job.pid > 0) kill(-D.job.pid, SIGKILL);
    if (D.registered) ASensorEventQueue_disableSensor(D.q, D.dbtap);
    if (D.pocket_wait.active) ASensorEventQueue_disableSensor(D.pq, D.pocket);
    wl_release();
}

static void reload(void) {
    char err[160];
    config_load(&D.cfg, err, sizeof err);
    if (err[0]) logmsg("配置有误（已用默认值）：%s", err);
    apply_config();
    logmsg("配置已更新：%s 亮屏 %s/%s 息屏 %s/%s", D.cfg.enabled ? "启用" : "暂停", ACTIONS[D.cfg.bind[0]].id,
           ACTIONS[D.cfg.bind[1]].id, ACTIONS[D.cfg.bind[2]].id, ACTIONS[D.cfg.bind[3]].id);
}

static void on_ctl(void) {
    int c = accept4(D.ctl_fd, NULL, NULL, SOCK_CLOEXEC);
    if (c < 0) return;
    struct ucred cr;
    socklen_t cl = sizeof cr;
    struct timeval tv = {.tv_sec = 0, .tv_usec = 300000};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cr, &cl) || cr.uid != 0) {
        close(c);
        return;
    }
    char req[256];
    size_t len = 0;
    while (len < sizeof req - 1) {
        ssize_t n = read(c, req + len, sizeof req - 1 - len);
        if (n <= 0) break;
        len += (size_t)n;
        if (memchr(req, '\n', len)) break;
    }
    req[len] = 0;
    char *nl = strchr(req, '\n');
    if (nl) *nl = 0;

    char out[4096];
    struct sb b;
    sb_init(&b, out, sizeof out);
    bool quit = false;
    char a1[32] = "", a2[32] = "";
    if (!strcmp(req, "status")) {
        status_json(&b);
    } else if (!strcmp(req, "reload")) {
        reload();
        sb_printf(&b, "ok");
    } else if (!strcmp(req, "ping")) {
        sb_printf(&b, "pong");
    } else if (!strcmp(req, "quit")) {
        sb_printf(&b, "ok");
        quit = true;
    } else if (sscanf(req, "test %31s", a1) == 1) {
        int act = action_parse(a1);
        struct screen_state st;
        screen_read(&D.scr, &st);
        if (act <= ACT_NONE) sb_printf(&b, "error: 未知动作 %s", a1);
        else if (D.job.active || D.pocket_wait.active) sb_printf(&b, "error: 上一个动作还在执行");
        else if (!st.on && !ACTIONS[act].off_ok) sb_printf(&b, "error: 息屏时不能%s", ACTIONS[act].label);
        else {
            snprintf(D.pending, sizeof D.pending, "试用 %s", st.on ? "亮屏" : "息屏");
            start_job((enum action)act, st.on);
            sb_printf(&b, "ok");
        }
    } else if (sscanf(req, "sim %31s %31s", a1, a2) >= 1) {
        int type = atoi(a1), delay = a2[0] ? atoi(a2) : 0;
        if ((type != 2 && type != 3) || delay < 0 || delay > 60) {
            sb_printf(&b, "error: 用法 sim 2|3 [0-60 秒]");
        } else {
            D.sim.active = true;
            D.sim.type = type;
            D.sim.at_ms = mono_ms() + delay * 1000LL;
            wl_hold(delay * 1000 + 5000);  // the timer must fire with the screen off too
            sb_printf(&b, "ok");
        }
    } else {
        sb_printf(&b, "error: 未知命令");
    }
    sb_printf(&b, "\n");
    (void)!write(c, out, b.len);
    close(c);
    if (quit) {
        logmsg("收到退出命令");
        cleanup();
        exit(0);
    }
}

// ---- init / loop ---------------------------------------------------------------------------

static void cloexec_all(void) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return;
    int self = dirfd(d);
    struct dirent *e;
    while ((e = readdir(d))) {
        int fd = atoi(e->d_name);
        if (fd > 2 && fd != self) fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) | FD_CLOEXEC);
    }
    closedir(d);
}

static void find_moddir(void) {
    char p[200];
    ssize_t n = readlink("/proc/self/exe", p, sizeof p - 1);
    if (n <= 0) return;
    p[n] = 0;
    char *s = strrchr(p, '/');  // …/bin/taptapd
    if (!s) return;
    *s = 0;
    s = strrchr(p, '/');
    if (!s || strcmp(s, "/bin")) return;
    *s = 0;
    if (strncmp(p, "/data/adb/modules/", 18)) return;  // only the installed module
    snprintf(D.moddir, sizeof D.moddir, "%s", p);
}

static int ctl_listen(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    memcpy(a.sun_path + 1, SOCK_NAME, sizeof SOCK_NAME - 1);
    socklen_t al = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + sizeof SOCK_NAME - 1);
    if (bind(fd, (struct sockaddr *)&a, al) || listen(fd, 4)) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

static int run_daemon(void) {
    if (getuid() != 0) {
        fprintf(stderr, "需要 root\n");
        return 1;
    }
    prctl(PR_SET_NAME, "taptapd");
    D.ctl_fd = ctl_listen();
    if (D.ctl_fd < 0) {
        if (errno == EADDRINUSE) {
            fprintf(stderr, "taptapd 已在运行\n");
            return 0;
        }
        fprintf(stderr, "控制套接字：%s\n", strerror(errno));
        return 1;
    }
    D.started_at = time(NULL);
    log_init(isatty(STDERR_FILENO));
    find_moddir();

    char err[160];
    if (config_load(&D.cfg, err, sizeof err) == 1) config_save(&D.cfg);
    if (err[0]) logmsg("配置有误（已用默认值）：%s", err);

    D.devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    D.wl_fd = open(SYS_ROOT "/sys/power/wake_lock", O_WRONLY | O_CLOEXEC);
    D.wul_fd = open(SYS_ROOT "/sys/power/wake_unlock", O_WRONLY | O_CLOEXEC);
    if (D.wl_fd < 0) logmsg("警告：无法使用 /sys/power/wake_lock，息屏时动作可能执行不完整");
    actions_init(D.devnull);

    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGCHLD);
    sigaddset(&ss, SIGTERM);
    sigaddset(&ss, SIGINT);
    sigaddset(&ss, SIGHUP);
    sigprocmask(SIG_BLOCK, &ss, NULL);
    signal(SIGPIPE, SIG_IGN);
    D.sig_fd = signalfd(-1, &ss, SFD_CLOEXEC | SFD_NONBLOCK);

    D.looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    D.sm = ASensorManager_getInstanceForPackage("taptapd");
    // after boot or a system_server restart the sensor service may still be coming up
    for (int i = 0; D.sm && i < 30; i++) {
        D.dbtap = ASensorManager_getDefaultSensorEx(D.sm, TYPE_DBTAP, true);
        if (D.dbtap) break;
        if (ASensorManager_getDefaultSensor(D.sm, TYPE_DBTAP)) break;  // only a non-wake-up one
        sleep(2);
    }
    if (!D.dbtap && D.sm) {
        D.dbtap = ASensorManager_getDefaultSensor(D.sm, TYPE_DBTAP);
        if (D.dbtap) logmsg("警告：只有非唤醒版背部轻敲传感器，息屏时不会响应");
    }
    if (!D.dbtap) {
        logmsg("错误：未找到背部轻敲传感器 xiaomi.sensor.dbtap (%d)", TYPE_DBTAP);
        update_description();
        return 2;
    }
    D.q = ASensorManager_createEventQueue(D.sm, D.looper, ID_DBTAP, NULL, NULL);
    D.pocket = ASensorManager_getDefaultSensorEx(D.sm, TYPE_POCKET, false);
    if (!D.pocket) D.pocket = ASensorManager_getDefaultSensor(D.sm, TYPE_POCKET);
    if (D.pocket) D.pq = ASensorManager_createEventQueue(D.sm, D.looper, ID_POCKET, NULL, NULL);
    if (!D.pq) D.pocket = NULL;
    if (!D.q) {
        logmsg("错误：无法创建传感器事件队列");
        return 1;
    }

    if (touch_open(&D.touch)) logmsg("警告：未找到触摸屏，亮屏时不做触摸检查");
    if (screen_init(&D.scr)) logmsg("警告：未找到屏幕 dpms 节点，改用背光 bl_power 判断亮灭屏");

    ALooper_addFd(D.looper, D.ctl_fd, ID_CTL, ALOOPER_EVENT_INPUT, NULL, NULL);
    ALooper_addFd(D.looper, D.sig_fd, ID_SIG, ALOOPER_EVENT_INPUT, NULL, NULL);
    cloexec_all();  // the sensor queues' sockets are not O_CLOEXEC: keep them out of `cmd`

    // small and always idle: keep it away from the low-memory killer's first picks
    int oom = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
    if (oom >= 0) {
        (void)!write(oom, "-800", 4);
        close(oom);
    }

    apply_config();
    logmsg("启动 v%s：传感器 %s 0x%08x%s，口袋传感器%s，触摸屏 %s %s，屏幕 %s；%s", TAPTAP_VERSION,
           ASensor_getName(D.dbtap), (unsigned)ASensor_getHandle(D.dbtap),
           ASensor_isWakeUpSensor(D.dbtap) ? "（唤醒版）" : "（非唤醒版）", D.pocket ? "可用" : "不可用",
           D.touch.fd >= 0 ? D.touch.path : "-", D.touch.name, D.scr.dpms[0] ? D.scr.dpms : D.scr.bl_power,
           D.registered ? "已注册" : "未注册（已暂停或未绑定动作）");

    for (;;) {
        // the only finite timeouts exist while a tap is being handled (wakelock held)
        int64_t now = mono_ms(), next = -1;
#define CONSIDER(cond, t) \
    if (cond && (next < 0 || (t) < next)) next = (t)
        CONSIDER(D.job.active && D.job.pid > 0, D.job.step_deadline_ms);
        CONSIDER(D.job.haptic_pid > 0, D.job.haptic_deadline_ms);
        CONSIDER(D.pocket_wait.active, D.pocket_wait.deadline_ms);
        CONSIDER(D.sim.active, D.sim.at_ms);
        int timeout = next < 0 ? -1 : next <= now ? 0 : (int)(next - now);

        if (!D.job.active && !D.pocket_wait.active && !D.sim.active && D.job.haptic_pid <= 0) wl_release();

        int fd, events;
        void *data;
        int id = ALooper_pollOnce(timeout, &fd, &events, &data);
        now = mono_ms();
        switch (id) {
        case ID_DBTAP: on_dbtap(events); break;
        case ID_POCKET: on_pocket(events); break;
        case ID_CTL: on_ctl(); break;
        case ID_SIG: {
            struct signalfd_siginfo si;
            bool stop = false;
            while (read(D.sig_fd, &si, sizeof si) == sizeof si)
                if (si.ssi_signo != SIGCHLD) stop = true;
            if (stop) {
                logmsg("收到信号，退出");
                cleanup();
                return 0;
            }
            if (job_reap(&D.job)) job_finished();
            break;
        }
        case ALOOPER_POLL_ERROR: logmsg("错误：ALooper_pollOnce 失败"); return 1;
        default: break;
        }

        if (D.job.active && D.job.pid > 0 && now >= D.job.step_deadline_ms) {
            job_kill(&D.job);
            job_finished();
        }
        if (D.job.haptic_pid > 0 && now >= D.job.haptic_deadline_ms) {
            kill(-D.job.haptic_pid, SIGKILL);
            D.job.haptic_deadline_ms = now + STEP_TIMEOUT_MS;  // reaped through SIGCHLD
        }
        if (D.pocket_wait.active && now >= D.pocket_wait.deadline_ms) pocket_done(0, true);
        if (D.sim.active && now >= D.sim.at_ms) {
            D.sim.active = false;
            handle_tap(D.sim.type, true);
        }
    }
}

// ---- command line --------------------------------------------------------------------------

static int ctl_request(const char *cmd, char *out, size_t outlen) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    memcpy(a.sun_path + 1, SOCK_NAME, sizeof SOCK_NAME - 1);
    socklen_t al = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + sizeof SOCK_NAME - 1);
    struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (connect(fd, (struct sockaddr *)&a, al)) {
        close(fd);
        return -1;
    }
    char line[300];
    int n = snprintf(line, sizeof line, "%s\n", cmd);
    if (write(fd, line, (size_t)n) != n) {
        close(fd);
        return -1;
    }
    size_t len = 0;
    ssize_t r;
    while (len < outlen - 1 && (r = read(fd, out + len, outlen - 1 - len)) > 0) len += (size_t)r;
    out[len] = 0;
    close(fd);
    return len ? 0 : -1;
}

static int simple(const char *cmd) {
    char out[4096];
    if (ctl_request(cmd, out, sizeof out)) {
        printf("taptapd 未运行\n");
        return 1;
    }
    fputs(out, stdout);
    return strncmp(out, "error", 5) ? 0 : 2;
}

static void print_tail(int lines) {
    static char buf[2 * LOG_MAX + 2];
    size_t len = 0;
    const char *files[2] = {LOG_OLD, LOG_PATH};
    for (int i = 0; i < 2; i++) {
        int fd = open(files[i], O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t n;
        while (len < sizeof buf - 1 && (n = read(fd, buf + len, sizeof buf - 1 - len)) > 0) len += (size_t)n;
        close(fd);
    }
    size_t start = len;
    int seen = 0;
    while (start > 0) {
        if (buf[start - 1] == '\n' && start != len && ++seen >= lines) break;
        start--;
    }
    fwrite(buf + start, 1, len - start, stdout);
}

static int cmd_probe(void) {
    ASensorManager *sm = ASensorManager_getInstanceForPackage("taptapd");
    const ASensor *w = sm ? ASensorManager_getDefaultSensorEx(sm, TYPE_DBTAP, true) : NULL;
    const ASensor *nw = sm ? ASensorManager_getDefaultSensorEx(sm, TYPE_DBTAP, false) : NULL;
    const ASensor *p = sm ? ASensorManager_getDefaultSensor(sm, TYPE_POCKET) : NULL;
    printf("背部轻敲传感器：%s\n", w ? "唤醒版 ✓" : nw ? "只有非唤醒版（息屏不可用）" : "未找到 ✗");
    if (w || nw) printf("  %s 0x%08x\n", ASensor_getName(w ? w : nw), (unsigned)ASensor_getHandle(w ? w : nw));
    printf("口袋传感器：%s\n", p ? ASensor_getName(p) : "未找到（息屏不做口袋检查）");
    struct touch t;
    if (touch_open(&t) == 0) {
        printf("触摸屏：%s %s（%d 点）\n", t.path, t.name, t.nslots);
        touch_close(&t);
    } else {
        printf("触摸屏：未找到（亮屏不做触摸检查）\n");
    }
    struct screen_nodes sn;
    struct screen_state st;
    screen_init(&sn);
    screen_read(&sn, &st);
    printf("屏幕：%s（当前 %s）\n", sn.dpms[0] ? sn.dpms : sn.bl_power[0] ? sn.bl_power : "未找到", st.on ? "亮" : "灭");
    return w ? 0 : nw ? 0 : 2;
}

static void usage(void) {
    puts("taptapd " TAPTAP_VERSION " — 背部轻敲（Xiaomi 13 / HyperOS 3）\n"
         "  daemon               运行守护进程（service.sh 启动）\n"
         "  status               状态（JSON）\n"
         "  get                  当前配置（JSON）\n"
         "  set KEY=VALUE ...    修改配置并立即生效\n"
         "  toggle               暂停 / 恢复\n"
         "  test <动作>          立即执行一个动作（带轻震）\n"
         "  sim 2|3 [秒]         若干秒后模拟一次双击 / 三击（可先锁屏）\n"
         "  log [行数]           最近的日志（默认 100 行）\n"
         "  log-clear            清空日志\n"
         "  reload | quit        重新加载配置 | 退出守护进程\n"
         "  probe                检测传感器、触摸屏和屏幕节点\n"
         "  version");
    printf("动作：");
    for (int i = 0; i < ACT_COUNT; i++) printf("%s%s(%s)", i ? " " : "", ACTIONS[i].id, ACTIONS[i].label);
    printf("\n配置项：ENABLED ON_DOUBLE ON_TRIPLE OFF_DOUBLE OFF_TRIPLE HAPTIC HAPTIC_EFFECT TOUCH_CHECK\n"
           "        TOUCH_DEBOUNCE_MS POCKET_CHECK POCKET_TIMEOUT_MS LOG（文件 %s）\n",
           CONF_PATH);
}

int main(int argc, char **argv) {
    const char *c = argc > 1 ? argv[1] : "";
    if (!strcmp(c, "daemon")) return run_daemon();
    if (!strcmp(c, "version")) {
        printf("taptapd %s\n", TAPTAP_VERSION);
        return 0;
    }
    if (!strcmp(c, "status")) {
        char out[4096];
        if (ctl_request("status", out, sizeof out)) {
            struct config cfg;
            config_load(&cfg, NULL, 0);
            char buf[1024];
            struct sb b;
            sb_init(&b, buf, sizeof buf);
            sb_printf(&b, "{\"running\":false,\"version\":\"%s\",\"config\":", TAPTAP_VERSION);
            config_json(&cfg, &b);
            sb_printf(&b, "}\n");
            fputs(buf, stdout);
            return 1;
        }
        fputs(out, stdout);
        return 0;
    }
    if (!strcmp(c, "get")) {
        struct config cfg;
        char err[160], buf[1024];
        config_load(&cfg, err, sizeof err);
        struct sb b;
        sb_init(&b, buf, sizeof buf);
        config_json(&cfg, &b);
        puts(buf);
        if (err[0]) fprintf(stderr, "%s\n", err);
        return 0;
    }
    if (!strcmp(c, "set") || !strcmp(c, "toggle")) {
        struct config cfg;
        char err[160];
        config_load(&cfg, NULL, 0);
        if (!strcmp(c, "toggle")) {
            cfg.enabled = !cfg.enabled;
        } else {
            if (argc < 3) {
                fprintf(stderr, "用法：set KEY=VALUE ...\n");
                return 2;
            }
            for (int i = 2; i < argc; i++) {
                if (config_set(&cfg, argv[i], err, sizeof err)) {
                    printf("error: %s\n", err);
                    return 2;
                }
            }
        }
        if (config_save(&cfg)) {
            printf("error: 无法写入 %s：%s\n", CONF_PATH, strerror(errno));
            return 1;
        }
        char out[64];
        bool running = ctl_request("reload", out, sizeof out) == 0;
        if (!strcmp(c, "toggle")) {
            printf("%s\n", cfg.enabled ? "▶ 已恢复" : "⏸ 已暂停");
            for (int s = 0; s < SLOT_COUNT; s++) printf("  %s：%s\n", SLOT_LABELS[s], ACTIONS[cfg.bind[s]].label);
            if (!running) printf("（守护进程未运行，重启后生效）\n");
        } else {
            printf(running ? "ok\n" : "ok（守护进程未运行，重启后生效）\n");
        }
        return 0;
    }
    if (!strcmp(c, "test") && argc == 3) {
        char cmd[64];
        snprintf(cmd, sizeof cmd, "test %s", argv[2]);
        return simple(cmd);
    }
    if (!strcmp(c, "sim") && argc >= 3) {
        char cmd[64];
        snprintf(cmd, sizeof cmd, "sim %s %s", argv[2], argc > 3 ? argv[3] : "0");
        return simple(cmd);
    }
    if (!strcmp(c, "reload") || !strcmp(c, "quit") || !strcmp(c, "ping")) return simple(c);
    if (!strcmp(c, "log")) {
        int n = argc > 2 ? atoi(argv[2]) : 100;
        print_tail(n > 0 ? n : 100);
        return 0;
    }
    if (!strcmp(c, "log-clear")) {
        (void)!truncate(LOG_PATH, 0);  // same inode: the daemon's O_APPEND fd keeps working
        unlink(LOG_OLD);
        puts("ok");
        return 0;
    }
    if (!strcmp(c, "probe")) return cmd_probe();
    usage();
    return !strcmp(c, "help") || !strcmp(c, "-h") || !strcmp(c, "--help") ? 0 : 2;
}
