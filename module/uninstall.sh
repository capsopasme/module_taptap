#!/system/bin/sh
# Stops the supervisor and daemon cleanly and removes config and runtime files.
MODDIR=${0%/*}
PIDFILE=/dev/taptap_svc.pid
if [ -f "$PIDFILE" ]; then
  kill "$(cat "$PIDFILE" 2>/dev/null)" 2>/dev/null
  rm -f "$PIDFILE"
fi
"$MODDIR/bin/taptapd" quit >/dev/null 2>&1
rm -rf /data/adb/taptap
