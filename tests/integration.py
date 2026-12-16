#!/usr/bin/env python3
"""Host integration test of taptapd: the real daemon code, built for Linux with ASan / UBSan,
loading a fake libandroid.so (tests/fake_android.c: ALooper on epoll, fake dbtap and pocket
sensors) through dlopen, with a fake `cmd` that records its arguments. Checks the whole flow:
screen on / off / locked, pocket check and its timeout, the steps of every action, app actions,
failure and hang handling, busy taps, stale taps of the non-wakeup sensor, the wakelock, pause,
simulated taps, module.prop, quiet hours and the control socket.

    ANDROID_NDK_HOME=/path/to/ndk python3 tests/integration.py       (as root: the daemon needs it)
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NDK = os.environ.get("ANDROID_NDK_HOME") or os.environ.get("ANDROID_NDK_ROOT")
if not NDK:
    sys.exit("set ANDROID_NDK_HOME (for <android/sensor.h>)")

T = tempfile.mkdtemp(prefix="taptap-it-")
BIN = f"{T}/modules/taptap/bin/taptapd"
PROP = f"{T}/modules/taptap/module.prop"
SOCK = f"taptapd-it-{os.getpid()}"
FIFO, POCKET, CMDLOG, SENSORLOG, AGE = (f"{T}/{n}" for n in ("tap.fifo", "pocket", "cmd.log", "sensor.log", "age"))
SYS, DATA = f"{T}/root", f"{T}/data"
HANG = "sleep 37"  # the fake cmd hangs in this; nothing may be left of it
HANG_HAPTIC = "sleep 38"  # ... and the fake vibrator in this
fails = 0


def check(cond, what):
    global fails
    print(("  ok   " if cond else "  FAIL ") + what, flush=True)
    if not cond:
        fails += 1


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)


def read(path):
    try:
        with open(path) as f:
            return f.read()
    except FileNotFoundError:
        return ""


def build():
    inc = f"{T}/inc/android"
    os.makedirs(inc)
    sysinc = f"{NDK}/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include/android"
    for h in ("looper.h", "sensor.h"):
        shutil.copy(f"{sysinc}/{h}", inc)
    cc = os.environ.get("CC", "cc")
    common = ["-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-format-truncation",
              "-Wno-nullability-completeness", "-Wno-unknown-attributes",
              "-D__INTRODUCED_IN(x)=", "-D__DEPRECATED_IN(x,...)=", "-D__REMOVED_IN(x,...)=", "-I", f"{T}/inc"]
    os.makedirs(f"{T}/lib")
    subprocess.run([cc, *common, "-shared", "-fPIC", "-o", f"{T}/lib/libandroid.so", f"{ROOT}/tests/fake_android.c"], check=True)
    os.makedirs(os.path.dirname(BIN))
    subprocess.run([cc, *common, "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    f'-DDATA_DIR="{DATA}"', f'-DSYS_ROOT="{SYS}"', f'-DCMD_BIN="{T}/cmd"', f'-DSOCK_NAME="{SOCK}"',
                    f'-DMODULES_DIR="{T}/modules"', "-DSTARTUP_STEP_MS=200", "-DSTARTUP_TRIES=10", "-o", BIN, os.environ.get("TAPTAP_SRC", f"{ROOT}/src/taptapd.c"), "-ldl"], check=True)


def setup_fs():
    write(f"{T}/cmd", f"""#!/bin/sh
