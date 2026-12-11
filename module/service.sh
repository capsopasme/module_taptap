#!/system/bin/sh
# Starts and supervises taptapd. The daemon sleeps until the sensor hub reports a back tap
# (no timers, no polling); this loop only waits for it to exit.
#
# Exit codes of `taptapd daemon`: 0 = quit (or already running) → stop; 2 = this phone has no
# back-tap sensor → stop; 75 = sensor service restarted → start again at once; anything else =
# crash → start again after 2 s, give up after 3 crashes in a row within 60 s of starting.
MODDIR=${0%/*}

until [ "$(getprop sys.boot_completed)" = "1" ]; do sleep 2; done

crashes=0
while :; do
  { [ -f "$MODDIR/disable" ] || [ -f "$MODDIR/remove" ]; } && exit 0
  started=$(date +%s)
  "$MODDIR/bin/taptapd" daemon </dev/null >/dev/null 2>&1
  rc=$?
  case $rc in
    0 | 2) exit 0 ;;
    75) crashes=0; sleep 1; continue ;;
  esac
  if [ $(($(date +%s) - started)) -lt 60 ]; then
    crashes=$((crashes + 1))
  else
    crashes=1
  fi
  if [ "$crashes" -ge 3 ]; then
    log -p e -t taptapd "daemon exited with $rc 3 times in a row soon after starting; not restarting"
    exit 1
  fi
  log -p w -t taptapd "daemon exited with $rc; restarting"
  sleep 2
done
