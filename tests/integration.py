#!/usr/bin/env python3
"""Host integration test of taptapd: the real daemon code, built for Linux against a fake
libandroid (tests/fake_android.c: ALooper on epoll, fake dbtap / pocket sensors) and a fake
`cmd` that records its arguments. Checks the whole flow: screen on / off, pocket check and its
timeout, the step order of every action, failure and hang handling, busy taps, the wakelock,
pause, simulated taps and the control socket.

    ANDROID_NDK_HOME=/path/to/ndk python3 tests/integration.py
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
BIN = os.path.join(T, "taptapd")
SOCK = f"taptapd-it-{os.getpid()}"
FIFO = os.path.join(T, "tap.fifo")
POCKET = os.path.join(T, "pocket")
CMDLOG = os.path.join(T, "cmd.log")
SENSORLOG = os.path.join(T, "sensor.log")
SYS = os.path.join(T, "root")
DATA = os.path.join(T, "data")
fails = 0


def check(cond, what):
    global fails
    print(("  ok   " if cond else "  FAIL ") + what)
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
    inc = os.path.join(T, "inc", "android")
    os.makedirs(inc)
    sysinc = os.path.join(NDK, "toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include/android")
    for h in ("looper.h", "sensor.h"):
        shutil.copy(os.path.join(sysinc, h), inc)
    srcs = [os.path.join(ROOT, "src", f) for f in sorted(os.listdir(os.path.join(ROOT, "src"))) if f.endswith(".c")]
    cc = os.environ.get("CC", "cc")
    cmd = [cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
           "-Wno-nullability-completeness", "-Wno-unknown-attributes",
           "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
           "-D__INTRODUCED_IN(x)=", "-D__DEPRECATED_IN(x,...)=", "-D__REMOVED_IN(x,...)=",
           f'-DDATA_DIR="{DATA}"', f'-DSYS_ROOT="{SYS}"', f'-DCMD_PATH="{T}/cmd"', f'-DSOCK_NAME="{SOCK}"',
           "-I", os.path.join(T, "inc"), "-o", BIN, *srcs, os.path.join(ROOT, "tests", "fake_android.c")]
    subprocess.run(cmd, check=True)


def setup_fs():
    write(f"{T}/cmd", """#!/bin/sh
