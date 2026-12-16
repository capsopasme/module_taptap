#!/system/bin/sh
# KernelSU / APatch / Magisk "Action" button:
#  - If daemon is not running -> hot-start in-place (ZERO reboot, safe for temp-root!)
#  - If daemon is running     -> pause / resume (toggle)
MODDIR=${0%/*}
BIN="$MODDIR/bin/taptapd"

if "$BIN" ping >/dev/null 2>&1; then
  exec "$BIN" toggle 2>&1
fi

if [ -f "$MODDIR/disable" ] || [ -f "$MODDIR/remove" ]; then
  echo "! 模块处于禁用/待卸载状态，无法启动"
  exit 1
fi

if command -v setsid >/dev/null 2>&1; then
  setsid "$MODDIR/service.sh" </dev/null >/dev/null 2>&1 &
else
  nohup "$MODDIR/service.sh" </dev/null >/dev/null 2>&1 &
fi

i=0
while [ "$i" -lt 20 ]; do
  if "$BIN" ping >/dev/null 2>&1; then
    echo "▶ 已热启动守护进程（无需重启）"
    "$BIN" get 2>/dev/null | head -n 1
    exit 0
  fi
  sleep 0.2
  i=$((i + 1))
done

echo "! 守护进程启动超时，请检查日志或打开 WebUI 诊断信息"
exit 1