echo "$*" >> "$FAKE_CMD_LOG"
case "$*" in *start-activity*) [ -f "$FAKE_DIR/fail_start" ] && exit 255 ;; esac
case "$*" in *dismiss-keyguard*) [ -f "$FAKE_DIR/fail_unlock" ] && exit 3 ;; esac
case "$*" in *media_session*) [ -f "$FAKE_DIR/hang" ] && exec {HANG} ;; esac
case "$*" in *vibrator_manager*) [ -f "$FAKE_DIR/hang_haptic" ] && exec {HANG_HAPTIC} ;; esac
exit 0
""")
    os.chmod(f"{T}/cmd", 0o755)
    write(PROP, "id=taptap\nname=TapTap\nversion=v2.0.0\nversionCode=20000\nauthor=x\ndescription=old\n")
    write(f"{SYS}/sys/power/wake_lock", "")
    write(f"{SYS}/sys/power/wake_unlock", "")
    write(f"{SYS}/sys/class/drm/card0-Virtual-1/dpms", "On\n")  # must be ignored
    os.makedirs(f"{SYS}/sys/class/drm/card0-DSI-1")
    os.makedirs(f"{SYS}/sys/class/backlight/panel0-backlight")
    os.mkfifo(FIFO)
    screen(True)
    pocket("5.00")
    write(AGE, "0")


def screen(on):
    write(f"{SYS}/sys/class/drm/card0-DSI-1/dpms", "On\n" if on else "Off\n")
    write(f"{SYS}/sys/class/backlight/panel0-backlight/bl_power", "0\n" if on else "4\n")
    write(f"{SYS}/sys/class/backlight/panel0-backlight/brightness", "450\n" if on else "0\n")


def pocket(v):
    write(POCKET, v)


def env():
    return dict(os.environ, FAKE_TAP_FIFO=FIFO, FAKE_POCKET_FILE=POCKET, FAKE_SENSOR_LOG=SENSORLOG, FAKE_CMD_LOG=CMDLOG,
                FAKE_DIR=T, FAKE_AGE_FILE=AGE, LD_LIBRARY_PATH=f"{T}/lib", ASAN_OPTIONS="detect_leaks=0")


def cli(*a):
    r = subprocess.run([BIN, *a], capture_output=True, text=True, env=env(), timeout=15)
    return r.returncode, r.stdout + r.stderr


def status():
    _, out = cli("status")
    return json.loads(out.strip().splitlines()[-1])


def tap(n):
    fd = os.open(FIFO, os.O_WRONLY | os.O_NONBLOCK)
    os.write(fd, f"{n}\n".encode())
    os.close(fd)


def wait_for(pred, timeout=6.0):
    end = time.time() + timeout
    while time.time() < end:
        s = status()
        if pred(s):
            return s
        time.sleep(0.05)
    return status()


def cmds():
    """main steps only (the haptic runs beside them)"""
    return [l for l in read(CMDLOG).splitlines() if "vibrator_manager" not in l]


def reset():
    write(CMDLOG, "")
    write(SENSORLOG, "")


def idle(s):
    return not s["busy"]


def executed(n):
    return lambda s: s["counts"]["executed"] == n and idle(s)


_exp = [0]


def nx(extra=1):
    """the executed counter after `extra` more successful actions (the checks need not renumber)"""
    _exp[0] += extra
    return _exp[0]


def description():
    return [l for l in read(PROP).splitlines() if l.startswith("description=")][0]


def main():
    build()
    setup_fs()
    d = subprocess.Popen([BIN, "daemon"], env=env(), stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True)
    try:
        s = wait_for(lambda s: s.get("running"), 10)
        print("start")
        check(s["running"] and s["sensor"]["mode"] == "wakeup" and s["sensor"]["registered"], "running, wake-up dbtap registered")
        check(s["screen"]["node"].endswith("card0-DSI-1/dpms") and s["screen"]["on"], "DSI dpms node chosen (not the virtual ones), screen on")
        check("enable dbtap_v2  Wakeup" in read(SENSORLOG), "registered the wake-up variant")
        check(os.stat(f"{DATA}/config.conf").st_mode & 0o777 == 0o600, "default config written, 0600")
        check("✅ 亮屏 双击·识别屏幕文字 三击·微信扫一扫 ｜ 息屏 双击·支付宝付款码 三击·播放/暂停" in description()
              and "传感器中枢识别" in description(), "module.prop description rewritten: " + description())
        rc, _ = cli("daemon")
        check(rc == 0 and status()["pid"] == s["pid"], "second daemon exits 0, first keeps running")

        print("a v1 config file loads unchanged")
        write(f"{DATA}/config.conf", "# v1\nENABLED=1\nON_DOUBLE=ocr\nON_TRIPLE=wechat_scan\nOFF_DOUBLE=alipay_pay\nOFF_TRIPLE=play_pause\n"
              "HAPTIC=1\nHAPTIC_EFFECT=0\nTOUCH_CHECK=1\nTOUCH_DEBOUNCE_MS=1000\nPOCKET_CHECK=1\nPOCKET_TIMEOUT_MS=400\nLOG=1\n")
        rc, _ = cli("reload")
        _, out = cli("get")
        j = json.loads(out.strip().splitlines()[0])
        check(rc == 0 and j["ON_DOUBLE"] == "ocr" and j["LOG_PERSIST"] == 0 and j["QUIET_HOURS"] == "none", "old keys kept, new keys at their defaults")

        print("screen on, double tap → OCR")
        reset()
        write(f"{SYS}/sys/power/wake_unlock", "")
        tap(2)
        s = wait_for(executed(nx()))
        check(cmds() == ["activity broadcast --user current -a io.github.capsopasme.assistant.action.OCR "
                         "-p io.github.capsopasme.assistant -f 0x10000000"], "one broadcast to Assistant")
        check("vibrator_manager synced -f prebaked 0" in read(CMDLOG), "haptic prebaked 0")
        check("完成 识别屏幕文字" in s["last"] and "亮屏" in s["last"] and "事件延迟" in s["last"], "log line: " + s["last"])
        check("taptapd " in read(f"{SYS}/sys/power/wake_lock"), "wakelock taken with a timeout")
        check(read(f"{SYS}/sys/power/wake_unlock").startswith("taptapd"), "wakelock released after the job")

        print("screen on, triple tap → WeChat scan, then dismiss-keyguard (the screen may be on at the lock screen)")
        reset()
        tap(3)
        s = wait_for(executed(nx()))
        c = cmds()
        check(len(c) == 2 and "start-activity" in c[0] and "com.tencent.mm/.plugin.scanner.ui.BaseScanUI" in c[0] and "-f 0x14800000" in c[0]
              and c[1] == "window dismiss-keyguard", f"steps {c}")
        cli("set", "OFF_UNLOCK=wake_only")
        reset()
        tap(3)
        s = wait_for(executed(nx()))
        check(len(cmds()) == 1 and "start-activity" in cmds()[0], "OFF_UNLOCK=wake_only: no unlock step on the lock screen either")
        cli("set", "OFF_UNLOCK=unlock_first")
        reset()
        tap(3)
        s = wait_for(executed(nx()))
        c = cmds()
        check(len(c) == 2 and c[0] == "window dismiss-keyguard" and "start-activity" in c[1], f"unlock_first: unlock, then start {c}")
        cli("set", "OFF_UNLOCK=preload")
        write(f"{T}/fail_unlock", "")
        reset()
        n0 = status()["counts"]
        tap(3)
        s = wait_for(lambda s: s["counts"]["executed"] == n0["executed"] + 1 and idle(s))
        check(s["counts"]["failed"] == n0["failed"] and "完成" in s["last"] and "请求解锁退出码 3，已忽略" in s["last"],
              "preload: a failing dismiss-keyguard does not make the action fail: " + s["last"])
        cli("set", "OFF_UNLOCK=unlock_first")
        reset()
        tap(3)
        s = wait_for(lambda s: s["counts"]["failed"] == n0["failed"] + 1 and idle(s))
        check(len(cmds()) == 1 and "失败" in s["last"], "unlock_first: it is a failure, and the app is not started: " + s["last"])
        os.remove(f"{T}/fail_unlock")
        cli("set", "OFF_UNLOCK=preload")
        s = wait_for(idle)
        nx()  # the preload action that ignored its failing unlock

        print("screen off, double tap, not in pocket → wake, Alipay pay code, unlock")
        screen(False)
        reset()
        tap(2)
        s = wait_for(executed(nx()))
        c = cmds()
        check(len(c) == 3 and c[0] == "input keyevent 224" and "FastStartActivity" in c[1]
              and "alipayss://platformapi/startapp?appId=20000056&source=shortcut" in c[1] and c[2] == "window dismiss-keyguard", f"steps {c}")
        sl = read(SENSORLOG)
        check("enable pocket_mode" in sl and "disable pocket_mode" in sl, "pocket sensor enabled then disabled")
        check("口袋 5.0/" in s["last"] and "息屏" in s["last"], "log line: " + s["last"])

        print("screen off, in pocket → blocked")
        reset()
        pocket("0.00")
        tap(2)
        s = wait_for(lambda s: s["counts"]["pocket"] == 1 and idle(s))
        check(cmds() == [] and "vibrator" not in read(CMDLOG), "nothing run, no haptic")
        check("拦截：在口袋里" in s["last"], "log line: " + s["last"])

        print("screen off, pocket sensor silent → proceeds after the timeout")
        reset()
        pocket("")
        t0 = time.time()
        tap(3)
        s = wait_for(executed(nx()))
        check(cmds() == ["media_session dispatch play-pause"], "play/pause, no wake / unlock")
        check(0.3 < time.time() - t0 < 1.5 and "无数据" in s["last"], f"after ~400 ms: {s['last']}")
        pocket("5.00")

        print("AOD is not looked at: a leftover doze node changes nothing")
        write(f"{SYS}/sys/class/mi_display/disp-DSI-0/doze_brightness", "1\n")
        screen(True)
        check(status()["screen"]["on"], "dpms On / bl_power 0 is on, whatever doze_brightness says")

        print("pause, simulated tap, test command")
        rc, out = cli("toggle")
        check(status()["config"]["ENABLED"] == 0 and status()["sensor"]["mode"] == "paused", "paused: sensor unregistered")
        check("暂停" in description(), "module.prop says paused")
        reset()
        tap(2)  # lost: the sensor is unregistered
        time.sleep(0.4)
        check(cmds() == [], "tap while paused does nothing")
        cli("toggle")
        check(status()["sensor"]["mode"] == "wakeup", "resumed")
        screen(False)
        reset()
        rc, out = cli("sim", "3", "1")
        s = wait_for(executed(nx()), 8)
        check(cmds() == ["media_session dispatch play-pause"] and "模拟" in s["last"], "sim 3 after 1 s: " + s["last"])
        rc, out = cli("test", "ocr")
        check(rc == 2 and "息屏" in out, "test ocr refused with the screen off")
        screen(True)
        reset()
        rc, out = cli("test", "alipay_scan")
        s = wait_for(executed(nx()))
        check(rc == 0 and "alipay" in " ".join(cmds()).lower(), "test alipay_scan")

        print("no screen-off binding → non-wakeup sensor; its stale taps are dropped")
        cli("set", "OFF_DOUBLE=none", "OFF_TRIPLE=none")
        s = wait_for(lambda s: s["sensor"]["mode"] == "non_wakeup", 3)
        sl = read(SENSORLOG)
        check(s["sensor"]["mode"] == "non_wakeup" and "disable dbtap_v2  Wakeup" in sl and "enable dbtap_v2  Non-wakeup" in sl,
              "switched: disable Wakeup, enable Non-wakeup")
        check("亮屏专用非唤醒" in description(), "module.prop says non-wakeup")
        reset()
        write(AGE, "60000")  # the hub held this tap for a minute while the phone slept
        tap(2)
        s = wait_for(lambda s: s["counts"]["stale"] == 1, 4)
        check(s["counts"]["stale"] == 1 and s["counts"]["executed"] == _exp[0] and cmds() == [], "a 60 s old tap is ignored")
        _, out = cli("log", "3")
        check("过期的敲击事件（60000ms 前产生）" in out and "忽略" in out, "and logged")
        write(AGE, "700")  # slow but plausible: still counts
        tap(2)
        s = wait_for(executed(nx()))
        check(len(cmds()) == 1 and "事件延迟 7" in s["last"], "a 700 ms old tap still runs: " + s["last"])
        write(AGE, "0")
        screen(False)
        reset()
        tap(2)
        s = wait_for(lambda s: s["counts"]["unbound"] >= 1, 3)
        check(s["counts"]["unbound"] >= 1 and cmds() == [], "off-screen tap with no off binding: '未绑定'")
        screen(True)
        cli("set", "OFF_DOUBLE=alipay_pay", "OFF_TRIPLE=play_pause")
        s = wait_for(lambda s: s["sensor"]["mode"] == "wakeup", 3)
        check(s["sensor"]["mode"] == "wakeup", "binding an off slot again returns to the wake-up sensor")
        reset()
        write(AGE, "60000")
        tap(2)
        s = wait_for(executed(nx()), 3)
        check(s["counts"]["executed"] == _exp[0], "wake-up events are never filtered")
        write(AGE, "0")

        print("event timestamps: unknown or slightly in the future")
        cli("set", "OFF_DOUBLE=none", "OFF_TRIPLE=none")
        wait_for(lambda s: s["sensor"]["mode"] == "non_wakeup", 3)
        reset()
        write(AGE, "zero")  # no timestamp at all: its age is unknown, not "since boot"
        tap(2)
        s = wait_for(executed(nx()))
        check(len(cmds()) == 1 and s["counts"]["stale"] == 1 and "事件延迟" not in s["last"], "no timestamp: not dropped, no latency shown: " + s["last"])
        reset()
        write(AGE, "-30")  # the hub clock a little ahead of ours
        tap(2)
        s = wait_for(executed(nx()))
        check(len(cmds()) == 1 and "事件延迟 0ms" in s["last"], "a negative age is shown as 0 ms: " + s["last"])
        write(AGE, "0")
        cli("set", "OFF_DOUBLE=alipay_pay", "OFF_TRIPLE=play_pause")
        wait_for(lambda s: s["sensor"]["mode"] == "wakeup", 3)

        print("quiet hours")
        start = time.strftime("%H:%M", time.localtime(time.time() - 3600))
        end = time.strftime("%H:%M", time.localtime(time.time() + 3600))
        cli("set", f"QUIET_HOURS={start}-{end}")
        s = wait_for(lambda s: s["quiet_active"], 3)
        check(s["quiet_active"] and s["sensor"]["mode"] == "quiet" and not s["sensor"]["registered"], "inside the window: sensor unregistered")
        check("夜间休眠中" in description(), "module.prop: " + description())
        cli("toggle")  # paused inside the window: no reason to wake the phone at its edges
        s = wait_for(lambda s: s["sensor"]["mode"] == "paused", 3)
        check(not s["quiet_active"] and not s["quiet_timer_armed"], "paused: no alarm armed")
        cli("toggle")
        s = wait_for(lambda s: s["quiet_active"], 3)
        check(s["quiet_active"] and s["quiet_timer_armed"], "resumed: alarm armed again")
        cli("set", "QUIET_HOURS=none")
        s = wait_for(lambda s: not s["quiet_active"], 3)
        check(s["sensor"]["registered"] and s["sensor"]["mode"] == "wakeup" and not s["quiet_timer_armed"], "window removed: registered again, no alarm")

        print("app actions")
        rc, out = cli("set", "ON_DOUBLE=app:com.tencent.mm/.ui.LauncherUI@999")
        check(rc == 0, "bind a dual app")
        reset()
        tap(2)
        s = wait_for(executed(nx()))
        check(cmds()[0] == "activity start-activity --user 999 -a android.intent.action.MAIN -c android.intent.category.LAUNCHER "
                           "-n com.tencent.mm/.ui.LauncherUI -f 0x10200000" and cmds()[-1] == "window dismiss-keyguard", f"steps {cmds()}")
        rc, out = cli("set", "ON_TRIPLE=app:com.a.b;reboot")
        check(rc != 0 and status()["config"]["ON_TRIPLE"] == "wechat_scan", "an injection-like spec is refused and nothing changes")
        cli("set", "ON_DOUBLE=ocr")

        print("failed start, hung step, busy tap")
        write(f"{T}/fail_start", "")
        reset()
        n0 = status()["counts"]["failed"]
        tap(3)
        s = wait_for(lambda s: s["counts"]["failed"] == n0 + 1 and idle(s))
        c = cmds()
        check("退出码 255" in s["last"] and "dismiss-keyguard 未执行" in s["last"] and len(c) == 1, "start failed: the unlock step is skipped: " + s["last"])
        os.remove(f"{T}/fail_start")
        screen(False)
        write(f"{T}/hang", "")
        reset()
        n0 = status()["counts"]["failed"]
        t0 = time.time()
        tap(3)
        time.sleep(0.8)
        tap(2)  # while the first is hung
        s = wait_for(lambda s: s["counts"]["failed"] == n0 + 1 and idle(s), 12)
        check(s["counts"]["busy"] >= 1, "a tap during the hung job is counted busy")
        check("超时" in s["last"] and 5.5 < time.time() - t0 < 9, f"hung step killed after ~6 s: {s['last']} ({time.time() - t0:.1f} s)")
        os.remove(f"{T}/hang")
        time.sleep(0.3)
        orphans = subprocess.run(["pgrep", "-f", HANG], capture_output=True).stdout.strip()
        check(orphans == b"", "the hung step's whole process group is gone")
        screen(True)

        print("a hung vibration is ended when the next action starts")
        write(f"{T}/hang_haptic", "")
        reset()
        tap(2)
        wait_for(executed(nx()))
        tap(2)
        wait_for(executed(nx()))
        alive = subprocess.run(["pgrep", "-fc", HANG_HAPTIC], capture_output=True, text=True).stdout.strip()
        check(alive == "1", f"only the newest vibration is still running ({alive})")
        time.sleep(4.5)
        alive = subprocess.run(["pgrep", "-fc", HANG_HAPTIC], capture_output=True, text=True).stdout.strip()
        check(alive == "0", f"and its own timeout ends that one too ({alive})")
        os.remove(f"{T}/hang_haptic")

        print("config writes from several processes at once")
        lost = 0
        for r in range(15):
            kvs = [("TOUCH_DEBOUNCE_MS", str(100 + r)), ("POCKET_TIMEOUT_MS", str(100 + r)), ("HAPTIC_EFFECT", str(r + 1)),
                   ("HAPTIC", str(r % 2)), ("TOUCH_CHECK", str((r + 1) % 2)), ("POCKET_CHECK", str(r % 2))]
            ps = [subprocess.Popen([BIN, "set", f"{k}={v}"], env=env(), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                  for k, v in kvs]
            rcs = [p.wait(timeout=30) for p in ps]
            _, out = cli("get")
            j = json.loads(out.strip().splitlines()[0])
            if any(rc != 0 for rc in rcs) or any(str(j[k]) != v for k, v in kvs):
                lost += 1
        check(lost == 0, f"6 simultaneous `set` x 15 rounds: {lost} rounds lost an update or failed")
        check(not os.path.exists(f"{DATA}/config.conf.tmp"), "no temporary file left behind")
        cli("set", "HAPTIC=1", "TOUCH_CHECK=1", "POCKET_CHECK=1", "HAPTIC_EFFECT=0", "TOUCH_DEBOUNCE_MS=1000", "POCKET_TIMEOUT_MS=400")

        print("log ring and flash")
        _, out = cli("log", "5")
        check(len(out.strip().splitlines()) == 5, "log 5 gives 5 lines")
        check(not os.path.exists(f"{DATA}/taptap.log"), "no log file on flash by default")
        cli("set", "LOG_PERSIST=1")
        tap(2)
        time.sleep(0.8)
        wait_for(idle)
        check(os.path.exists(f"{DATA}/taptap.log"), "LOG_PERSIST=1 writes the file")
        cli("set", "LOG_PERSIST=0")
        cli("log-clear")
        check(not os.path.exists(f"{DATA}/taptap.log") or os.path.getsize(f"{DATA}/taptap.log") == 0, "log-clear empties it")
        _, out = cli("log")
        check(out.strip() == "", "and the ring")
        cli("set", "ON_DOUBLE=ocr")

        print("quit")
        rc, out = cli("quit")
        d.wait(timeout=8)
        check(d.returncode == 0, "quit → exit 0")
        _, out = cli("status")
        check('"running":false' in out.replace(" ", ""), "status after quit reports running:false (from the config file)")
        output = d.stdout.read()
        check("ERROR" not in output and "runtime error" not in output, "no sanitizer output")
        if "ERROR" in output or "runtime error" in output:
            print(output)
    finally:
        if d.poll() is None:
            d.kill()
        shutil.rmtree(T, ignore_errors=True)
    print(f"\nintegration: {'ok' if not fails else str(fails) + ' FAILED'}")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
