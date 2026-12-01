<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
[English](README.en.md)

# Erhai Camera 客户端

AppKit 窗口提供前后摄切换、实时帧预览和保存 PNG 到 `~/Pictures`。CLI 支持 `--status`、`--probe`、`--rear PNG`、`--front PNG`、`--frames N`；`--frames` 取 N 帧后保存最后一帧。`--probe` 依次启动两颗摄像头各取一帧，会打开传感器，不是只读寄存器探查。

在 App 里选定前摄或后摄，等预览出现后点击 **Record video** 开始录像，点击 **Stop recording** 停止。影片保存到 `~/Movies/Erhai-<UUID>.mov`，包含 Motion JPEG 视频轨，使用预览帧送达时的时间戳。这个版本只录画面，实际帧率取决于采集、转换和 JPEG 压缩速度。

停止录像、切换摄像头或退出应用时会保存影片，并在窗口仍打开时显示保存路径或错误。如果停止时写入速度跟不上采集，只保留已写入的画面。

在装有 Xcode 命令行工具和 FFmpeg 的 Mac 上，从仓库根目录运行 `python3 userland/camera/tests/test_recording.py -v` 可用合成帧检查文件、时间戳和解码颜色。实机验收时，前后摄各录一段可见运动，停止后用 QuickTime Player 打开界面给出的文件，核对画面、时长以及切换摄像头后的文件。

客户端依赖 PianoCameraUserClient ABI 2。取景采用相机提交帧的速度，不用界面定时器制造重复帧；30 fps 需要内核接收链与传感器达到该帧率。状态查询使用 ABI 1，对获准客户端开放。

Linux 构建环境须提供 `CC`（Clang）、`LD`（支持 Mach-O 的链接器）、`SDK`（macOS SDK 路径）和 `SIGNER`（rcodesign）。编译和链接均使用 arm64e，通过项目现有 Apple linker socket 支持认证重定位。

```sh
python3 build.py /path/to/output
python3 trust.py base.trustcache /path/to/output/install merged.trustcache
```

构建生成 `install/usr/local/bin/erhai-camera` 与 `install/Applications/ErhaiCamera.app`，采用 ad-hoc 签名并带 `com.unixnu.piano-camera.client` entitlement。将两个程序的 CodeDirectory 哈希合入启动 TrustCache，同时按原路径放入 Data 卷。无需开发者证书或 SystemExtension。
