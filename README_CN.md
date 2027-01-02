<h1 align="center">OpenUSB4 · AMD Phoenix</h1>

<p align="center"><b>面向 AMD Phoenix 双 USB4 控制器的 macOS 原生驱动</b><br>星耀 14 · Ryzen 7 H 255 · Dell WD19TB 雷雳 3 扩展坞 · Mac mini（M2）直连</p>

<p align="center">
  <a href="https://github.com/toamdou/OpenUSB4-Xingyao14-R7H255/tree/main"><img alt="源码 R79" src="https://img.shields.io/badge/source-R79-2563eb"></a>
  <img alt="macOS 26 Tahoe" src="https://img.shields.io/badge/macOS-26%20Tahoe-blue">
  <img alt="x86_64" src="https://img.shields.io/badge/arch-x86__64-lightgrey">
  <a href="LICENSE"><img alt="BSD 3-Clause" src="https://img.shields.io/badge/license-BSD--3--Clause-green"></a>
</p>

<p align="center"><a href="#与原仓库的区别">与原仓库的区别</a> · <a href="#实机截图">实机截图</a> · <a href="#安装与编译">安装与编译</a> · <a href="https://github.com/yuanshuai2017/OpenUSB4">原仓库</a></p>

基于 [Yuan Shuai 的 OpenUSB4](https://github.com/yuanshuai2017/OpenUSB4)，我将软件连接管理器（SW CM）适配到 AMD Phoenix 的两路 USB4 主机控制器。两口独立发现设备、建立隧道，并在 macOS「系统信息 → 雷雳/USB4」中显示各自的连接拓扑。

**R77 实测** · 星耀 14 同时连接 Mac mini（M2）和 Dell WD19TB。扩展坞千兆网卡协商到全双工，双机完成 ThunderboltIP 登录，雷雳网桥进入 `active`。星耀端接收计数为 0，双向 IP 通信尚未跑通。

## R79 更新

| 项目 | 改动 |
| --- | --- |
| S0i3 NHI 电源 | 进入 D3 前快照 NHI0/NHI1 的 PMCSR、COMMAND、BAR0/BAR1；按 Wujie 顺序屏蔽 Memory/BusMaster/IO 与 INTx 后写入 D3hot（PMCSR=0x8003），唤醒后先恢复 D0 再恢复 BAR 与 COMMAND 并校验 |
| 唤醒门控 | 使用 Wake79 状态机与 IOPM 延迟确认；恢复前校验对端子树、映射与链路，保留 PCI 子树时禁止提前拔出；两个 NHI 同轮写回 `XY72`/`XY66` 票号后门控才放行 |
| 睡眠准入 | 记录下游存储、控制器与链路状态（`XY78`/`XY79` 属性）；只有空口或已验证保留路径才允许深睡，资格由有效 SLPR、D3、未发生 PCI 事件与 850 ms 预算共同决定 |
| 实测 | 星耀 14 上连续两次真实硬件 S0i3：两路 NHI 均为 `XY91NhiSleep=pre-d3hot` → `XY91NhiWake=restored`，`XY79Ack=verified`；唤醒后显示、零拷贝、VCN 与 GFXOFF 正常 |

R79 已通过本地 x86_64 内核构建与签名校验。长期睡眠、睡中拔插和带存储唤醒仍待验证。

## R78 更新

| 项目 | 改动 |
| --- | --- |
| 双机身份 | 分页读取 XDomain 属性目录，按对端提供的内容更新厂商、型号、数字 ID 和修订号。收到属性变更通知后重新读取 |
| 本机身份 | 使用主路由器的厂商 ID、设备 ID 和修订号回应查询 |
| 链路速率 | 分开上报端口能力和协商值，`AMDPeerLinkBps` 记录当前链路速率，单位为 bit/s |
| 构建 | `make` 生成单一驱动 `build/OpenUSB4.kext` |

R78 已通过构建与离线检查。Mac mini（M2）实际返回的属性和系统信息显示效果待实机确认。

## 功能

| 功能 | 实测设备与结果 | 状态 |
| --- | --- | --- |
| 双口同时连接 | 总线 0 显示 `XDomain Host`，总线 1 显示 Intel Titan Ridge | ✅ 已验证 |
| 雷雳 3 扩展坞 | WD19TB（`8086:15ef`）建立 PCIe 隧道，`AMDPath=pci-ready` | ✅ 已验证 |
| 坞内 USB 设备 | 10 Gb/s 集线器、5 Gb/s 下游集线器及两块 USB 外置盘完成枚举 | ✅ 已验证 |
| 有线以太网 | Realtek RTL8153（`en5`）协商为 `1000baseT` 全双工 | ✅ 已验证 |
| 双机发现与登录 | Mac mini（M2）热插拔后完成 UUID 交换和双向 LOGIN，网络环启动，DMA 路径读回成功 | ✅ 已验证 |
| 雷雳网桥传输 | `bridge0` 已激活，两端自分配 IP。星耀端采样为发送 98 包、接收 0 包、接收中断 0 次 | 🧪 接收待修复 |
| 带线重启 | Mac mini（M2）曾停在登录阶段，重新插拔后恢复握手 | 🧪 恢复待修复 |
| 双机双通道聚合 | 本次直连读到 `spd=8 w=1`，单通道 10 Gb/s | 🧪 待验证 |
| 原生 USB3 隧道、DP 输出、第二跳 PCIe | 已实现相应控制流程，实测范围见下表 | 🧪 待验证 |
| 存储、睡眠与功耗 | NVMe 性能、长时间读写、反复换坞、睡眠恢复和空闲功耗 | 🧪 待验证 |
| 级联与多屏 | 任意深度和多分支级联、多跳 USB3/DP、未配置子路由初始化、多屏同时分配带宽 | ⏳ 未实现 |

## 与原仓库的区别

上游列依据 [yuanshuai2017/OpenUSB4 中文说明 · 53a7029](https://github.com/yuanshuai2017/OpenUSB4/blob/53a7029d7f66fb86b9493cc3bba62519a2e96c1a/README_CN.md)。SW CM 由驱动管理连接，ICM 由控制器固件管理连接。

| 对比项 | 原仓库 · Intel | 本分支 · AMD Phoenix R79 |
| --- | --- | --- |
| 控制器 | Intel 集成雷雳 4 / USB4、独立 Maple Ridge 与 Alpine Ridge C | AMD `1022:1668`、`1022:1669`，星耀 14 实测，其他品牌待验证 |
| 连接管理 | 按平台选择 SW CM 或固件 ICM | Phoenix 使用 SW CM，检查 `U4PC` 与平台、USB4 两组 `_OSC` 授权 |
| PCIe 桥准备 | 自动识别独立 Maple Ridge 上游桥并注入 `PCI-Thunderbolt` | 从 ACPI MCFG 读取 PCI 配置，按父桥与 NHI 功能号配对 GP11 / GP12 |
| 链路与 PCIe | Intel SW CM 已验证 40 Gb/s 双通道和外置 NVMe | WD19TB 已建立 PCIe 隧道，聚合失败时逆序恢复寄存器。NVMe 吞吐待测 |
| 插拔与恢复 | SW CM 支持热插拔、双口换插和带线启动 | 两路独立处理事件，空闲时按 2、5、10 秒间隔复查链路，限制 PCIe 重试次数 |
| 系统信息 | 显示 USB4 DROM 厂商和型号，部分 ICM 平台支持二级上报 | 显示双总线、扩展坞和直连主机，增加原生 USB4 DROM 读取与 CRC 校验 |
| 雷雳网桥 | Tiger Lake、Maple Ridge、Alpine Ridge C 的 ICM 网桥已验证。SW CM 双机直连列为实验性 | Mac mini（M2）与 Phoenix SW CM 已完成双向登录，星耀端仍未收到数据包 |
| USB4 内部 DP 隧道 | SW CM 尚未实现，DP Alt Mode 独立工作 | 已实现 DP 资源申请、释放和独立显示模式下的动态带宽控制，出画待测 |
| 第二跳设备 | SW CM 尚未实现多级级联，Maple Ridge ICM 支持二级只读上报 | 已实现第二跳 PCIe 路径配置，要求子路由已配置、允许 PCIe 且上下行适配器唯一 |
| 睡眠与唤醒 | Lunar Lake 已验证 S0ix，部分 ICM 机型已验证睡醒 | 按活动存储、隧道和 DMA 状态决定清理或保留路径，长期睡醒与驻留率待测 |

## 实机截图

**测试环境** · 星耀 14（P916F-HPT-R） · Ryzen 7 H 255 · macOS Tahoe 26.x x86_64 · OpenCore

### R77 · Mac mini（M2）与 Dell WD19TB 同时连接

<p align="center">
  <img width="640" alt="总线 0 为 Mac mini（M2）对应的 XDomain Host，总线 1 为 Titan Ridge 扩展坞" src="screenshots/r77-xdomain.png">
  <br>
  <img width="540" alt="USB 千兆网卡已连接，雷雳网桥显示自分配的 IP" src="screenshots/r77-network.png">
</p>

| 系统显示 | 对应含义 |
| --- | --- |
| `XDomain Host` | 驱动为 USB4 直连主机发布的名称，本次对端为 Mac mini（M2） |
| `Up to 40 Gb/s` | 端口能力上限。实际通道宽度见 `Stage3_Lane_P02_State` |
| Apple `Mac` · 480 Mb/s | 同一根线上的 USB 2.0 网络接口，雷雳网络走 `bridge0` |
| 自分配的 IP | 两端使用 `169.254.x.x` 链路本地地址。实际通信情况见收发计数与双向测试 |

### R74 · WD19TB 雷雳设备与 USB 设备树

坞内 PCIe 连接的 USB 控制器枚举出集线器、网卡和外置盘。原生 USB4 USB3 隧道单独列为待测项目。

<p align="center">
  <img width="820" alt="WD19TB 的 Intel Titan Ridge 以雷雳 3 模式连接" src="screenshots/r74-wd19tb.png">
  <br>
  <img width="820" alt="Dell 集线器、千兆网卡与两块 USB 外置盘" src="screenshots/r74-usb-tree.png">
</p>

## 支持的控制器

| 端口参数 | NHI PCI ID | 星耀实机地址 | PCIe 根端口 | 根桥 PCI ID |
| --- | --- | --- | --- | --- |
| `xyusb4p1` | `1022:1668` | `ff:00.5` | GP11 · `00:03.1` | `1022:14ef` |
| `xyusb4p2` | `1022:1669` | `ff:00.6` | GP12 · `00:04.1` | `1022:14ef` |

两路 NHI 位于 GP19（`00:08.3`）下，类码为 `0x0c0340`。总线号取自父桥的次级总线寄存器，星耀实机为 `0xff`。R75 起按控制器、设备号、功能号和桥拓扑匹配，已移除星耀子系统 ID 限制。其他 AMD 控制器及厂商专用 PD、MUX、Retimer 控制流程尚未适配。

## AMD 适配过程

| 步骤 | 实现 | 源码 |
| --- | --- | --- |
| 识别拓扑 | 从星耀 PCI 设备树定位 NHI 及根桥，在 PCI 枚举前读取 MCFG 并准备桥属性 | [BridgePrep.cpp](BridgePrep.cpp) |
| 接管控制器 | 检查 `U4PC=15`、两组 `_OSC` 授权、BAR0、D0 及环空闲状态，再启动 Ring 0 | [OpenUSB4.cpp](OpenUSB4.cpp) |
| 识别对端 | 路由器应答后按适配器能力配置隧道。链路已建立且路由器未应答时，核对现有 PCIe 设备和路径，再发起 XDomain 发现 | [OpenUSB4.cpp](OpenUSB4.cpp) |
| 匹配登录应答 | Mac mini（M2）对第 24 号命令返回独立序列号（发送 0、返回 3）。R77 按当前连接、UUID、路由、命令编号和成功状态匹配 | [XDomain.cpp](XDomain.cpp) |
| 恢复与清理 | 隔离迟到应答，记录路径修改并逆序恢复。网络环启动后读回状态，停机未确认时保留 DMA 映射 | [Phoenix.hpp](Phoenix.hpp) · [PhoenixProtocol.hpp](PhoenixProtocol.hpp) |

## 安装与编译

R79 从源码构建。开发环境为 macOS、Xcode Command Line Tools 和包含 `Kernel.framework` 的 macOS SDK。

| 命令 | 产物或检查内容 |
| --- | --- |
| `make` | 构建并签名 `build/OpenUSB4.kext` |
| `make check` | 构建驱动，检查签名、Info.plist 和二进制架构 |

1. 备份 EFI，将 `OpenUSB4.kext` 放入 `EFI/OC/Kexts/`，在 `Kernel → Add` 中启用，停用匹配同一控制器的其他驱动。
2. 在 OpenCore 的 `boot-args` 中加入下方参数。使用按 UUID 绑定驱动的电源服务时，同步更新 OpenUSB4 的 UUID。
3. 重启后在 IORegistry 中核对 `AMDSourceRevision=R79` 和两路 `AMDMode`。连接另一台主机后，`AMDPeerProperties=received` 表示已解析对端身份，可在雷雳设备节点查看 `XDomainUUID` 和对端提供的字段。

### 启动参数

星耀双口自动模式使用 `-xyusb4cm xyusb4p1=5 xyusb4p2=5`。

| 参数 | 作用 |
| --- | --- |
| `-xyusb4cm` | 启用 AMD 桥准备和软件连接管理器 |
| `xyusb4p1=N`、`xyusb4p2=N` | 分别选择两口模式。`0` 主路由器、`1` PCIe、`2` USB3、`3` DP、`4` 雷雳网络、`5` 自动 |
| `-openusb4_nonet` | 关闭雷雳网络功能 |

<details>
<summary>星耀 14 历史离线安装包 · Release 1.0 / R42</summary>

[下载离线 ZIP](https://github.com/toamdou/OpenUSB4-Xingyao14-R7H255/releases/download/1.0/Xingyao14-USB4-R48-Offline-1.0.zip) · [安装与回退](Tahoe/README.md) · [星耀整机索引](https://github.com/toamdou/xingyao14-macos-tahoe)

此包内含 OpenUSB4 0.12.0（R42），对应 P916F-HPT-R、子系统 `1d05:e005`。完整解压后运行 `bash Install.command --probe`，确认硬件后双击包内 `Install.command`，保存回退编号并重启。回退命令为 `bash Install.command --undo 编号`。仓库根目录安装脚本读取同目录的离线 ZIP。

</details>

## 验证与反馈

提交 [Issue](https://github.com/toamdou/OpenUSB4-Xingyao14-R7H255/issues) 时，请附上 CPU、主板、macOS 版本、端口参数、外设型号、连接顺序和以下命令的输出。

```sh
ioreg -r -c OpenUSB4 -d1 -l -w0 | grep -E 'AMDSourceRevision|AMDMode|AMDDiscovery|AMDPeerProperties|AMDPeerLinkBps|AMDPath|AMDLogin|Stage3_Lane|Stage7_(Paths|RxCount|TxCount)'
system_profiler SPThunderboltDataType
ifconfig bridge0
```

## 致谢

- **[Yuan Shuai（@yuanshuai2017）](https://github.com/yuanshuai2017)** · 原项目 **[yuanshuai2017/OpenUSB4](https://github.com/yuanshuai2017/OpenUSB4)** 作者。本分支沿用上游的软件连接管理器、雷雳拓扑发布与 ThunderboltIP 实现。
- [@qqaoshi888](https://github.com/qqaoshi888) 与[上游贡献者](https://github.com/yuanshuai2017/OpenUSB4/graphs/contributors) · ThunderboltIP 移植、控制器适配与实机联调。
- Linux [Thunderbolt 子系统](https://github.com/torvalds/linux/tree/master/drivers/thunderbolt) 与 [Thunderbolt 网络驱动](https://github.com/torvalds/linux/tree/master/drivers/net/thunderbolt) · XDomain 协议、登录应答和寄存器行为参考。

## 许可证

BSD 3-Clause · Copyright © 2026 Yuan Shuai · [LICENSE](LICENSE)
