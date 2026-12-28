# 星耀 14 USB4 主动管理与硬件探测

基于 OpenUSB4 `f038d2f`。`make test-amd` 生成 `build/OpenUSB4AMD.kext`，单独链接 Phoenix 前端。默认的 `make` 仍生成 Intel 驱动。不要同时加载 XYNHI。`-openusb4_off` 会阻止探测。

只匹配星耀 `1d05:e005`、类 `0c0340` 的 `1022:1668` 功能 5 和 `1022:1669` 功能 6。`python3 collect-amd.py` 在加载前后均可采集 PCI 拓扑。SSDT24 将 GP11、XHC3.PRT2、NHI0 关联到固件端口 1，将 GP12、XHC4.PRT2、NHI1 关联到固件端口 2。两个桥的设备 ID 均为 `1022:14ef`。固件端口号不直接用作路由器的 lane adapter 编号。

`AMDPMCSR` 低两位才表示 PCI D 状态。`not-D0` 或 `memory-disabled` 会跳过 MMIO。`capabilities-read` 仅说明能力寄存器及环 0 选项可读。`AMDSbOsc` 仅检查方法是否存在。控制环已启用时应先确定所有者，未启用也不代表系统已获得控制权。

R11 内置版不申请 USB4 控制权，不写 PCI 或 MMIO，不创建雷雳总线。SSDT27 中平台级 `_OSC` 即使仅查询也可能改变 DDEP，因此探测阶段仅检查方法和 U4PC 声明。

## 主动管理实验分支

实机 R11 的 NHI0 和 NHI1 均返回 `REG_CAPS=3`、`PMCSR=0`、`Command=6`、`U4PC=15`、MSI 索引 1。TX0、RX0 未启用。`check-p916f.py` 可用 IOService.plist 与 SSDT24、SSDT27 离线交叉核对。`p916f-read.c` 为本次实机固定 BDF 和 BAR 的用户态只读工具，依赖系统已有的诊断权限，不接受任意地址，不访问读取即清除的通知寄存器。其他机器或不同资源分配下不要直接使用。

主动版先用 PDF 作为 SOF，未取得主路由器头时才回退到零 SOF。只在路由器返回有效配置并发现物理端口后发布拓扑。单跳 PCIe 路径先检查四个 Hop、两端适配器和端口配置位，再逐项写入和回读。失败时逆序尝试恢复这七项，激活回滚无法确认恢复则暂停新隧道；拔线拆隧道时下游设备已离线、回滚写失败属预期，只记录诊断不暂停后续重连激活（`phoenixUndo(false)`），否则一次拔线会让 PCIe 隧道在重启前无法重连。测试覆盖这七项的 21 个读写故障位置。控制权协商、路由器配置和链路绑定不在该回滚范围内。`adapters-enabled` 只说明寄存器读回通过，仍需验证下游 PCI 设备和实际 I/O。只在隔离环境使用可信外设，当前没有设备级授权界面。

`make amd-lab` 单独生成 `build/PhoenixLab/OpenUSB4.kext`，上一版 9533bec 已在 R11 上验证双主路由器启动、授权和枚举。与 Intel 版共用类名及 bundle ID，不可同时加载 Intel 版、Apple IOThunderboltFamily、XYNHI 或只读版。只有实验参数 `-xyusb4cm` 才能匹配。要求 D0、BAR0 长度 512 KiB、MSI 索引 1、能力值 3、所有环和中断掩码空闲及两级授权。自动模式已于 2026-12-28 在 R11 冷启动实测通过 PCIe 隧道与坞站 USB/网卡枚举（见文末实测状态）；USB3/DP 隧道与双机网络仍未实机验证，保留可启动 EFI。

`xyusb4p1`、`xyusb4p2` 可分别选择固件端口模式，覆盖全局开关。0 仅管理主路由器，1 PCIe，2 USB3，3 DP，4 雷雳网络，5 自动模式。全局开关依次为 `-xyusb4pcie`、`-xyusb4usb3`、`-xyusb4dp` 和 `-xyusb4net`，默认关闭。`-openusb4_nonet` 始终禁止网络。`-xyusb4cm xyusb4p1=5 xyusb4p2=5` 允许双口创建网络接口。主机对端走 XDomain，单跳设备按能力尝试 USB3、DP 和 PCIe。启用 PCIe 会允许外设发起 DMA，只连接可信设备。

星耀两路均以含 0x06 能力的 P2 为主通道、P3 为副通道。自动模式使用独立的链路 Hop ID（复合路径 PCIe 8、USB3 9、DP 10/11），适配器端仍用 8/9。按剩余信用检查分配，逆序释放。AMDActiveProtocols 低三位依次为 PCIe、USB3、DP。模拟测试覆盖组合启停和 DP 失败时 USB3 保留。尚未支持多级路由或动态带宽重分配。

