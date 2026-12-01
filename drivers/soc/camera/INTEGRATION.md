<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
[English](INTEGRATION.en.md)

# 原生相机接线

## 板级输入

`boards/erhai/board.toml` 的 `[camera]` 节是板级参数的唯一来源，给出全部必需字段及九个供电记录的固定顺序；重复的 DOVDD/AVDD 记录对应同一物理电源，双摄由同一个 sequence lock 串行化。`board-header.py BOARD OUTPUT` 只读取传入的 TOML，不使用内置机型默认值。

后摄：CCI0 master 1，地址 0x36，GPIO115/116，MCLK1/GPIO90，复位 PPID 0x88c，PHY4/600 MHz。前摄：GPIO4/5 软件 I²C，地址 0x10，MCLK4/GPIO93，TLMM7 复位，PHY5/368 MHz。两颗均为四条数据通道、24 MHz MCLK。

专用轨：DOVDD ldob4/1800 mV；后摄 DVDD ldoi1/1200 mV、前摄 DVDD ldob11/1200 mV；AVDD ldob16/2800 mV。共享轨：后摄 ldoi3/880 mV、前摄 ldof1/880 mV，两颗均用 ldog3/1200 mV。共享轨按需开启，关闭相机绝不发 enable=0。对焦马达不参与当前固定焦点抓帧路径。

## 自动构建与打包

相机驱动、专用 App 和 CLI 已接入完整桌面构建，无需手改构建脚本。按[构建说明](../../../docs/BUILD.md)准备输入后，从仓库根目录运行：

```sh
tools/build desktop --inputs /path/to/inputs --output /path/to/build --esp --persistent-data --reset-after 0
```

该命令只生成主机上的镜像与安装文件。相机相关流程如下，`output` 指 `--output` 指定的仓库外目录：

1. `tools/build:extra_drivers()` 按 `pins/camera.lock.toml` 的固定提交取得公共头、SPMI/CmdDb 头与 `NativeKextGlue.cpp`，展开至 `output/camera/`。
2. `tools/build-support/drivers.py:extra_driver('camera')` 从板级 TOML 生成 `ErhaiCameraBoard.h`，调用 `build-kext.py`，输出至 `output/native-kexts/PianoCamera/` 并发布描述文件。
3. `tools/build-support/collection.py` 已将 `PianoCamera` 纳入 `MODULES`；bundle 为 `com.unixnu.driver.PianoCamera`，依赖 `ARMPlatformStandIn` 和 `PianoA830`，沿用集合读回的依赖校验。
4. `tools/build-support/utilities.py` 调用 `userland/camera/build.py`，编译、签名 App 和 CLI，生成 `output/utilities/install/` 与 `output/utilities/install.tar`。
5. `tools/build-support/desktop.py` 自动将安装清单纳入 Data 卷，并通过 `utilities.py:trust()` 把最终签名程序的 CDHash 合入桌面 TrustCache。

已有内核构建目录中可用 `tools/build camera --inputs /path/to/inputs --output /path/to/build` 更新附加驱动产物；`tools/build utilities` 使用同样的输入和输出参数更新用户态安装包。这两个组件目标不替代完整桌面的 KC、卷镜像与 TrustCache 打包。

## 驱动运行方式

编译使用当前 XNU C++ 配方、arm64e、`-Wframe-larger-than=6144 -Werror -fstack-usage`；公共锁头来自 `drivers/common/smmu/Sm8750SmmuLock.h`，共享锁与 multimedia vote 数组沿用已有提供者。

DMA 使用受管、物理连续的内存，每页检查 `pmap_valid_address`；启动时可预留内存，但不触碰相机 MMIO。当前实现不直接映射 board.toml 的 `camera`/`camera-2` 保留区，不需要新增保留内存条目。ISP 在用户态执行，内核不使用浮点。

正常生产启动不必加 `piano-camera` 参数：服务发布后等待客户端请求。`piano-camera=1` 明确运行只读 survey；`=2` 运行上电读 ID；`=3` 运行有界 RAW 抓帧；`=5` 明确运行 survey 后提供客户端服务。默认 native RGGB，黑电平 64，用户态 ISP 完成 180° 旋转。`piano-camera-full=1` 选择全尺寸，否则使用 binning。彩条模式未实现，显式请求会拒绝，不会把场景帧伪装成彩条。

## 专用 App 与 CLI

安装文件为 `output/utilities/install/Applications/ErhaiCamera.app` 和 `output/utilities/install/usr/local/bin/erhai-camera`。完整桌面配方将它们装入 Data 卷对应的 `/Applications/ErhaiCamera.app` 与 `/usr/local/bin/erhai-camera`，不安装相机 LaunchDaemon。目标与链接架构均为 arm64e，使用现有容器编译和 Apple linker socket；两个程序带 `com.unixnu.piano-camera.client` entitlement，通过 ABI 2 访问驱动。

App 提供前后摄选择、连续取帧预览与 PNG 保存。应用内的无声录像复用同一批预览帧，由 AppKit 压缩为 JPEG，交给 AVFoundation 写入 QuickTime 影片。CLI 支持 `--status`、`--rear PNG`、`--front PNG` 和 `--frames N`；后者取 N 帧后保存最后一帧，不生成视频。

CLI 的 `--probe` 会依次启动双摄取帧，不是 L1 survey。窗口关闭会取消接收并等待 worker 清理；内核 clientClose 也等待下电，超时返回错误，不谎报完成。真实 DMA 故障仍保留隔离资源，防止释放可能继续被硬件访问的内存。

## 支持范围

当前路径提供前后摄固定焦点抓帧与用户态 ISP。无声录像待平板验证。自动对焦和向第三方应用提供摄像头的 Core Media I/O 扩展仍待实现。

来源与许可已记录在仓库顶层 [NOTICE](../../../NOTICE)、[pins/camera.lock.toml](../../../pins/camera.lock.toml) 和各源文件中；组件来源细节见本目录的 `NOTICE.md`。
