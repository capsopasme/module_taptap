#!/usr/bin/env python3
"""module/service.sh with the real daemon (the host build and fake libandroid of integration.py):
single-instance guard, a daemon that is still starting, replacing a stuck or outdated daemon,
signal handling and PID-file ownership. Run as root, like integration.py.

    ANDROID_NDK_HOME=/path/to/ndk python3 tests/supervisor.py

The shell is /bin/sh (dash here, mksh on the phone); the signal and trap semantics used are POSIX.
"""
import os
import shutil
import signal
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import integration as I  # noqa: E402  (also provides build() and the fake system)

T, BIN = I.T, I.BIN
SVC = f"{T}/modules/taptap/service.sh"
PIDFILE = "/dev/taptap_svc.pid"
NOMGR = f"{T}/no_mgr"
procs = []


def sup_env():
    e = I.env()
    e["PATH"] = f"{T}/shim:" + e["PATH"]
    e["FAKE_NO_MGR_FILE"] = NOMGR
    return e


def start_sup():
    p = subprocess.Popen(["sh", SVC], env=sup_env(), stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, start_new_session=True)
    procs.append(p)
    return p


def run_sup(timeout):
    """a second service.sh: returns (exit code or None if it is still running, seconds)"""
    t0 = time.time()
    p = start_sup()
    try:
        p.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        return None, time.time() - t0
    return p.returncode, time.time() - t0


def cli(*a):
    r = subprocess.run([BIN, *a], capture_output=True, text=True, env=sup_env(), timeout=20)
    return r.returncode, r.stdout + r.stderr


def pgrep(pattern):
    out = subprocess.run(["pgrep", "-f", pattern], capture_output=True, text=True).stdout.split()
    return [int(x) for x in out]


def daemon_pids():
    return pgrep(f"^{BIN} daemon")


def wait_until(pred, timeout):
    end = time.time() + timeout
    while time.time() < end:
        if pred():
            return True
        time.sleep(0.1)
    return pred()


def pingable():
    return cli("ping")[0] == 0


def pidfile():
    return I.read(PIDFILE).strip()


def reset():
    for p in procs:
        if p.poll() is None:
            p.kill()
        try:
            p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pass
    procs.clear()
    subprocess.run(["pkill", "-9", "-f", T], capture_output=True)
    time.sleep(0.2)
    for f in (PIDFILE, NOMGR, f"{T}/modules/taptap/disable"):
        if os.path.exists(f):
            os.remove(f)


def healthy():
    """a supervisor with a daemon that answers"""
    sup = start_sup()
    ok = wait_until(pingable, 15)
    I.check(ok and pidfile() == str(sup.pid), "supervisor and daemon are up, PID file holds the supervisor")
    return sup


