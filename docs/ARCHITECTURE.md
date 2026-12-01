<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 架构

[English](ARCHITECTURE.en.md)

```text
Linux 主机
│  输入：从 Apple 官方获取的 macOS 系统、SDK、KDK，以及本仓源码
│
├─▶ tools/build    构建安装包（仅供自用，不可分发）
└─▶ tools/install  经 USB 写入 macOS 分区
                       │
                       ▼
一加平板 2 Pro 启动
│  原厂引导程序（XBL → ABL，已解锁，不作修改）；原厂 Gunyah 虚拟化层保留在 EL2
│
├─▶ Ubuntu：双系统时默认进入
│
└─▶ 板级 UEFI：仅安装 macOS 时直接进入，双系统时从 Ubuntu 菜单“重启到 macOS”进入；从 ESP 分区读取 BOOT.BIN
     └─▶ DarwinBoot：加载内核与驱动，按板级参数生成设备树
          └─▶ XNU 内核：Apple 开源内核与本项目补丁，运行于 EL1
               └─▶ 原生驱动：显示、GPU、存储、触控、手写笔、键盘、Wi‑Fi、音频、传感器、电源、相机
                    └─▶ macOS 桌面

存储分区：Android │ Linux（双系统时）│ macOS：ESP · 系统卷 · Data
```

各层对应仓库里的目录：

```
原厂 XBL / TZ / Gunyah → ABL（已解锁，不改动）
  → 板级 UEFI（firmware/）
  → DarwinBoot：加载内核集合，由板级参数生成设备树（boot/、boards/）
  → XNU，EL1，4 KiB 页（kernel/）
  → 内核扩展（drivers/）
  → macOS 用户态（userland/、image/）
```

- **Gunyah 留在 EL2。** 这台设备上拿不到 EL2，所以不运行 Apple 原版的 16 KiB 页内核，而是从公开的 XNU 源码构建。
- **芯片通用与板级分开。** `drivers/soc/` 只依赖 SM8750 这颗芯片，板级差异只出现在 `boards/<板>/board.toml` 和 `drivers/board/<板>/`。
- **硬件事实来自 Linux 移植。** 地址、时序、上电顺序对照同设备的主线 Linux 驱动和设备树。

## 启动方式

| 方式 | 入口 | 用途 |
| --- | --- | --- |
| 临时启动 | 电脑执行 `fastboot boot` | 开发和测试，不写启动分区 |
| 只装 macOS | `boot_a` 写入直启入口（`tools/boot-build-direct.py`） | 开机直接进 macOS，没有系统选择器 |
| 双系统 | `boot_a` 写入共存入口（[共存入口](../boot/select/README.md)） | 默认进 Ubuntu，可以一次性请求进入 macOS |

需要已解锁 Bootloader、专用 macOS 分区及本地构建的载荷；仅有小型启动镜像还不够。[构建说明](BUILD.md)包含完整依赖和系统卷入口，首次安装从[安装说明](INSTALL.md)开始。

### 临时启动

平板进入 fastboot 后，在电脑执行：

```sh
fastboot -s DEVICE_SERIAL boot /path/to/macos-boot.img
```

默认开发配置五分钟后自动复位，回到已装的系统。只读配置使用临时 Data；`--persistent-data` 将 Data 保存在专用 `macos_data` 分区。`--esp` 配置从 `macos_esp` 的 `EFI/DARWIN/BOOT.BIN` 读取载荷。

### 共存入口

按[共存安装说明](../boot/select/README.md)生成合体镜像、封装 AVB、保留原启动三件套并安装 Ubuntu 菜单。合体入口默认 Ubuntu，菜单“重启到 macOS”只请求一次，复位后的下一次启动恢复默认选择。

Ubuntu 与 Android 通过已有的 `erhai-switch` 切换时，需要同步更新其 Ubuntu 存档；工具会保留原版 boot，并保持 Android 存档和另外两份启动组件。共存内核在面板已通电时继承固件设置的电压，Ubuntu 可从 macOS 普通重启后直接进入登录界面。

