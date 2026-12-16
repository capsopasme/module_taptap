#!/system/bin/sh
# Supervises taptapd with single-instance protection (tmpfs PID file, zero flash writes),
# soft-reboot resilience, and exponential backoff on transient sensorservice restarts.
#
# Exit codes of `taptapd daemon`:
#   0  = clean quit (or already running) -> stop
#   2  = confirmed hardware lacks xiaomi.sensor.dbtap -> stop
#   75 = sensorservice disconnected / soft-reboot warming up -> exponential backoff retry
#   *  = unexpected crash -> retry with backoff, stop after 3 rapid crashes within 60s
MODDIR=${0%/*}
PIDFILE=/dev/taptap_svc.pid
BIN="$MODDIR/bin/taptapd"

# Wait for Android boot completion (already 1 during soft-reboot / hot-start)
until [ "$(getprop sys.boot_completed)" = "1" ]; do sleep 2; done

# pid of the running `taptapd daemon`. Not `pidof | head -1`: short-lived CLI calls of the same
# binary (WebUI polling `taptapd status`) have the same name.
daemon_pid() {
  for p in $(pidof taptapd 2>/dev/null); do
    case $(tr '\0' ' ' <"/proc/$p/cmdline" 2>/dev/null) in
      *" daemon "*)
        echo "$p"
        return 0
        ;;
    esac
  done
  return 1
}

# Removes the PID file only if it still names this shell: a replaced supervisor must not delete
# the file of the one that took over.
own_pidfile_cleanup() {
  if [ "$(cat "$PIDFILE" 2>/dev/null)" = "$$" ]; then
    rm -f "$PIDFILE"
  fi
}

# Gets rid of an old supervisor and its daemon. SIGTERM reaches a shell only when its foreground
# child returns, so the daemon is asked to quit as well; whatever does not react in 3 s is killed.
stop_old() {
  kill "$1" 2>/dev/null
  "$BIN" quit >/dev/null 2>&1
  i=0
  while [ "$i" -lt 15 ]; do
    if [ ! -d "/proc/$1" ] && ! daemon_pid >/dev/null; then
      break
    fi
    sleep 0.2
    i=$((i + 1))
  done
  if dp=$(daemon_pid); then
    kill -9 "$dp" 2>/dev/null
  fi
  if [ -d "/proc/$1" ]; then
    kill -9 "$1" 2>/dev/null
  fi
  if [ "$(cat "$PIDFILE" 2>/dev/null)" = "$1" ]; then
    rm -f "$PIDFILE"
  fi
}

# Single-instance guard: prevent a second service.sh after a soft reboot or a hot start.
# (The daemon's control socket is the real guard: a second daemon exits 0 at once.)
if [ -f "$PIDFILE" ]; then
  old_pid=$(cat "$PIDFILE" 2>/dev/null)
  if [ -n "$old_pid" ] && [ "$old_pid" != "$$" ] && [ -d "/proc/$old_pid" ]; then
    old_cmd=$(tr '\0' ' ' <"/proc/$old_pid/cmdline" 2>/dev/null)
    case "$old_cmd" in
      *taptap*service.sh*)
        if dpid=$(daemon_pid) && "$BIN" ping >/dev/null 2>&1; then
          case "$(readlink "/proc/$dpid/exe" 2>/dev/null)" in
            *"(deleted)"*)
              # The binary was replaced in place: swap supervisor and daemon
              stop_old "$old_pid"
              ;;
            *)
              # A supervisor with a daemon that answers: nothing to do
              exit 0
              ;;
          esac
        else
          # No daemon, or one that does not answer (hung): replace both
          stop_old "$old_pid"
        fi
        ;;
    esac
  fi
fi

echo "$$" >"$PIDFILE"
# TERM / INT / HUP end the supervisor (a trap that only cleaned up would let the loop go on)
trap 'exit 0' INT TERM HUP
trap own_pidfile_cleanup EXIT

crashes=0
backoff=1

while :; do
  if [ -f "$MODDIR/disable" ] || [ -f "$MODDIR/remove" ]; then
    "$BIN" quit >/dev/null 2>&1
    exit 0
  fi

  started=$(date +%s)
  "$BIN" daemon </dev/null >/dev/null 2>&1
  rc=$?
  elapsed=$(($(date +%s) - started))

  case $rc in
    0 | 2)
      exit 0
      ;;
    75)
      crashes=0
      if [ "$elapsed" -ge 60 ]; then
        backoff=1
      fi
      sleep "$backoff"
      backoff=$((backoff * 2))
      [ "$backoff" -gt 15 ] && backoff=15
      continue
      ;;
  esac

  if [ "$elapsed" -lt 60 ]; then
    crashes=$((crashes + 1))
  else
    crashes=1
    backoff=1
  fi
  if [ "$crashes" -ge 3 ]; then
    log -p e -t taptapd "daemon exited with $rc 3 times in a row soon after starting; stopping"
    exit 1
  fi
  log -p w -t taptapd "daemon exited with $rc; restarting in 2s"
  sleep 2
done
