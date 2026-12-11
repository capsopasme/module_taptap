// Actions: short sequences of `cmd` calls (the native binder client in /system/bin; no
// app_process, no Java), started one after another from the daemon's event loop.
//
// Intents are the ones HyperOS itself uses for its back-tap shortcuts
// (ShortCutActionsUtils in miui-services.jar), launched as root: root may start non-exported
// activities and send broadcasts guarded by signature permissions. Flags 0x14800000 =
// NEW_TASK | CLEAR_TOP | EXCLUDE_FROM_RECENTS, as HyperOS adds them.
//
// Every child gets /dev/null as stdin/stdout/stderr: `cmd` hands its own fds to system_server,
// which may not use some of them (a file on /sdcard fails with "Failed transaction").
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "taptap.h"

#define CMD CMD_PATH
#define START CMD, "activity", "start-activity", "--user", "current"
#define FLAGS "-f", "0x14800000"

static const char *const S_WAKE[] = {CMD, "input", "keyevent", "224", NULL};  // KEYCODE_WAKEUP
static const char *const S_UNLOCK[] = {CMD, "window", "dismiss-keyguard", NULL};
static const char *const S_OCR[] = {CMD, "activity", "broadcast", "--user", "current",
                                    "-a", "io.github.capsopasme.assistant.action.OCR",
                                    "-p", "io.github.capsopasme.assistant",
                                    "-f", "0x10000000",  // FLAG_RECEIVER_FOREGROUND
                                    NULL};
static const char *const S_WECHAT_SCAN[] = {START, "-a", "android.intent.action.MAIN",
                                            "-c", "android.intent.category.LAUNCHER",
                                            "-n", "com.tencent.mm/.plugin.scanner.ui.BaseScanUI", FLAGS, NULL};
static const char *const S_WECHAT_PAY[] = {START, "-a", "android.intent.action.VIEW",
                                           "-n", "com.tencent.mm/.plugin.offline.ui.WalletOfflineCoinPurseUI",
                                           "--ei", "key_entry_scene", "2", FLAGS, NULL};
// HyperOS passes a nested Bundle to MainCaptureActivity, which a command line cannot express;
// Alipay's own scheme opens the same scanner
static const char *const S_ALIPAY_SCAN[] = {START, "-a", "android.intent.action.VIEW",
                                            "-p", "com.eg.android.AlipayGphone",
                                            "-d", "alipays://platformapi/startapp?saId=10000007", FLAGS, NULL};
static const char *const S_ALIPAY_PAY[] = {START, "-a", "android.intent.action.VIEW",
                                           "-n", "com.eg.android.AlipayGphone/.FastStartActivity",
                                           "-d", "alipayss://platformapi/startapp?appId=20000056&source=shortcut",
                                           FLAGS, NULL};
static const char *const S_PLAY_PAUSE[] = {CMD, "media_session", "dispatch", "play-pause", NULL};

static int devnull = -1;

void actions_init(int devnull_fd) { devnull = devnull_fd; }

pid_t spawn_argv(const char *const argv[]) {
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&at);
    for (int fd = 0; fd <= 2; fd++) posix_spawn_file_actions_adddup2(&fa, devnull, fd);
    // the daemon blocks the signals it reads from a signalfd and ignores SIGPIPE: give the
    // child the defaults back. Own process group, so a hung step can be killed as a whole.
    sigset_t none, def;
    sigemptyset(&none);
    sigemptyset(&def);
    sigaddset(&def, SIGPIPE);
    sigaddset(&def, SIGCHLD);
    sigaddset(&def, SIGTERM);
    sigaddset(&def, SIGINT);
    sigaddset(&def, SIGHUP);
    posix_spawnattr_setsigmask(&at, &none);
    posix_spawnattr_setsigdefault(&at, &def);
    posix_spawnattr_setpgroup(&at, 0);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);
    pid_t pid = -1;
    extern char **environ;
    int r = posix_spawn(&pid, argv[0], &fa, &at, (char *const *)argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    if (r) {
        errno = r;
        return -1;
    }
    return pid;
}

