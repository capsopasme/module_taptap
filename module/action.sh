#!/system/bin/sh
# KernelSU / APatch / Magisk "action" button: pause or resume the back tap.
MODDIR=${0%/*}
"$MODDIR/bin/taptapd" toggle 2>&1
