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

# Single-instance guard: prevent dual service.sh after soft-reboot or hot-update
if [ -f "$PIDFILE" ]; then
  old_pid=$(cat "$PIDFILE" 2>/dev/null)
  if [ -n "$old_pid" ] && [ "$old_pid" != "$$" ] && [ -d "/proc/$old_pid" ]; then
    old_cmd=$(tr '\0' ' ' <"/proc/$old_pid/cmdline" 2>/dev/null)
    case "$old_cmd" in
      *taptap*service.sh*)
        # Check if live daemon is healthy and running the current (non-deleted) binary
        if "$BIN" ping >/dev/null 2>&1; then
          dpid=$(pidof taptapd 2>/dev/null | awk '{print $1}')
          exe_link=$(readlink "/proc/$dpid/exe" 2>/dev/null)
          case "$exe_link" in
            "" | *"(deleted)"*)
              # Binary was updated in-place: cleanly replace old supervisor + daemon
              kill "$old_pid" 2>/dev/null
              "$BIN" quit >/dev/null 2>&1
              sleep 1
              ;;
            *)
              # Existing supervisor and current binary are healthy: nothing to do
              exit 0
              ;;
          esac
        else
          # Old supervisor is stuck/stale: replace it cleanly
          kill "$old_pid" 2>/dev/null
          sleep 1
        fi
        ;;
    esac
  fi
fi

echo "$$" >"$PIDFILE"
trap 'rm -f "$PIDFILE"' EXIT INT TERM HUP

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
