# OpenUSB4 · AMD Phoenix R77

我在 [Yuan Shuai 的 OpenUSB4](https://github.com/yuanshuai2017/OpenUSB4) 基础上，为 AMD Phoenix 的两路 USB4 主机控制器适配了 macOS 软件连接管理器（SW CM）。实测平台为星耀 14（P916F-HPT-R，Ryzen 7 H 255），运行 macOS Tahoe 26.x x86_64 和 OpenCore。

**R77 已在星耀上同时识别 Dell WD19TB 和 Mac mini。** 重新插拔后，Mac mini 完成双向 ThunderboltIP 登录，雷雳网桥变为 `active`。星耀端接收计数仍为零，双机 IP 通信尚未跑通。

[实机结果](#实机结果) · [适配过程](#适配过程) · [构建与验收](#构建与验收) · [原仓库](https://github.com/yuanshuai2017/OpenUSB4)

## 实机结果

| 测试项目 | 已确认 | 仍未确认或未通过 |
| --- | --- | --- |
| 双口并用 | R77 在总线 0 显示 `XDomain Host`，总线 1 同时显示 Titan Ridge。两路网络接口均加入 `bridge0` | 双口持续满载、反复换坞及睡眠唤醒后的稳定性 |
| Dell WD19TB | 雷雳 3 路由器 `8086:15ef` 可识别，PCIe 路径达到 `pci-ready`。坞内 USB 控制器、集线器、两块外置盘和 Realtek RTL8153 均可枚举，网卡协商到千兆全双工 | 长时间存储读写、意外断开后的数据完整性、NVMe 性能 |
| Mac mini 直连 | R77 热插拔后建立 USB4 链路、交换 UUID、完成双向登录。网络环已启动，DMA 路径寄存器读回通过，两端均有自分配 IP | 带线重启后曾停在登录阶段。重插后星耀发包计数增长，接收包和接收中断均为 0。双向传输、吞吐及双通道聚合仍待验证 |
| MacBook Air M1 | R76 测到 USB 3.2 10 Gb/s 枚举 | 当次两端均未建立 USB4 链路，未进入登录阶段。尚未确定原因，也未确认 R77 能解决这一情况 |

### R77 · 双机与扩展坞同时连接

![雷雳设备树中两条总线同时显示 XDomain Host 和 Intel Titan Ridge](screenshots/r77-xdomain.png)

`XDomain Host` 是驱动为对端发布的通用名称。系统报告的 `Up to 40 Gb/s` 表示能力上限。本次 Mac mini 链路读到 `spd=8 w=1`，仅观察到单通道。以太网列表中 Apple `Mac` 显示的 480 Mb/s 属于独立的 USB 2.0 接口，不能用来判断雷雳网桥吞吐。

![网络设置中 USB 千兆网卡已连接，雷雳网桥显示自分配的 IP](screenshots/r77-network.png)

没有 DHCP 服务器时，直连两端可以各自分配 `169.254.x.x` 地址。要确认数据能通过雷雳传输，还要看到对端邻居、双向收发计数和绑定网桥的连通性测试结果。

### R74 · WD19TB 设备树

以下两张保留了早期实测细节。第一张显示 Titan Ridge 以雷雳 3 模式连接，第二张显示坞内 10 Gb/s 集线器和 5 Gb/s 下游设备。这里的 USB 设备由坞内 PCIe 连接的 USB 控制器枚举，原生 USB4 USB3 隧道仍需单独测试。

![WD19TB 内的 Titan Ridge 以雷雳 3 模式连接](screenshots/r74-wd19tb.png)

![Dell 集线器、USB 千兆网卡及两块外置盘的 USB 链路速度](screenshots/r74-usb-tree.png)

## 适配过程

1. **确认两路控制器和桥的对应关系。** 我从星耀的 PCI 设备树确认，两路 NHI（主机控制器接口）都在 `00:08.3` 父桥下，设备号为 0，类码为 `0x0c0340`。`1022:1668` 功能 5 对应 GP11（`00:03.1`），`1022:1669` 功能 6 对应 GP12（`00:04.1`），两座 PCIe 根桥均为 `1022:14ef`。R75 去掉了星耀子系统 ID 限制，继续检查控制器、功能号和拓扑。其他品牌尚未实测。
2. **按固件授权接管。** [BridgePrep.cpp](BridgePrep.cpp) 在 PCI 枚举前按 ACPI MCFG 读取配置空间。AMD 桥准备需要 `-xyusb4cm`，无有效映射时跳过注入。[OpenUSB4.cpp](OpenUSB4.cpp) 检查 `U4PC=15`、平台和 USB4 `_OSC` 授权、BAR0、D0 及环空闲状态，再启动控制环。驱动不会强制切换 Type-C、PD、MUX 或 Retimer。
3. **区分扩展坞和另一台主机。** 每路 NHI 独立处理插拔事件，空闲时按 2、5、10 秒退避复查链路。发现路由器时按适配器能力配置隧道。链路已建立但路由器未应答时，先检查已有 PCIe 设备和路径，再尝试直连主机发现。对端识别不依赖 WD19TB 的型号。
4. **修正双机登录。** [XDomain.cpp](XDomain.cpp) 处理 UUID、属性交换和 ThunderboltIP 登录。R76 要求应答序列号与请求相同，实际 Mac mini 使用独立序列。R77 按当前连接、UUID、路由、命令编号和返回状态匹配。实机第 24 号命令发送序列为 0、返回序列为 3，状态为 0，登录成功。
5. **限制失败后的写入。** [Phoenix.hpp](Phoenix.hpp) 和 [PhoenixProtocol.hpp](PhoenixProtocol.hpp) 记录路径修改，聚合失败时尝试逆序恢复。配置读取隔离迟到应答，PCIe 恢复限制重试次数。网络环启用后读回状态，停机无法确认时保留 DMA 映射。遇到活动存储或不明确的拓扑时保留保护检查。

## 未验证与未适配范围

- **已有代码，缺少实机验收**：原生 USB3 隧道、DP 显示输出与动态带宽、受限的第二跳 PCIe、跨品牌 Phoenix、长期睡眠恢复及空闲功耗。扩展坞识别成功不能代替这些测试。
- **当前未实现**：任意深度或多分支级联、未配置子路由的通用初始化、多跳 USB3/DP、多个显示器同时分配带宽。第二跳 PCIe 仅处理已配置且有唯一可用适配器的受限拓扑。
- **平台范围**：本分支的 AMD 适配只覆盖上面列出的控制器与拓扑。未适配其他 AMD 控制器或固件专用的 PD、MUX、Retimer 控制流程。上游 Intel 机型的支持情况请查阅原仓库。

## 构建与验收

R77 为源码版本。使用带 macOS SDK 的开发环境，在仓库根目录执行以下目标。

| 命令 | 用途 |
| --- | --- |
| `make amd` | 只读探测版 `build/OpenUSB4AMD.kext`，其他机型建议先核对设备与拓扑 |
| `make amd-lab` | 主动版 `build/PhoenixLab/OpenUSB4.kext` |
| `make replay` | 离线运行桥匹配、模拟换坞、迟到应答、DMA 故障和登录回放 |
| `make check` | 构建两版，检查签名、配置和匹配规则并运行回放 |

R77 已通过 `make check`，包括 4096 组桥匹配、100 次模拟换坞和全部 16 种登录收发序列组合。这些数字来自离线测试。详见[验收说明](验收说明.md)。

星耀实测启动参数为 `-xyusb4cm xyusb4p1=5 xyusb4p2=5`。两口可分别选择 `0` 主路由器、`1` PCIe、`2` USB3、`3` DP、`4` 雷雳网络、`5` 自动。只连接可信设备，保留可启动的备用 EFI。主动版、只读版、XYNHI 和其他接管同一控制器的驱动不可同时加载。使用绑定驱动 UUID 的电源服务时，更新后需同步核对绑定。

### 历史离线包（仅星耀 14）

[1.0 离线 ZIP](https://github.com/toamdou/OpenUSB4-Xingyao14-R7H255/releases/download/1.0/Xingyao14-USB4-R48-Offline-1.0.zip) 内含旧版 OpenUSB4 0.12.0（R42），**不包含 R77**。适用于 P916F-HPT-R、子系统 `1d05:e005` 的历史整机环境。其他机型请勿照搬星耀 EFI、`idle/`、整机脚本或安装器。

完整解压后运行 `bash Install.command --probe`，确认硬件再双击包内 `Install.command`，保存回退编号并手动重启。回退使用 `bash Install.command --undo 编号`。仓库根目录脚本仅接受同目录的离线 ZIP。参见[安装与回退](Tahoe/README.md)及[星耀整机索引](https://github.com/toamdou/xingyao14-macos-tahoe)。

## 致谢

感谢 **[Yuan Shuai（yuanshuai2017）](https://github.com/yuanshuai2017)** 开源原项目 **[yuanshuai2017/OpenUSB4](https://github.com/yuanshuai2017/OpenUSB4)**。本分支沿用上游的软件连接管理器、雷雳拓扑发布和 ThunderboltIP 实现，在此基础上增加 AMD Phoenix 平台适配与实机验证。原项目采用 [BSD 3-Clause 许可证](LICENSE)，保留原作者版权声明。

感谢 Linux 内核 [Thunderbolt 子系统](https://github.com/torvalds/linux/tree/master/drivers/thunderbolt) 和 [Thunderbolt 网络驱动](https://github.com/torvalds/linux/tree/master/drivers/net/thunderbolt) 的贡献者，相关实现为核对 XDomain 发现和登录应答行为提供了参考。