### 启动守卫

常驻系统用 `--reset-after 0` 构建，不设置定时结束，由启动守卫看护：开机 180 秒时检查 WindowServer 是否已经执行，没有就复位。复位原因设为回到已装的默认系统（`piano-reset-to=normal`）：双系统时回到 Ubuntu，只装 macOS 时再次启动 macOS。不带 `--reset-after 0` 的构建默认 300 秒后复位。

## 存储

内部存储使用专门建立的三个分区：

| 分区 | 类型 | 内容 |
| --- | --- | --- |
| `macos_esp` | EFI System，FAT32，1 GiB | `EFI/DARWIN/BOOT.BIN`、`VERSION`，以及其他固件和本机校准文件 |
| `macos_root` | Apple APFS | 系统卷（OS 和 SystemOS），至少 48 GiB（`boards/erhai/board.toml` 的 `macos_root_gib`） |
| `macos_data` | Apple APFS 类型 | Data 覆盖层；初始内容是 `BOOT.BIN` 里的 Data 种子，由驱动展开 |

`BOOT.BIN` 包含内核集合、Apple 设备树、Data 种子、项目映像和信任缓存。项目映像装着项目自己的组件，启动时只读叠在项目专属的目录上，所以升级换 `BOOT.BIN` 时它们一起更换，见[构建](BUILD.md#完整桌面构建)。UEFI 按 GPT 类型和 `macos_esp` 名称识别只读窗口，从中读取 `BOOT.BIN`。

写盘规则：能写内部存储的代码只接受类型 GUID 是 Apple APFS、并且名字是 `macos_root` 或 `macos_data` 的分区；`macos_esp` 在固件和 XNU 内只读。原厂引导链、B 槽和校准分区不作修改。构建产物包含本地取得的 Apple 和原厂组件，不随源码分发。

## 各子系统的实现

| 子系统 | 实现 |
| --- | --- |
| CPU 与内存 | 八个 CPU 核心启用；按目标内存图接管可用内存，16 GB 机型约 14.8 GiB。内存图在构建前从本机读出。PianoThermal 按负载调频，保留温度保护 |
| 系统根卷 | 从内部 UFS 读取 macOS 系统 |
| 显示与图形 | Adreno 830 GPU 渲染（Turnip），原生 DPU 零拷贝翻转与中性色彩矩阵（PCC）；面板扫描实测约 119.876 Hz（不代表应用帧率） |
| 应用 | arm64 命令行程序与 AppKit 图形窗口，包括 ad-hoc 签名应用；支持原版 CotEditor 键盘编辑与保存 |
| 触屏 | 控制器初始化、固件通信与 HID 输入驱动接入 |
| 主动笔 | HID 笔输入、压感、倾斜与扫描开关 |
| 键盘盖 | 键盘、媒体键、Caps 状态同步、睡眠停机；每次控制会话打开盖子 MCU 的触控板开关；手势在驱动里识别（`drivers/board/erhai/keyboard/TrackpadGestures.h`） |
| Wi‑Fi | PianoWifi、WCN7860 固件、supplicant、桌面开关和 CoreWLAN 入网程序；5 GHz WPA2、系统接口关联、DHCP、DNS 与 HTTPS 访问 |
| 蓝牙 | WCN7860 固件从原厂 `bluetooth_a` 分区加载，HCI 传输与 BLE 扫描接入 |
| 声音 | 系统原生音频输出、六路 AW88261 功放；ADSP 固件从原厂 `modem_a` 分区只读加载；WCD9390 双麦 48 kHz 双声道录音 |
| 电池与充电 | 系统电量、电源接入与净充放电状态；标准 PD 固定 9 V 充电、合同电流限制与回退 |
| 背光与自动亮度 | 系统亮度调节、两颗 KTZ8868 双背光同步、环境光传感器自动亮度与显示熄屏/唤醒 |
| 自动旋屏 | 加速度计四方向自动旋转与触控坐标同步映射 |
| 睡眠与唤醒 | `s2idle` 系统睡眠，支持电源键、霍尔盖与定时器唤醒，唤醒后 Wi‑Fi 自动重连 |
| USB-C | Type-C UCSI 角色感知与 xHCI 主机控制器借还切换。设备模式下的开发配置提供实时内核日志、用户态串口、键鼠输入及 CDC-NCM 文件传输 |
| 视频解码 | Iris VPU 3.5 驱动和 VideoToolbox 接入已有；默认不接管 VideoToolbox（`piano-video-vt=0`），1080p H.264/HEVC 播放还有问题 |
| 外接显示器 | 已接入 USB-C 端口状态；尚无实际 DP 链路训练和外屏输出 |
| 相机 | 专用 `ErhaiCamera.app` / `erhai-camera` 前后摄固定焦点 PNG 抓帧；App 可将预览帧写入无声 Motion JPEG 影片（待真机验证）。自动对焦和系统通用摄像头接口仍缺失 |
| 手电筒 | 后置四通道开关，默认 400 mA，最高 1000 mA；`piano-torch` 命令行控制 |
| 温度 | 硬件温度读数 |

## 蓝牙连接验证

BrcmPatchRAM 在固件上传后把 USB 控制器交给系统驱动；IntelBluetoothFirmware 也在初始化成功后才发布 `FirmwareLoaded`。一加平板的 WCN7860 通过 UART 传输 H4。这里需要核对的交接点是固件初始化成功、UART 自检数据清空、H4 解析器回到包起点，然后才向 macOS 报告就绪。已运行的控制器收到普通电源查询时应保留正在传输的包。 [BrcmPatchRAM](https://github.com/acidanthera/BrcmPatchRAM/blob/65389020769837e92e9fb939bac34bd9a3e25bb2/README.md#L267-L284) · [IntelBluetoothFirmware](https://github.com/OpenIntelWireless/IntelBluetoothFirmware/blob/a414375505fa3b014be32f8fca31b5bbfdf9f10f/IntelBluetoothFirmware/IntelBluetoothFirmware.cpp#L81-L102)

在已装入本分支内核与用户态程序的平板上，让待测 BLE 外设进入可发现、可连接状态。在 macOS 终端执行下面两步。将第二条命令里的 `DEVICE_UUID` 换成第一条中该外设的 `peer=` 值。

```sh
/opt/erhai/libexec/piano-bt-probe --le-list 15
/opt/erhai/libexec/piano-bt-probe --le-connect DEVICE_UUID 30
```

看到 `connected=1` 表示 CoreBluetooth 已报告连接成功；随后 `discovered=N` 给出返回的 GATT 服务数。探针结束时会释放自己的连接。如果外设提供已知的可读特征，可用 `--le-read DEVICE_UUID SERVICE_UUID CHARACTERISTIC_UUID 30` 测试一次读取。输出只显示字节数。受保护的特征可能触发 macOS 配对提示，普通读取成功只能证明 GATT 可用。

超时或失败时记录最后一个 `stage=`、错误域与错误码。可在初次启动和系统唤醒后对同一外设分别运行。要验收键鼠，还需在系统设置中配对、确认实际按键或移动，并验证唤醒后重连；经典蓝牙耳机需单独验证配对和音频播放。分享日志前删去外设名称和设备 UUID。

## 名字的来历

一加平板 2 Pro 的代号是 `erhai`，本项目自己写的驱动和工具用 `Erhai` / `erhai-` 前缀。

很多驱动和启动参数以 `Piano` / `piano-` 开头（例如 PianoVideo、PianoA830、`piano-video=6`、`kern.piano_bootargs`）。它们来自 Leo Zhang 的 [UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro)，piano 是小米平板 8 Pro 的代号；这台平板与一加平板 2 Pro 同为 Snapdragon 8 Elite（SM8750）。这些驱动按钉住的上游版本取源码、再打本项目的补丁，所以沿用上游的名字，以便继续合入上游的修复。名字里的 piano 不表示它们只适用于小米平板。来源和许可见 [NOTICE](../NOTICE)。
