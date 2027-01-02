# IQS550 ZMK trackpad debug

GR-Trackpad65 已经能用 RP2040 Arduino sketch 正常输出触摸数据时，硬件和 IQS550 配置基本可以确认没问题。ZMK 下无响应时按下面顺序排查。

## 先刷 USB debug 固件

GitHub Actions 的 `futaba_debug` 目标现在是：

```yaml
board: nice_nano_v2
shield: futaba futaba_debug
snippet: zmk-usb-logging
artifact-name: futaba_debug
```

它是在普通 `futaba` shield 上叠加 USB 日志，不再是独立键盘定义。刷入后用 USB 串口看日志。

## 日志判断

启动后应看到：

```text
IQS5xx product ... project ... version ...
RDY GPIO not present, using polling mode ...
IQS5xx trackpad initialized
```

如果没有 `IQS5xx product`：

- 驱动没有初始化，检查 `CONFIG_ZMK_POINTING=y` 和 `iqs550` 节点是否 `status = "okay"`。
- 如果用的是旧的 `futaba_debug` artifact，重新构建；旧版本会关闭 I2C。

如果有 `Failed to read IQS5xx product/version` 或 `Failed to read IQS5xx touch data`：

- I2C 没读到 `0x74`。检查 FFC 方向、SDA/SCL、3V3/GND。
- 确认当前刷的是普通 ZMK 固件，不是 `futaba_iqs550_flash` writer 固件。
- 可以临时把 `poll-interval-ms` 调到 `<20>` 或 `<30>`，降低轮询频率。

触摸时 debug 日志应出现：

```text
IQS5xx move rel=(...)
IQS5xx one-finger tap
IQS5xx two-finger tap
IQS5xx scroll fingers=... rel=(...)
```

如果这些日志存在但电脑鼠标不动：

- USB 测试时确认刷的是 `futaba_debug`，它强制 `CONFIG_ZMK_USB=y`。
- BLE 测试时删除系统里原来的 Futaba 蓝牙设备，然后重新配对。添加鼠标 HID 后，很多系统会缓存旧的 keyboard-only HID 描述符。
- 在系统蓝牙设备详情里确认它被识别为键盘和鼠标/指针设备。

如果没有 movement 日志，但有初始化成功：

- IQS550 正在被读到，但没有上报触摸事件。确认触控板表面有覆盖材料。
- 确认调试固件启用了 `CONFIG_INPUT_LOG_LEVEL_DBG=y`。即使缩放后的位移为 0，也可以在日志里检查原始位移。
- 这块 Futaba PCB 没有接 RDY。当前空闲时的轮询延迟为 `poll-interval-ms = <20>`，触摸时为 `touch-poll-interval-ms = <13>`。两者都不包含 I²C 传输和调度耗时。

## 检查指针起步和减速

`futaba_debug` 启用了 `CONFIG_INPUT_LOG_LEVEL_DBG`。在 USB 串口里搜索 `IQS5xx move`，对比快速起步、减速微调和停顿后重新移动的记录。以下是按 15 ms 周期回放的示例。

```text
IQS5xx move rel=(108,0) raw=(120,0) host_ms=0 cycle_ms=15 rr_missed=0 dt_ms=15 speed=8000
```

- `raw` 是增益计算前的位移，`rel` 是缩放后的位移。两个轴都为 0 时不会发送鼠标移动事件。
- `host_ms` 是主控两次有效指针采样的间隔。首帧没有历史记录时显示 0。
- `cycle_ms` 是芯片报告的上一周期时长。`rr_missed=1` 表示芯片未达到配置的报告速率，详见 [IQS5xx-B000 手册第 4.1.1 节](https://www.azoteq.com/images/stories/pdf/iqs5xx-b000_trackpad_datasheet.pdf#page=20)。
- `dt_ms` 是测速实际采用的间隔。首帧在 `rr_missed=0` 且芯片周期为 5–49 ms 时使用该周期，否则采用 `touch-poll-interval-ms`。后续采用主控间隔，计算时限制在 5–50 ms。
- `speed` 是平滑后的速度，单位为触控板位移单位每秒。起步时直接采用第一次非零速度。加速时新样本占 50%，减速时占 75%。主控间隔超过 50 ms 时不沿用上一帧速度。

## 检查斜向速度和指针曲线

驱动按两轴位移的欧氏距离测速。分别从静止开始回放 `raw=(104,0)` 和 `raw=(96,40)`，当 `dt_ms=15` 时，两者都应得到 `speed=6933`，在 Futaba 默认设置下增益均为 85%。比较时要保证两次的历史速度一致。

在 `boards/shields/futaba/futaba.overlay` 中调整 `pointer-curve-strength` 后重新编译。取值为 0–100，表示平滑 S 曲线（smoothstep）在混合曲线中的占比。设为 `<0>` 可恢复线性增益，斜向测速修正仍生效。Futaba 设为 `<50>`，速度为 2000 时增益从 50% 降至 47%，速度为 6000 时从 76% 提至 78%。左键拖拽保持 40%–55% 线性增益，双指滚动单独使用 `scroll-divisor`。

## 正常固件注意事项

普通 `futaba` 固件用于日常使用；`futaba_iqs550_flash` 只用于写入 IQS550 固件配置。IQS550 已经由 RP2040 或 writer 固件写好后，日常不要再刷 `futaba_iqs550_flash`。

如果通过 BLE 使用，改动 `CONFIG_ZMK_POINTING` 或加入鼠标报告后，需要清除旧配对并重新配对。