echo "$*" >> "$FAKE_CMD_LOG"
case "$*" in *start-activity*) [ -f "$FAKE_DIR/fail_start" ] && exit 255 ;; esac
case "$*" in *media_session*) [ -f "$FAKE_DIR/hang" ] && exec sleep 30 ;; esac
exit 0
""")
    os.chmod(f"{T}/cmd", 0o755)
    write(f"{SYS}/sys/power/wake_lock", "")
    write(f"{SYS}/sys/power/wake_unlock", "")
    write(f"{SYS}/sys/class/drm/card0-Virtual-1/dpms", "On\n")  # must be ignored
    os.makedirs(f"{SYS}/sys/class/drm/card0-DSI-1")
    os.makedirs(f"{SYS}/sys/class/backlight/panel0-backlight")
    os.mkfifo(FIFO)
    screen(True)
    pocket("5.00")


def screen(on):
    write(f"{SYS}/sys/class/drm/card0-DSI-1/dpms", "On\n" if on else "Off\n")
    write(f"{SYS}/sys/class/backlight/panel0-backlight/bl_power", "0\n" if on else "4\n")
    write(f"{SYS}/sys/class/backlight/panel0-backlight/brightness", "450\n" if on else "0\n")


def pocket(value):
    write(POCKET, value)


def env():
    e = dict(os.environ, FAKE_TAP_FIFO=FIFO, FAKE_POCKET_FILE=POCKET, FAKE_SENSOR_LOG=SENSORLOG,
             FAKE_CMD_LOG=CMDLOG, FAKE_DIR=T, ASAN_OPTIONS="detect_leaks=0")
    return e


def cli(*args):
    r = subprocess.run([BIN, *args], capture_output=True, text=True, env=env(), timeout=10)
    return r.returncode, r.stdout


def status():
    rc, out = cli("status")
    return json.loads(out)


def tap(n):
    fd = os.open(FIFO, os.O_WRONLY | os.O_NONBLOCK)
    os.write(fd, f"{n}\n".encode())
    os.close(fd)


def wait_for(pred, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        s = status()
        if pred(s):
            return s
        time.sleep(0.05)
    return status()


def done_count(s):
    return s["counts"]["executed"]


def idle(s):
    return not s["busy"]


def cmds():
    """main steps only (the haptic runs beside them)"""
    return [l for l in read(CMDLOG).splitlines() if "vibrator_manager" not in l]


def reset_logs():
    write(CMDLOG, "")
    write(SENSORLOG, "")


def main():
    build()
    setup_fs()
    daemon = subprocess.Popen([BIN, "daemon"], env=env(), stdin=subprocess.DEVNULL,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        s = wait_for(lambda s: s.get("running"), 5)
        print("start")
        check(s["running"] and s["sensor"]["wakeup"] and s["sensor"]["registered"], "running, wake-up dbtap registered")
        check(s["screen"]["node"].endswith("card0-DSI-1/dpms") and s["screen"]["on"], "DSI dpms node chosen, screen on")
        check(os.path.exists(f"{DATA}/config.conf"), "default config written")
        check("enable dbtap_v2  Wakeup" in read(SENSORLOG), "registered the wake-up variant")
        rc, _ = cli("daemon")
        check(rc == 0 and status()["pid"] == s["pid"], "second daemon exits 0, first keeps running")

        print("screen on, double tap → OCR")
        reset_logs()
        write(f"{SYS}/sys/power/wake_unlock", "")
        tap(2)
        s = wait_for(lambda s: done_count(s) == 1 and idle(s))
        check(cmds() == ["activity broadcast --user current -a io.github.capsopasme.assistant.action.OCR "
                         "-p io.github.capsopasme.assistant -f 0x10000000"], "one broadcast to Assistant")
        check("vibrator_manager synced -f prebaked 0" in read(CMDLOG), "haptic prebaked 0")
        check("完成 识别屏幕文字" in s["last"] and "亮屏" in s["last"], "log line: " + s["last"])
        check("taptapd " in read(f"{SYS}/sys/power/wake_lock"), "wakelock taken with a timeout")
        check(read(f"{SYS}/sys/power/wake_unlock").startswith("taptapd"), "wakelock released after the job")

        print("screen on, triple tap → WeChat scan (start, then dismiss-keyguard)")
        reset_logs()
        tap(3)
        s = wait_for(lambda s: done_count(s) == 2 and idle(s))
        c = cmds()
        check(len(c) == 2 and "start-activity" in c[0] and "com.tencent.mm/.plugin.scanner.ui.BaseScanUI" in c[0]
              and "-f 0x14800000" in c[0] and c[1] == "window dismiss-keyguard", f"steps {c}")

        print("screen off, double tap, not in pocket → wake, Alipay pay code, unlock")
        screen(False)
        reset_logs()
        pocket("5.00")
        tap(2)
        s = wait_for(lambda s: done_count(s) == 3 and idle(s))
        c = cmds()
        check(len(c) == 3 and c[0] == "input keyevent 224" and "FastStartActivity" in c[1]
              and "alipayss://platformapi/startapp?appId=20000056&source=shortcut" in c[1]
              and c[2] == "window dismiss-keyguard", f"steps {c}")
        sl = read(SENSORLOG)
        check("enable pocket_mode" in sl and "disable pocket_mode" in sl, "pocket sensor enabled then disabled")
        check("口袋 5.0/" in s["last"] and "息屏" in s["last"], "log line: " + s["last"])

        print("screen off, in pocket → blocked")
        reset_logs()
        pocket("0.00")
        tap(2)
        s = wait_for(lambda s: s["counts"]["pocket"] == 1 and idle(s))
        check(cmds() == [] and "vibrator" not in read(CMDLOG), "nothing run, no haptic")
        check("拦截：在口袋里" in s["last"], "log line: " + s["last"])

        print("screen off, pocket sensor silent → proceeds after the timeout")
        reset_logs()
        pocket("")
        t0 = time.time()
        tap(3)
        s = wait_for(lambda s: done_count(s) == 4 and idle(s))
        dt = time.time() - t0
        check(cmds() == ["media_session dispatch play-pause"], "play/pause, no wake / unlock")
        check(0.35 <= dt < 2.0, f"waited for the 400 ms timeout ({dt:.2f}s)")
        check("无数据" in s["last"], "log line: " + s["last"])
        check("disable pocket_mode" in read(SENSORLOG), "pocket sensor disabled after the timeout")

        print("failed launch stops the sequence")
        reset_logs()
        pocket("5")
        write(f"{T}/fail_start", "")
        tap(2)
        s = wait_for(lambda s: s["counts"]["failed"] == 1 and idle(s))
        c = cmds()
        check(len(c) == 2 and c[0] == "input keyevent 224" and "start-activity" in c[1], f"no unlock after failure {c}")
        check("失败" in s["last"] and "退出码 255" in s["last"] and "dismiss-keyguard 未执行" in s["last"], "log line: " + s["last"])
        os.unlink(f"{T}/fail_start")

        print("hung step: busy taps ignored, killed after the timeout")
        reset_logs()
        write(f"{T}/hang", "")
        tap(3)
        wait_for(lambda s: s["busy"] and "media_session" in read(CMDLOG), 3)
        tap(2)
        s = wait_for(lambda s: s["counts"]["busy"] == 1, 3)
        check(s["counts"]["busy"] == 1 and s["last"].startswith("双击"), "second tap ignored while busy")
        s = wait_for(lambda s: s["counts"]["failed"] == 2 and idle(s), 10)
        check(s["counts"]["failed"] == 2 and "超时" in s["last"] and s["last"].startswith("三击"),
              "step killed after 6 s, logged as the triple tap: " + s["last"])
        time.sleep(0.2)
        ps = subprocess.run(["pgrep", "-f", "sleep 30"], capture_output=True, text=True).stdout.split()
        check(ps == [], "hung child killed with its process group")
        os.unlink(f"{T}/hang")

        print("bindings and pause")
        rc, out = cli("set", "OFF_TRIPLE=none")
        check(rc == 0 and out.startswith("ok"), "set OFF_TRIPLE=none")
        reset_logs()
        tap(3)
        s = wait_for(lambda s: s["counts"]["unbound"] == 1)
        check("未绑定" in s["last"] and cmds() == [], "unbound tap does nothing")
        rc, out = cli("set", "OFF_DOUBLE=ocr")
        check(rc == 2 and "息屏" in out, "OCR refused for screen off: " + out.strip())
        rc, out = cli("set", "ON_DOUBLE=none", "ON_TRIPLE=none", "OFF_DOUBLE=none")
        s = status()
        check(not s["sensor"]["registered"], "all none → sensor unregistered")
        check(read(SENSORLOG).strip().endswith("disable dbtap_v2  Wakeup"), "dbtap disabled")
        cli("set", "ON_DOUBLE=ocr", "OFF_DOUBLE=wechat_pay")
        check(status()["sensor"]["registered"], "registered again")
        rc, out = cli("toggle")
        s = status()
        check("已暂停" in out and not s["sensor"]["registered"] and s["config"]["ENABLED"] == 0, "toggle → paused")
        reset_logs()
        tap(2)
        time.sleep(0.3)
        check(cmds() == [] and status()["counts"]["double"] == s["counts"]["double"], "taps while paused never arrive")
        rc, out = cli("toggle")
        check("已恢复" in out and status()["sensor"]["registered"], "toggle → resumed")

        print("simulated tap after a delay, WeChat pay code from screen off")
        reset_logs()
        rc, out = cli("sim", "2", "1")
        check(rc == 0 and out.strip() == "ok", "sim accepted")
        time.sleep(0.5)
        check(cmds() == [], "not yet")
        s = wait_for(lambda s: "模拟" in s["last"] and idle(s), 3)
        c = cmds()
        check(len(c) == 3 and "WalletOfflineCoinPurseUI" in c[1] and "--ei key_entry_scene 2" in c[1], f"steps {c}")

        print("test command")
        screen(True)
        reset_logs()
        rc, out = cli("test", "alipay_scan")
        s = wait_for(lambda s: "试用" in s["last"] and idle(s))
        c = cmds()
        check(rc == 0 and len(c) == 2 and "-p com.eg.android.AlipayGphone" in c[0]
              and "alipays://platformapi/startapp?saId=10000007" in c[0], f"steps {c}")
        screen(False)
        rc, out = cli("test", "ocr")
        check(rc == 2 and "息屏" in out, "test ocr refused with the screen off")
        rc, out = cli("test", "bogus")
        check(rc == 2, "unknown action refused")

        print("log and config files")
        rc, out = cli("log", "3")
        check(rc == 0 and len(out.splitlines()) == 3, "log 3 → 3 lines")
        conf = read(f"{DATA}/config.conf")
        check("OFF_DOUBLE=wechat_pay" in conf and "ENABLED=1" in conf, "config persisted")
        rc, out = cli("get")
        check(json.loads(out)["OFF_DOUBLE"] == "wechat_pay", "get → JSON")

        print("quit")
        write(f"{SYS}/sys/power/wake_unlock", "")
        rc, out = cli("quit")
        daemon.wait(5)
        check(daemon.returncode == 0, "daemon exited 0")
        rc, out = cli("status")
        check(rc == 1 and json.loads(out)["running"] is False, "status after quit: not running, config shown")
    finally:
        if daemon.poll() is None:
            daemon.kill()
        out = daemon.stdout.read()
        if "ERROR" in out or "runtime error" in out:
            print(out)
            check(False, "sanitizer clean")
        print("--- daemon log ---")
        print(read(f"{DATA}/taptap.log"))
        shutil.rmtree(T, ignore_errors=True)
    if fails:
        sys.exit(f"{fails} failed")
    print("integration: ok")


main()