def main():
    I.build()
    I.setup_fs()
    os.makedirs(f"{T}/shim")
    I.write(f"{T}/shim/getprop", "#!/bin/sh\necho 1\n")
    I.write(f"{T}/shim/log", "#!/bin/sh\nexit 0\n")
    for n in ("getprop", "log"):
        os.chmod(f"{T}/shim/{n}", 0o755)
    shutil.copy(f"{I.ROOT}/module/service.sh", SVC)
    reset()
    try:
        print("a second service.sh leaves a healthy daemon alone")
        sup = healthy()
        d0 = daemon_pids()
        rc, took = run_sup(8)
        I.check(rc == 0 and took < 4, f"it exits 0 at once ({rc}, {took:.1f} s)")
        I.check(daemon_pids() == d0 and sup.poll() is None and pidfile() == str(sup.pid) and pingable(),
                "same daemon, same supervisor, PID file intact")

        print("a short-lived CLI call of the same name is not taken for the daemon")
        reset()
        sup = healthy()
        d0 = daemon_pids()
        os.makedirs(f"{T}/lookalike")
        shutil.copy("/bin/sleep", f"{T}/lookalike/taptapd")
        la = subprocess.Popen([f"{T}/lookalike/taptapd", "60"], start_new_session=True)
        procs.append(la)
        os.remove(f"{T}/lookalike/taptapd")  # its exe now reads "(deleted)", like a CLI of a replaced binary
        rc, took = run_sup(8)
        I.check(rc == 0 and daemon_pids() == d0 and sup.poll() is None, f"the healthy daemon is not replaced ({rc}, {took:.1f} s)")

        print("an exiting supervisor removes its own PID file only")
        reset()
        sup = healthy()
        I.write(PIDFILE, "99999\n")  # another supervisor has taken over
        cli("quit")
        I.check(wait_until(lambda: sup.poll() is not None, 5) and sup.returncode == 0, "the supervisor exits 0 after quit")
        I.check(pidfile() == "99999", "and leaves the other one's PID file alone")

        print("SIGTERM stops the supervisor (it must not restart the daemon)")
        reset()
        sup = healthy()
        d = daemon_pids()
        sup.send_signal(signal.SIGTERM)
        for pid in d:
            os.kill(pid, signal.SIGKILL)  # the supervisor notices TERM when its child returns
        I.check(wait_until(lambda: sup.poll() is not None, 4), "the supervisor is gone")
        time.sleep(3)
        I.check(daemon_pids() == [], "nobody restarted the daemon")
        I.check(pidfile() == "", "PID file removed")

        print("a daemon that is still waiting for sensorservice")
        reset()
        I.write(NOMGR, "")
        sup = start_sup()
        time.sleep(1.0)
        t0 = time.time()
        rc, out = cli("ping")
        I.check(rc == 0 and time.time() - t0 < 1.5, f"answers ping while starting ({rc}, {time.time() - t0:.1f} s): {out.strip()}")
        rc, out = cli("status")
        I.check('"running":false' in out.replace(" ", "") and '"starting":true' in out.replace(" ", ""), "status says it is starting: " + out.strip()[:80])
        d0 = daemon_pids()
        rc, took = run_sup(8)
        I.check(rc == 0 and took < 4 and daemon_pids() == d0 and pidfile() == str(sup.pid) and sup.poll() is None,
                f"a second service.sh does nothing ({rc}, {took:.1f} s)")
        t0 = time.time()
        cli("quit")
        I.check(wait_until(lambda: sup.poll() is not None, 4) and sup.returncode == 0, f"quit works during startup ({time.time() - t0:.1f} s)")
        I.check(daemon_pids() == [] and pidfile() == "", "no daemon left, PID file removed")

        print("the daemon alone, still starting: SIGTERM, and rc 75 when sensorservice never comes")
        reset()
        I.write(NOMGR, "")
        d = subprocess.Popen([BIN, "daemon"], env=sup_env(), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs.append(d)
        time.sleep(0.6)
        t0 = time.time()
        d.send_signal(signal.SIGTERM)
        try:
            d.wait(timeout=3)
        except subprocess.TimeoutExpired:
            pass
        I.check(d.poll() == 0 and time.time() - t0 < 1.5, f"SIGTERM → exit 0 ({d.poll()}, {time.time() - t0:.1f} s)")
        d = subprocess.Popen([BIN, "daemon"], env=sup_env(), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs.append(d)
        try:
            d.wait(timeout=15)
        except subprocess.TimeoutExpired:
            pass
        I.check(d.poll() == 75, f"no sensorservice → exit 75 ({d.poll()})")

        print("an outdated binary is replaced")
        reset()
        sup = healthy()
        d0 = daemon_pids()
        bin_ = BIN
        os.rename(bin_, bin_ + ".old")
        shutil.copy(bin_ + ".old", bin_)
        os.remove(bin_ + ".old")  # the running daemon's exe is now "(deleted)"
        sup2 = start_sup()
        ok = wait_until(lambda: sup.poll() is not None and daemon_pids() not in ([], d0) and pingable(), 20)
        I.check(ok, "old supervisor and daemon replaced by new ones that answer")
        I.check(sup2.poll() is None and pidfile() == str(sup2.pid), "the new supervisor owns the PID file")

        print("a daemon that hangs is replaced")
        reset()
        sup = healthy()
        d0 = daemon_pids()
        for pid in d0:
            os.kill(pid, signal.SIGSTOP)  # alive but not answering
        sup2 = start_sup()
        ok = wait_until(lambda: not (set(d0) & set(daemon_pids())) and daemon_pids() != [] and pingable(), 25)
        I.check(ok, "the hung daemon is killed, a new one answers")
        I.check(sup.poll() is not None and sup2.poll() is None and pidfile() == str(sup2.pid), "old supervisor gone, new one owns the PID file")
    finally:
        reset()
        shutil.rmtree(T, ignore_errors=True)
    print(f"\nsupervisor: {'ok' if not I.fails else str(I.fails) + ' FAILED'}")
    return 1 if I.fails else 0


if __name__ == "__main__":
    sys.exit(main())