pid_t spawn_haptic(int effect) {
    char id[8];
    snprintf(id, sizeof id, "%d", effect);
    // -f: also when "haptic feedback" is off in the system settings (it is, on this phone)
    const char *const argv[] = {CMD, "vibrator_manager", "synced", "-f", "prebaked", id, NULL};
    return spawn_argv(argv);
}

void job_prepare(struct job *j, enum action act, bool screen_on) {
    memset(j, 0, sizeof *j);
    j->act = act;
    j->screen_on = screen_on;
    j->pid = -1;
    j->haptic_pid = -1;
    for (int i = 0; i < JOB_MAX_STEPS; i++) j->rc[i] = -1;
    const char *const *main_step = NULL;
    switch (act) {
    case ACT_OCR: main_step = S_OCR; break;
    case ACT_WECHAT_SCAN: main_step = S_WECHAT_SCAN; break;
    case ACT_WECHAT_PAY: main_step = S_WECHAT_PAY; break;
    case ACT_ALIPAY_SCAN: main_step = S_ALIPAY_SCAN; break;
    case ACT_ALIPAY_PAY: main_step = S_ALIPAY_PAY; break;
    case ACT_PLAY_PAUSE: main_step = S_PLAY_PAUSE; break;
    default: return;
    }
    if (ACTIONS[act].opens_app) {
        // screen off: wake → open the page behind the lock screen → ask for unlock (fingerprint),
        // then the page shows. Screen on but locked: the same without waking; when unlocked,
        // dismiss-keyguard does nothing.
        if (!screen_on) j->steps[j->nsteps++] = S_WAKE;
        j->steps[j->nsteps++] = main_step;
        j->steps[j->nsteps++] = S_UNLOCK;
    } else {
        j->steps[j->nsteps++] = main_step;
    }
    j->active = true;
}

int job_next(struct job *j) {
    while (j->cur < j->nsteps) {
        j->pid = spawn_argv(j->steps[j->cur]);
        if (j->pid > 0) {
            j->step_deadline_ms = mono_ms() + STEP_TIMEOUT_MS;
            return 0;
        }
        logmsg("错误：无法启动 %s %s：%s", j->steps[j->cur][1], j->steps[j->cur][2], strerror(errno));
        j->failed = true;
        j->active = false;
        return -1;
    }
    j->active = false;
    return 0;
}

bool job_reap(struct job *j) {
    bool finished = false;
    int st;
    pid_t pid;
    while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
        if (pid == j->haptic_pid) {
            j->haptic_pid = -1;
            continue;
        }
        if (!j->active || pid != j->pid) continue;
        int rc = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
        j->rc[j->cur] = rc;
        j->pid = -1;
        // `cmd` exits non-zero when the service rejected the call (activity not found, …):
        // the later steps would only unlock / wake for nothing
        if (rc != 0) {
            j->failed = true;
            j->active = false;
            finished = true;
            continue;
        }
        j->cur++;
        if (j->cur >= j->nsteps) {
            j->active = false;
            finished = true;
        } else if (job_next(j) < 0) {
            finished = true;
        }
    }
    return finished;
}

void job_kill(struct job *j) {
    if (j->pid > 0) kill(-j->pid, SIGKILL);
    if (j->haptic_pid > 0) kill(-j->haptic_pid, SIGKILL);
    j->rc[j->cur < JOB_MAX_STEPS ? j->cur : JOB_MAX_STEPS - 1] = 124;
    j->failed = true;
    j->active = false;
}

void job_summary(const struct job *j, struct sb *b) {
    sb_printf(b, "%s %s，%lldms", j->failed ? "失败" : "完成", ACTIONS[j->act].label,
              (long long)(mono_ms() - j->started_ms));
    if (j->failed) {
        sb_printf(b, "（");
        for (int i = 0; i < j->nsteps; i++) {
            sb_printf(b, "%s%s %s ", i ? "，" : "", j->steps[i][1], j->steps[i][2]);
            if (j->rc[i] == -1) sb_printf(b, "未执行");
            else if (j->rc[i] == 124) sb_printf(b, "超时");
            else sb_printf(b, "退出码 %d", j->rc[i]);
        }
        sb_printf(b, "）");
    }
}
