# TapTap · 背部轻敲

KernelSU Next 模块，为 **Xiaomi 13 (fuxi) / HyperOS 3 (Android 16)** 调校：敲两下或三下手机背面执行动作，**亮屏和息屏分别绑定**，在 WebUI 里设置。

| | 双击（默认） | 三击（默认） |
|---|---|---|
| 亮屏 | 识别屏幕文字（[Assistant](https://github.com/capsopasme/Assistant)） | 微信扫一扫 |
| 息屏 | 支付宝付款码：点亮 → 指纹 → 直接显示 | 播放 / 暂停（不点亮屏幕） |

可选动作：识别屏幕文字（只限亮屏）、微信扫一扫、微信付款码、支付宝扫一扫、支付宝付款码、播放/暂停、无。识别成功时轻震一下。

## 为什么几乎不耗电

HyperOS 自带的背部轻敲是**传感器中枢（SSC）里的小米算法** `xiaomi.sensor.dbtap`（dumpsys 里叫 `dbtap_v2`），加速度计数据从不送到应用处理器。本模块注册它的**唤醒版**传感器，守护进程 `taptapd` 平时阻塞等待、没有任何定时器或轮询；只有真的敲了，中枢才把处理器叫醒一次。

- 系统自己的背部轻敲只在亮屏时注册、息屏即注销；本模块的唤醒版在息屏时也能用。
- 每次敲击：读一次屏幕状态（sysfs）→ 亮屏查触摸 / 息屏读一次口袋传感器 → 轻震 → 执行动作。处理期间持有一个**带超时**的唤醒锁，动作一结束就释放。
- 动作通过 `/system/bin/cmd`（原生 binder 客户端）执行，不启动 Java 进程。
- 不挂载任何系统文件（`skip_mount`），不改系统设置。日志只在敲击时写一行，上限 2×128 KB。

## 防误触（照搬 HyperOS 的规则）

- **亮屏**：屏幕上有手指（左右边缘 50 px、顶部 100 px 以内的不算，握持和下拉状态栏不受影响），或手指抬起不到 1000 ms，就忽略这次敲击。触摸屏被打开但**从不监听**：内核只把“按下/抬起”两种事件放进一个固定大小的缓冲区，敲击时才读一次，所以触摸不会唤醒守护进程。
- **息屏**：先读一次小米的口袋传感器 `pocket_mode`，距离 < 4 视为在口袋里或扣在桌上，忽略。400 ms 内没有读数则照常执行（日志里会记录）。

付款码、扫一扫必须先解锁才会显示，不会绕过锁屏。

## 使用

1. 安装模块 → 重启。安装时会检测传感器、触摸屏和屏幕节点；如果系统设置里的“背部轻敲”也开着会提示（两者会同时触发，建议关掉系统的）。
2. KernelSU 管理器 → 本模块 → **WebUI**：绑定动作、“试一下”（立即执行）、“锁屏试”（8 秒后模拟一次敲击，先按电源键锁屏，用来验证息屏流程）、开关轻震 / 防误触、看日志。
3. 管理器里的“执行”按钮 = 暂停 / 恢复。

命令行（root）：

```sh
T=/data/adb/modules/taptap/bin/taptapd
$T status                         # 状态（JSON）
$T set OFF_DOUBLE=wechat_pay      # 改绑定，立即生效
$T test alipay_pay                # 立即执行一个动作
$T sim 2 8                        # 8 秒后模拟一次双击
$T log 50                         # 最近 50 行日志
$T probe                          # 检测传感器 / 触摸屏 / 屏幕节点
```

配置文件 `/data/adb/taptap/config.conf`（`set` 会校验后原子写入）：`ENABLED ON_DOUBLE ON_TRIPLE OFF_DOUBLE OFF_TRIPLE HAPTIC HAPTIC_EFFECT TOUCH_CHECK TOUCH_DEBOUNCE_MS POCKET_CHECK POCKET_TIMEOUT_MS LOG`。

## 动作的实现

意图取自 HyperOS 自己的背部轻敲快捷方式（`miui-services.jar` 的 `ShortCutActionsUtils`），以 root 启动（可以打开未导出的页面）：

| 动作 | 命令 |
|---|---|
| 识别屏幕文字 | `cmd activity broadcast -a io.github.capsopasme.assistant.action.OCR -p io.github.capsopasme.assistant`（锁屏时 Assistant 不响应） |
| 微信扫一扫 | `com.tencent.mm/.plugin.scanner.ui.BaseScanUI` |
| 微信付款码 | `com.tencent.mm/.plugin.offline.ui.WalletOfflineCoinPurseUI --ei key_entry_scene 2` |
| 支付宝扫一扫 | `alipays://platformapi/startapp?saId=10000007`（HyperOS 用的嵌套 Bundle 无法从命令行传） |
| 支付宝付款码 | `com.eg.android.AlipayGphone/.FastStartActivity` + `alipayss://platformapi/startapp?appId=20000056&source=shortcut` |
| 播放 / 暂停 | `cmd media_session dispatch play-pause` |

打开应用的动作：息屏时先 `cmd input keyevent 224` 点亮，再启动页面，最后 `cmd window dismiss-keyguard` 弹出指纹；亮屏未解锁时同样会请求解锁。某一步失败（例如应用没装）后面的步骤不再执行；任何一步 6 秒没结束会连同子进程一起结束。

## Xiaomi 13 实测（OS3.0.307.0.WMCCNXM）

- 传感器：`dbtap_v2` 非唤醒 `0x010005ab` / 唤醒 `0x010005ac`，特殊触发模式；事件 `values[0]` = 2 双击、3 三击。
- 亮灭屏：`/sys/class/drm/card0-DSI-1/dpms` 亮屏 `On`、息屏 `Off`；`panel0-backlight/bl_power` 0 / 4。两者都是“亮”才算亮屏，其余一律按息屏处理。
- 触摸屏 `fts`（event6），坐标是屏幕像素的 10 倍；HyperOS 的触摸防抖 `TOUCH_EVENT_DEBOUNCE` = 1000 ms。
- 手动验证：四个微信 / 支付宝页面以 root 启动均正常；息屏 → 点亮 → 支付宝付款码 → 指纹 → 显示 全流程正常。
- 坑：以 root 运行 `cmd … > /sdcard/文件` 会失败（`Failed transaction`，system_server 不能写这个 fd），所以守护进程给 `cmd` 的输入输出一律接 `/dev/null`。

## 还需要实测的

1. **息屏时 dbtap 的表现和误触率**：小米自己只在亮屏时用它。日志会记录每一次敲击、当时的屏幕状态和口袋读数，跑几天后看 `taptapd log 200` 即可。
2. **中枢功耗**：息屏不插电、同样条件各放 30 分钟，一次暂停模块、一次启用，比较电量计读数：
   ```sh
   su -c 'cat /sys/class/power_supply/battery/charge_counter'   # 开始和结束各读一次，单位 µAh
   ```
3. **息屏显示（AOD）**：如果开着息屏显示，AOD 状态下的 `dpms` / `bl_power` 值决定它算亮屏还是息屏（日志里有原始值）。

## 构建

```sh
ANDROID_NDK_HOME=/path/to/ndk scripts/build.sh   # → dist/taptap-vX.Y.Z.zip
scripts/test-host.sh                             # 单元测试（配置、触摸区域、JSON）
ANDROID_NDK_HOME=… sudo -E python3 tests/integration.py   # 用模拟传感器和模拟 cmd 跑完整流程
```

CI（GitHub Actions）在每次推送时运行 shellcheck、单元测试、集成测试并打包；推送 `v*` 标签时发布 Release。

MIT License
