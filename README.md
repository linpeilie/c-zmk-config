# Futaba ZMK 配置

键位图在推送键位改动后自动更新。`▽` 表示沿用下层按键，粉色表示进入该层时按住的键，虚线框表示没有功能。

## futabadev

键位文件：[config/futabadev.keymap](config/futabadev.keymap)。同时按住 NAV 和 FN 进入 ADJ 层。

刷入 `futaba-dev` 后，用 Chrome 或 Edge 打开 [Futaba 控制中心](docs/futaba-console.md)，通过 USB 实时调整触控板。按住 NAV 和 FN 时，Y、U、I、O、P 分别选择预设 1 至 5。Q、W、E、R、T 仍然切换蓝牙设备。

![futabadev 键位图](keymap-drawer/futabadev.svg)

## futaba

键位文件：[config/futaba.keymap](config/futaba.keymap)

![futaba 键位图](keymap-drawer/futaba.svg)
