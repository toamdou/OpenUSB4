# OpenUSB4 · AMD Phoenix R77

[源码构建及验收](验收说明.md) · R75 取消星耀 PCI 子系统 ID 限制，适用于符合下列检查的 Phoenix 控制器。其他品牌尚未实机验证。

- NHI 仅匹配 `1022:1668`（设备 0、功能 5）或 `1022:1669`（设备 0、功能 6），类码 `0x0c0340`。PCIe 桥仍按 `1022:14ef` 和 `00:03.1` / `00:04.1` 配对。
- 主动接管仍需 `-xyusb4cm`、固件 `U4PC` 和 `_OSC` 授权、BAR0、D0、环状态与 DMA 检查。仅更换子系统 ID 无法补齐缺失的硬件能力或授权。
- `make amd-lab` 生成 `build/PhoenixLab/OpenUSB4.kext`，`make amd` 生成只读探测版 `build/OpenUSB4AMD.kext`。两者不可并装。仓库内 `idle/` 和整机脚本不属于通用 USB4 驱动。

R76 增加空闲端口复查、直连 UUID 和 LOGIN 校验、网络环读回、链路聚合回滚及 PCIe 重试上限。主动版检查 `00:08.3` 父桥，早期桥探测依赖有效的 ACPI MCFG。双机联网仍待实机验收。

R77 允许 ThunderboltIP 对端使用独立的应答序列号，仍校验当前连接、命令编号和成功状态。详见 `AMDLoginReply`。

## 历史发行包（仅星耀 14）

以下 1.0 ZIP 和安装器仍为旧版，未包含 R77。其他机型请勿使用星耀整机 EFI 或安装器。

[下载 OpenUSB4 0.12.0 · R42 ZIP](https://github.com/toamdou/OpenUSB4-Xingyao14-R7H255/releases/download/1.0/Xingyao14-USB4-R48-Offline-1.0.zip) · [安装与回退](Tahoe/README.md) · [星耀整机索引](https://github.com/toamdou/xingyao14-macos-tahoe)

**离线安装** · 完整解压 Release 的 Offline ZIP，双击包内 `Install.command`，授权一次即可。无需联网、开发工具或预装 Python。仓库根目录脚本仅接受同目录的离线 ZIP。

R76 增加空闲端口复查、直连 UUID 和 LOGIN 校验、网络环读回、链路聚合回滚及 PCIe 重试上限。主动版检查 `00:08.3` 父桥，早期桥探测依赖有效的 ACPI MCFG。双机联网仍待实机验收。

R77 允许 ThunderboltIP 对端使用独立的应答序列号，仍校验当前连接、命令编号和成功状态。详见 `AMDLoginReply`。

## 历史发行包硬件与版本

P916F-HPT-R，Ryzen 7 H 255，子系统 `1d05:e005`。两路 NHI 为 `1022:1668` 和 `1022:1669`，对应 GP11 / GP12，桥为 `1022:14ef`。R42 的 OpenUSB4 0.12.0 构建 UUID 前缀为 `CB7FCA4C`。

R76 增加空闲端口复查、直连 UUID 和 LOGIN 校验、网络环读回、链路聚合回滚及 PCIe 重试上限。主动版检查 `00:08.3` 父桥，早期桥探测依赖有效的 ACPI MCFG。双机联网仍待实机验收。

R77 允许 ThunderboltIP 对端使用独立的应答序列号，仍校验当前连接、命令编号和成功状态。详见 `AMDLoginReply`。

## 历史发行包安装

在 macOS 26.x x86_64 上使用 OpenCore 1.0.8。保留可启动的备用 EFI。解压后运行 `bash Install.command --probe`，确认硬件后双击 `Install.command`，自动匹配 EFI，保存回退编号并手动重启。整机总包已包含本组件。不要与 XYNHI、只读探测版或其他 USB4 控制器驱动重复加载。

`-xyusb4cm xyusb4p1=5 xyusb4p2=5` 为双口自动模式。端口模式 0 只管理主路由器，1 为 PCIe，2 为 USB3，3 为 DP，4 为雷雳网络，5 为自动。使用可信设备。需要撤销时运行 `bash Install.command --undo 编号`。

## 运行状态与构建

实机识别双 NHI、双网络控制器与雷雳桥。WD19TB 冷启动记录来自前一版。R42 在训练和低功耗链路状态保留隧道，断开后仅对链路已断且仍有子设备的本地桥请求重新扫描。扫描请求返回成功不代表设备已移除。热插拔与睡眠恢复仍需实测。

开发者在配有 macOS SDK 的环境运行 `make amd-lab`，输出 `build/PhoenixLab/OpenUSB4.kext`。发行基于 OpenUSB4，许可见 [LICENSE](LICENSE)。

## 星耀 14 + Dell WD19TB 真机截图

来自 2026-12-28 的 R11 实测（提交 `80237d2`）。这些截图记录当时的连接情况，R72 仍待实机验收。

### Titan Ridge 雷雳 3 已连接，最高 40 Gb/s

![Titan Ridge 雷雳 3 已连接，最高 40 Gb/s](screenshots/r11-thunderbolt-titan-ridge.png)

### USB 设备树与 10 Gb/s 集线器

![USB 设备树与 10 Gb/s 集线器](screenshots/r11-usb-dock-tree.png)

### Realtek 8153 USB 千兆网卡 en5

![Realtek 8153 USB 千兆网卡 en5](screenshots/r11-ethernet-realtek8153-en5.png)

### 网络设置中的 USB LAN 已连接

![网络设置中的 USB LAN 已连接](screenshots/r11-network-usb-lan-connected.png)