* USB3 处理单跳双向路径、带宽请求与确认、分配和释放。未验证 XHC3/XHC4 下游设备枚举与实际吞吐。
* DP 处理第一个 DP IN 和检测到 HPD 的 DP OUT、资源操作、能力交换、视频与 AUX 路径及 DPRX 等待。限制为双通道 Gen3、最高 HBR2，尚未验证 GPU 输出路由、单独的显示器插拔或实际出画。未实现 UHBR 和动态带宽模式。
* 雷雳网络接入上游 XDomain、TBIP、以太网接口与收发环 1，使用 AMD 显式中断确认和映射后的 DMA 地址。尚未验证双机发现、登录、传输和睡醒。网络测试只覆盖模式、路由过滤及中断位。
* `make test-amd` 使用模拟寄存器测试 USB3、DP 启停、超时、已占用路径及逐步 I/O 故障。模拟结果不能代表硬件。参考 Linux v6.14 的 `drivers/thunderbolt/{usb4,switch,path,tunnel,nhi}.c`。

在线实测两次间隔 100 ms，三个环的 TX/RX 均未启用。环 0 保留 RAW、8 项、256 字节 RX 帧和 RX 指针 7。DMA_MISC、中断掩码、向量分配均为零。GP11、GP12 各保留一条次级总线，普通和预取窗口均关闭，DLLLA 为零。实验版在链路就绪而子设备缺失时向 IOPCIFamily 请求扫描，并分别报告链路、资源窗口和 PCI 子设备状态。空端口数据不足以判定热插拔失败。

## R11 报告节点电源修复

旧版主动路径在 `startPhoenix()` 中注册电源驱动后没有显式请求保持上电，IOPM 随即进入状态 0 并调用 `setPowerState(0)` → `phoenixRelease()`，把 `publishHostTbTopology()` 刚创建的 `IOThunderboltController`、`IOThunderboltSwitchUSB4` 和 `IOThunderboltPort` 节点拆掉，同时还残留 `Stage6_TBReport = "published"`；因此「系统信息 → 雷雳/USB4」显示 `No hardware was found`。本分支在 `registerPowerDriver()` 后调用 `changePowerStateToPriv(1)`，并让 `teardownHostTbTopology()` 清除 `Stage6_TBReport`。该修复已于 2026-12-28 在 R11 重启验证：报告节点在启动后存活，`system_profiler SPThunderboltDataType` 显示 Titan Ridge 40 Gb/s；WD19TB 坞站 PCIe 隧道、USB2/USB3 设备与千兆网卡同次启动实测正常（详见文末）。热插拔循环、睡眠唤醒与双机网络仍待逐项验证。

## R11 实机验证状态（2026-12-28，macOS 26.7.6 25G5511c）

- 报告节点电源修复：重启验证通过，`IOThunderboltController` 存活，系统信息可见 Titan Ridge（`8086:15ef`，40 Gb/s）。
- WD19TB 冷启动（坞站已处于雷雳训练完成状态）：PCIe 隧道建立，TR xHCI HS+SS 均枚举——`0bda:0487` 10 Gb/s、`0bda:0413` 与 RTL8153（`0bda:8153`）5 Gb/s、TOSHIBA/Seagate 外置盘 5 Gb/s；RTL8153 以 `en5`（`USB 10/100/1000 LAN`）1000baseT active 并取得 DHCP 地址。
- SS 时序注意：另一次从 USB-C 回退模式冷启动时出现 SS 集线器未枚举（仅 USB 2.0）。SS 建立对坞站/TR 芯片模式切换时序敏感，与 PCI 分类无关（预训练冷启动时默认 HotPlug 分类下 SS 正常）。
- 拔线闩锁修复：拆隧道回滚写失败不再关停后续隧道（`phoenixUndo(false)`）；修复前实测一次拔线后热重连无法重建隧道、仅剩 USB-C 回退。修复后的实机拔插循环仍待验证。
- BridgePrep AMD SWUS 注入：已实现（NHI 全总线扫描门控已修正，NHI 实际位于 GP19 之后而非 bus 0）；2026-12-28 启动诊断为 `amd_found=0`（旧门控只扫 bus 0），修正后构建的下一次启动诊断仍待验证。当前 P916F 上 GP12 仍为默认 HotPlug 分类，不影响上述实测结果。
- 系统信息报告节点：固件预置隧道冷启动时收养路径已发布下游节点，系统信息可见 Titan Ridge 已连接（截图见 README）；热插拔循环与睡眠唤醒仍待验证。
- 未验证：USB3 隧道、DP 隧道出画、双机 XDomain/TBIP 传输、睡眠唤醒完整循环。
