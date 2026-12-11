#!/system/bin/sh
# Stops the daemon if it is still running and removes its config and log. The module changes
# nothing else on the system (no mounts, no settings), so there is nothing else to undo.
MODDIR=${0%/*}
"$MODDIR/bin/taptapd" quit >/dev/null 2>&1
rm -rf /data/adb/taptap
