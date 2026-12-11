# shellcheck shell=sh
# Installer for KernelSU Next / KernelSU / APatch / Magisk. Sourced by the manager, which
# provides $MODPATH, $ARCH, $API, ui_print, abort and set_perm.

# shellcheck disable=SC2034  # read by the manager after sourcing this file
SKIPUNZIP=0
DATA=/data/adb/taptap

ui_print "- TapTap 背部轻敲 $(grep_prop version "$MODPATH/module.prop")"

[ "$ARCH" = "arm64" ] || abort "! 仅支持 arm64 设备（当前 $ARCH）"
[ "$API" -ge 31 ] || abort "! 需要 Android 12（API 31）及以上（当前 API $API）"

set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/bin/taptapd" 0 0 0755
for s in service.sh action.sh uninstall.sh; do
  [ -f "$MODPATH/$s" ] && set_perm "$MODPATH/$s" 0 0 0755
done

"$MODPATH/bin/taptapd" version >/dev/null 2>&1 || abort "! taptapd 无法在此设备上运行"

# the hardware check needs the sensor service: only when installing from a running system
if [ "$(getprop sys.boot_completed)" = "1" ]; then
  OUT="$MODPATH/.probe"
  "$MODPATH/bin/taptapd" probe >"$OUT" 2>&1
  rc=$?
  while IFS= read -r l; do ui_print "  $l"; done <"$OUT"
  rm -f "$OUT"
  [ "$rc" = "2" ] && abort "! 这台手机没有小米的背部轻敲传感器（xiaomi.sensor.dbtap），模块无法工作"

  for k in back_double_tap back_triple_tap; do
    v=$(settings get system "$k" 2>/dev/null)
    case "$v" in
      "" | null | none) ;;
      *) ui_print "! 系统设置里的「背部轻敲」也开着（$k=$v），会和本模块同时触发，建议关闭" ;;
    esac
  done
fi

mkdir -p "$DATA"
chmod 0700 "$DATA"
if [ -f "$DATA/config.conf" ]; then
  ui_print "- 保留现有配置 $DATA/config.conf"
else
  ui_print "- 首次启动时生成默认配置：亮屏 双击识别屏幕文字 / 三击微信扫一扫，"
  ui_print "  息屏 双击支付宝付款码 / 三击播放暂停（WebUI 里可改）"
fi

ui_print " "
ui_print "  在 KernelSU 管理器打开本模块的 WebUI 绑定动作；「执行」按钮 = 暂停 / 恢复"
ui_print "  命令行：/data/adb/modules/taptap/bin/taptapd status | set | test | log"
ui_print "  重启后生效"
