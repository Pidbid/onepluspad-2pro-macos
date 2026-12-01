<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 在 x86_64 Linux 上构建

[English](BUILD.en.md)

安装、升级和恢复见[安装说明](INSTALL.md)。SDK 的 `settings_sha256` 仅校验 `SDKSettings.json`，不校验整个 SDK；获取来源为锁文件所列 Apple Developer Downloads。

在 x86_64 Linux 上于本仓目录运行 `tools/build`。主机需要 Python 3.12 以上、Git、GNU patch、GNU tar、cpio、dpkg-deb、make、C 编译器和 gcc-13、静态 busybox、x86_64 QEMU 及可读写的 `/dev/kvm`、mtools、libelf 运行库，以及本用户可用的 Docker 守护进程，且它能以 SYS_ADMIN、SYS_PTRACE 和 `seccomp=unconfined` 启动容器（Apple 链接器容器；rootless Docker 和 Podman 可能拒绝）。Docker 拒绝超过主机核数的 CPU 配额，而有几个构建容器要 8 个，所以主机至少需要 8 个 CPU。Ubuntu 24.04 上：`sudo apt install git patch tar cpio dpkg make gcc gcc-13 busybox-static qemu-system-x86 mtools libelf1t64 python3-cryptography liblzfse1 docker.io fastboot`。`tools/build bundle` 在第一步之前查完这些、磁盘空间和 Apple 输入，一次列出全部问题。输入和输出目录均放在仓外。内核、驱动、板级固件在固定 Ubuntu 快照的本地 x86_64 容器里编译。复用上游源码缓存时，构建启动镜像预留约 8 GiB 工作空间。系统卷另外需要 Apple 输入和根镜像的空间。下载 IPSW 成员需要 Python cryptography 包，解密 AEA 成员还需要 liblzfse。更换源码或锁文件后使用新的输出目录。

## 目标平板的内存表

在目标平板上运行 Ubuntu，将 ABL 设备树直接传给构建主机上的提取器。输出 JSON 只含物理 DDR 区间、ABL 授权区及其与固定保留区的交集，省去设备身份与校准信息。

```sh
ssh user@tablet 'sudo -n cat /sys/firmware/fdt' | \
  python3 tools/erhai-memory.py --fdt /dev/stdin --output /path/to/inputs/erhai-memory.json
```

平板没装 Ubuntu 时，由 `tools/build bundle --serial DEVICE_SERIAL` 通过 RAM 安装器只读取出，见[独立安装器与安装包](#独立安装器与安装包)。`firmware`、`boot`、`desktop` 和 `bundle` 目标默认读取此文件。可用 `--memory-map /path/to/map.json` 指定同一目标机的另一份内存表。不同内存容量的机型分别取图。固件和 XNU 将内核集合放在首段高位授权区，跳过跨度内的洞，并在 EFI 交接后回收可用低页。最终 EFI 图保留 Runtime 与仍在使用的设备缓冲，内核按实际接管的低页计入 VM。安装包记下构建所用内存表的摘要；安装和升级在写入之前与平板实际的内存表比对，不符就拒绝。换平板或换内存容量的机型，要重新构建安装包。

## 完整桌面构建

要生成安装包，直接运行[`tools/build bundle`](#独立安装器与安装包)，它包含这一步。按下表准备输入后，在本仓运行一条命令。使用新的输出目录和支持稀疏文件的 Linux 文件系统。源码、工具链、固件、图形库、APFS 系统卷和启动镜像全部在本地构建。除输入归档和 Docker 镜像外，建议预留约 70 GiB 工作空间。

```sh
tools/build desktop --inputs /path/to/inputs --output /path/to/build --persistent-data
```

产物为 `boot-persistent.img`、专用系统分区的 `desktop/volumes/root.img`、初始 Data 的 `desktop/volumes/scratch-data.img` 和项目映像 `desktop/volumes/scratch-project.img`。启动镜像已包含压紧的 Data 种子、项目映像（项目自己的组件，启动时只读叠在项目专属的目录上）及其对应的 `graphics.trustcache`。持久配置单独编译打开 Data 写入的 UFS 驱动并设置对应启动参数。驱动同时核对 Apple APFS 类型和本板 `macos_data` 分区名。省略 `--persistent-data` 则得到 `boot.img`，使用易失 Data 与只读 UFS 驱动。

默认配方创建本地账户 `erhai`，初始密码 `yzddmr6`，启用自动登录并跳过系统设置助理，开机直接进入桌面。指定自己的账户设置或其他文件可传入 `--recipe /path/to/private.toml`。输出含账户数据，以及本地组装的 Apple 和原厂组件，请保存在本地。构建仅生成主机文件，不操作平板。

### 实验：观察 Apple 账户相关服务

默认桌面通过内核启动参数阻止 `/usr/libexec/mobileactivationd` 执行，并在 Data 种子中让 launchd 禁用 `com.apple.apsd`。实验配方移除这两项限制。保留现有私有桌面配方的本地账户设置，将下面的布尔值加到 `[settings]` 中。已有该表时只添加键值行。

```toml
[settings]
apple_account_services = true
```

在新的输出目录构建易失 Data 桌面。生成的 `boot.img` 可用于临时启动，原来安装的 Data 卷不会自动迁移。若用底层 `tools/build boot --data-seed …` 重新打包，也须用 `--recipe` 传入生成该种子的同一份配方，使启动参数与种子设置一致。

```sh
tools/build desktop --inputs /path/to/inputs --output /path/to/new-account-test \
  --recipe /path/to/private.toml --reset-after 0
```

临时启动后，可在平板终端查看 apsd 的禁用覆盖项和两个服务的当前状态，无需输入账户凭据。

```sh
launchctl print-disabled system | grep -F '"com.apple.apsd"'
for label in com.apple.apsd com.apple.mobileactivationd; do
  launchctl print "system/$label" | awk -v label="$label" '/^[[:space:]]*state = / {print label, $0; exit}'
done
```

上游内核补丁记录了 `mobileactivationd` 每 15 秒崩溃一次，`dealwith_activation` 报 `Failed to validate OIC` 和 `Invalid UIK/UCRT`。这是默认阻止该进程的原因。若在本机观察到同样的循环，请结束实验，改用默认配方的临时镜像。 [上游补丁 0035](https://raw.githubusercontent.com/Droid-VM/macOS-DroidVM/abcbc18f4791b9cd4a3b2a52c92ef8382435376d/patches/xnu-12377/0035-k27-deny-exec-exec-of-the-listed-paths-fails-with-EP.patch)

第一条没有输出表示未列出 apsd 的显式覆盖项。服务可以按需启动，单次查询仅反映当时状态。此实验保留其余服务限制，设备仍缺少 Secure Enclave 和 AppleKeyStore 密钥包。Apple 账户登录、iCloud 与 App Store 均未经实机验证。

## 从 ESP 加载桌面

`boot` 与 `desktop` 默认在 300 秒后复位。`--reset-after 0` 启用常驻模式，启动守卫在 180 秒检查 WindowServer 是否已执行，早期故障复位后回到默认 Ubuntu。

```sh
tools/build desktop --inputs /path/to/inputs --output /path/to/build --esp --persistent-data --reset-after 0
```

此次构建生成 `boot-esp-persistent.img` 和独立的 `BOOT.BIN`。前者包含 shim、板级 UEFI 和 ABL 设备树，后者包含 KC、Apple 设备树、Data 种子和信任缓存。省略 `--persistent-data` 时启动镜像名为 `boot-esp.img`。`tools/build boot` 同样接受 `--esp`，可传入已有的种子与信任缓存。两种 Data 配置均将本次选择的载荷写到输出目录的 `BOOT.BIN`。

ESP 固件单独构建到 `firmware-esp/`，产物为 `erhai-esp.fd`。已有输出目录中的内核、匹配的内核集合、图形和系统卷可继续使用。UFS 读盘源码按 `pins/ufs-loader.lock.toml` 获取，离线可提供 `inputs/git/sunuefi`。UEFI 按 GPT 类型及 `macos_esp` 名称识别只读窗口，从 FAT32 文件 `EFI/DARWIN/BOOT.BIN` 读取载荷。

需要生成本地 FAT32 分区镜像时，安装 mtools，从目标设备现有 GPT 取 ESP 的首块及块数（均为 4096 字节块），代入以下命令。工具从生成的镜像读回载荷并校验 SHA-256。

```sh
tools/esp-image /path/to/build/BOOT.BIN /path/to/build/esp.fat \
  --first-lba "$esp_first_lba" --blocks "$esp_blocks"
```

## 输入

克隆包含 C.34 的 UEFI 配置、四个 Adreno 固件和六个 WCN7860 文件，位于 `firmware/vendor/erhai/`。构建直接读取并核对这十一项。原厂分区、成员路径和 SHA-256 见[固件清单](../pins/vendor-firmware.lock.toml)。需要从原厂系统复原这些文件时，见[复原随仓的原厂固件](#复原随仓的原厂固件)。

本地输入放在 `--inputs` 指定的目录。构建按需下载其余固定依赖。版本、URL、文件名和 SHA-256 见 `pins/kernel-build.lock.toml`、`pins/apple.lock.toml` 和 `pins/firmware.lock.toml`。

| 输入目录内的路径 | 来源和用途 |
|---|---|
| `iPhoneOS26.5.sdk/` | Xcode 26.5 的 iPhoneOS SDK，位于 `Contents/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/`，供 XNU 使用。在 Linux 上用 `tools/apple-sdk` 从 `.xip` 取出（见[下文](#在-linux-上取得-apple-sdk)）。 |
| `MacOSX26.1.sdk/` | Xcode 26.1 的 macOS SDK，位于 `Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/`，供内核扩展和桌面程序使用。在 Linux 上用 `tools/apple-sdk` 取出；从 Mac 复制时复制 SDK 目录内容并保留内部符号链接。 |
| `Kernel_Debug_Kit_26.5.2_build_25F84.dmg` | Apple Developer Downloads 的同版 KDK（需要登录）。`.dmg` 原样放在此处：构建在 Linux 上直接读取它并核对 SHA-256。 |
| `erhai-memory.json` | 本机内存表，见[上文](#目标平板的内存表)。 |
| `erhai-ecid` | 本机在 Apple 设备树里的 ECID，16 位十六进制数。XNU 由它算出硬件 UUID，所以它跟输入目录走，换构建目录不变。首次构建时随机生成并写入，不由序列号派生（ECID 在系统里人人可读）。已有的文件原样使用；重装或升级时保留这个文件，平板的硬件 UUID 就不变。 |
| `CLTools-052-59890.pkg` | 可选，固定版 Apple Command Line Tools 软件包。构建从中提取内核运行库。 |
| `apple/<构建号>/<文件名>` | 可选，从 Apple 锁文件指定的同版 IPSW 提取的成员。内核集合使用 `26A434/kernelcache.release.vma2` 和 `26C5035r/kernelcache.release.mac17j`。系统卷的 Apple URL 失效时，提供 26C5035r 的三个系统镜像（明文名见锁文件）、静态信任缓存以及 System 和 App 信任缓存。 |
| `erhai-kernel-image.deb` | 可选，锁定的一加 Linux 内核包。打包器从其中的 v4 vendor boot 镜像提取 ABL 设备树并核对 SHA-256。 |

离线构建可以把其余锁定文件按 `filename` 放入输入目录。容器配方的缓存名为 `Dockerfile`。可选的 Git 缓存放在 `git/` 下，名称为 `builder`、`xnu`、`bootstrap_cmds-linux`、`cctools-port-linux`、`refer-libdispatch`、`refer-libplatform`、`refer-AvailabilityVersions`、`ArmCpu`、`ArmDTPlatform`、`native`、`IONetworkingFamily`、`lzfse`、`board-patch`、`DarwinBoot`、`UniXNU` 和 `soc-dts`。`git/uefi/` 是 UEFI 源码及按固件锁文件路径检出的子模块。XNU 补丁的缓存路径是 `kernel-patches/<sha256>`。构建器的固定提交和它自己的锁文件确定 Linux 工具适配层、cctools、MIG、平台库和生成的 IIG 头文件。

### 在 Linux 上取得 Apple SDK

从 Apple Developer Downloads 下载 Xcode 26.5 和 Xcode 26.1 的 `.xip`（链接见 `pins/kernel-build.lock.toml`，需要登录），用一条命令取出：

```sh
tools/apple-sdk --inputs /path/to/inputs Xcode_26.5_Apple_silicon.xip Xcode_26.1_Apple_silicon.xip
```

`.xip` 是 xar 归档，其 `Content` 成员是 cpio 归档的 pbzx 流。工具并行解压这个流，由 GNU cpio 只留下 `iPhoneOS*.sdk` 和 `MacOSX*.sdk` 目录，再按 `SDKSettings.json` 的 SHA-256 与锁文件一致才装入输入目录。其他版本的 SDK 报告后丢弃，已就位的 SDK 跳过，只保留 SDK 目录。之后不再需要 Xcode 归档。Command Line Tools 的 `.pkg` 是同样的 xar、pbzx、cpio 层次，也能这样读取；其中的 macOS SDK 同样只有与锁文件一致才采用。

### 复原随仓的原厂固件

常规构建不需要这一步。以下命令在单独的输入目录里从原厂输入复原随仓的十一项 C.34 通用固件（一份 UEFI 配置、四个 Adreno 固件和六个 WCN7860 文件），供比对或维护。

从平板的 Ubuntu 复原 UEFI 配置与 GPU 固件：

```sh
python3 tools/stock-inputs.py --ssh user@tablet --inputs /path/to/inputs
```

平板需要 Python 3、`lsblk` 和 SSH 访问，压缩的固件用平板上的 `zstd` 解包。SSH 账户须能读取活动 UEFI 分区，直接读取权限不足时工具尝试 `sudo -n cat`，分区属性必要时用只读的 `sudo -n blkid -p` 查询；输出都留在构建主机。工具从内核命令行、bootconfig 和设备树核对活动槽；这台设备的引导器有时省略槽号，这时按两个 boot 分区的 GPT 活动位和不可启动位识别唯一的活动槽，再从对应的 `uefi_a` 或 `uefi_b` 提取 `SecParti.cfg`。GPU 固件从 `/usr/lib/firmware/qcom` 读取，包括 `sm8750/erhai` 下该型号签名的 ZAP；通用 Linux 固件即使同名，内容也可能与 C.34 不同。工具列出仍缺的文件，已核对成功的输入可以继续用。

从固定版完整 OTA 复原全部十一项：准备官方完整更新包 `OPD2413_11.C.34_1340_202607031844`，工具按[锁文件](../pins/firmware.lock.toml)校验整个归档。厂商 CDN 链接可能需要重新签发，已下载的同版完整 ZIP 可以直接用。

```sh
python3 tools/stock-inputs.py --ota /path/to/C.34-full.zip --inputs /path/to/inputs
```

`--ssh user@tablet` 和 `--ota` 可以在同一条命令里一起给。工具按缺项选取 OTA 中的 `uefi`、`vendor`、`modem`、`odm` 分区，核对后清理临时文件。它用 `mcopy` 读 modem 的 FAT，用 `fsck.erofs` 提取 ODM 和 vendor 的 EROFS；主机缺这些程序时，把固定的 Ubuntu 包解到临时目录使用，离线时提供 [Wi-Fi 锁文件](../pins/wifi.lock.toml)所列的 `mtools`、`erofs` 包。它复用 PATH 中哈希匹配的 `payload_dumper`，或者取得固定的 x86_64 Linux 版 [payload-dumper-rust 0.8.4](https://github.com/rhythmcache/payload-dumper-rust/releases/tag/payload-dumper-rust-v0.8.4) 校验后临时使用，离线时把 `payload_dumper-linux-x86_64.zip` 放进输入目录；摘要见[工具锁文件](../pins/image-tools.lock.toml)。Wi-Fi 从 `modem:/image/peach` 取 `amss20.bin`、`phy_ucode20.elf`、`aux_ucode20.elf`、`qdss_trace_config_v2.cfg`，从 `odm:/etc/wifi/peach` 取 `bdwlan.elf`、`regdb.bin`，存到 `inputs/firmware/WCN7860/`，大小和 SHA-256 见[板级清单](../boards/erhai/board.toml)。只采集 Wi-Fi 可以用 `tools/wifi-stock.py --ota /path/to/C.34-full.zip --inputs /path/to/inputs`。

仓内 `firmware/vendor/erhai/audio/` 还有 odm 的 AW88261 型号配置。构建时校验它的 SHA-256，编进音频驱动；功放的电压和电流校准值在启动时从各芯片的 efuse 读取。[成员与来源](../pins/audio.lock.toml)

### 复用 Apple 加密镜像

把锁文件指定的 `.dmg.aea` 放在 `inputs/apple/<构建号>/`。已有对应的 Apple FCS PEM 时，放进 `inputs/apple/<构建号>/keys/<完整 .aea 文件名>.fcs.pem`。构建器核对密文和密钥摘要，在输出目录解密；没有本地密钥时从 Apple 获取。已解密的镜像也可以按锁文件的明文名放在同一构建号目录。[Apple 成员及摘要](../pins/apple.lock.toml)

## 内核、固件和启动镜像

```sh
tools/build boot --inputs /path/to/inputs --output /path/to/build
```

入口构建打过补丁的 arm64e XNU，链接 ArmCpu、ArmDTPlatform，编译原生驱动，链接 mac17j 内核集合，再编入带 DarwinBoot 的板级 UEFI。产物 `boot.img` 为临时启动用的 Android v2 镜像。不提供 Data 种子时执行诊断内核启动。仅构建一个组件可将目标改为 `kernel`、`collection` 或 `firmware`，对应产物为 `builder/out/k27/kernel.macho`、`kernelcollection.bin` 和 `erhai.fd`。

打包已配好的桌面时，加 `--data-seed /path/to/scratch-data.img --project-image /path/to/scratch-project.img --trust-cache /path/to/graphics.trustcache --root-image /path/to/root.img`。种子、项目映像和信任缓存须与准备好的系统卷匹配。这份启动配方使用易失 Data，UFS 驱动的写入路径在编译时关闭。`desktop` 会自动生成相互匹配的输入。`boot` 提供种子和信任缓存时也可加 `--persistent-data`。

桌面构建先完成 bundle 元数据、签名和所有文件覆盖，再组装根镜像与 Data 种子，最后只读扫描这两个最终镜像中的 Mach-O，按 XNU 的 CodeDirectory 算法选择生成信任缓存。打包器读取实际生成的启动载荷，检查其中 Data 与扫描对象一致，并逐项核对嵌入的信任缓存；缺项会列出路径并使构建失败，候选不会覆盖已有产物。`inventory.json` 保存清单；`non-user-executable.json` 单列没有用户态 CodeDirectory 的 GPU 着色器、启动内核及未被选择的无签名 x86 FAT 切片（对应 ARM64 切片仍检查）。任何无签名 ARM64 用户程序都会失败。直接调用 `tools/boot-build-kc.py` 打包 Data 时也必须提供 `--root-image` 和最终扫描生成的 `--trust-inventory`。外部 Data 卷初始化后如另行替换程序，必须按替换后的内容重新生成信任缓存。

## APFS 系统卷

构建主机需要 x86_64 QEMU、可访问的 `/dev/kvm`、busybox-static、GNU tar、cpio、make、gcc-13、dpkg-deb，以及内核工具使用的 libelf 运行库。`desktop` 和 `volumes` 从固定 Ubuntu 快照取得辅助虚拟机的内核镜像、通用头文件及 amd64 generic 头文件，将三份包（约 31.5 MiB）解到输出目录，再编译 APFS 模块。构建主机可以继续使用自己的内核。离线构建时，将 `pins/image-tools.lock.toml` 中三项 `guest.debs` 的文件按原名放在 `--inputs` 目录。APFS 读写在一次性 Linux 辅助虚拟机内对本地镜像执行。

```sh
tools/build volumes --inputs /path/to/inputs --output /path/to/build
```

产物为 `volumes/root.img`（OS 和 SystemOS）、`volumes/data.img`（默认 50 GiB 的稀疏 APFS）、`volumes/scratch-data.img`（压紧的内存种子）、`volumes/scratch-project.img`（压紧的项目映像，配方里有 `volume = "Project"` 的文件时生成）和 `volumes/apple.trustcache`（Apple 模块）。可用 `--data-size-mib` 改 Data 容量。账户设置和本地文件覆盖通过私有 `--recipe /path/to/desktop.toml` 提供。APFS 工具可从锁定的 Git 提交构建，也可在输入目录放入对应的 `apfsprogs-1bd1c1c2.tar.gz` 和 `linux-apfs-rw-03187127.tar.gz`。

## 图形用户态源码

```sh
tools/build graphics --inputs /path/to/inputs --output /path/to/build
```

`metal` 从固定的 NativeMetal、metal2vulkan 和构建器源码应用项目补丁，编译支持单平面 IOSurface 的前端、插件入口、错误报告模块和 arm64e Rust 静态桥接库。前三个对象位于 `metal/`，桥接库位于 `metal/builder/out/metal/bridge/target/arm64e-apple-darwin/release/`。在线构建从 Rust 官方源取得固定日期的 nightly，通过 Cargo.lock 获取 crates。离线可提供 `git/NativeMetal`、`git/metal2vulkan`、标准 `rustup/` 和 `cargo/` 缓存（含 rust-src 和 crates 注册表）。

`turnip-source` 取锁定的上游 Mesa，按顺序打上 `userland/turnip/patches` 里的补丁（每个文件写明来源），再准备原生驱动 ABI 头文件，输出位于 `turnip/mesa` 和 `turnip/abi`。可提供 `git/mesa` 作为本地镜像。`turnip` 使用 Darling 内的 Apple ld-classic 编译链接 arm64e 动态库。`graphics` 另外链接原生 Metal bundle，用固定版本的 rcodesign 完成封装签名，并构建固件加载器和 Metal 探测工具，输出位于 `graphics/`。本段可选的本地下载缓存为 `debs_20260608.zip` 和 `apple-codesign-0.29.0-x86_64-unknown-linux-musl.tar.gz`。Darling 在独立本地 Docker 容器中使用 SYS_ADMIN 和 SYS_PTRACE 运行。Linux 交叉编译器通过本地链接请求套接字调用 ld-classic。

## 内核源码

```sh
python3 tools/xnu-tree sync /path/to/xnu
```

内核锁文件和补丁序列确定 Apple 提交、导入补丁的哈希和本地补丁顺序。已有输入时，加 `--cache /path/to/kernel-patches --reference /path/to/xnu-git` 复用。在生成的树里修改并提交后，运行 `python3 tools/xnu-tree export /path/to/xnu` 导出提交。

追加仅修改实现的 XNU 补丁后，可运行 `tools/build kernel-update --inputs /path/to/inputs --output /path/to/build`，将干净的派生树快进并增量编译改动的内核对象。再运行 `boot` 或 `desktop` 重链集合。存储驱动源码及共用存储头文件的改动会触发对应对象重编。更换工具链、内核头文件、图形源码或账户及卷配方时，使用新的输出目录。

## 共存所用的 Ubuntu 内核

合体镜像打包入口会自动构建 Ubuntu 的 arm64 Image。单独构建或复用缓存时运行：

```sh
python3 tools/boot-build-linux.py --inputs /path/to/inputs --output /path/to/linux
```

产物为 `/path/to/linux/Image`。构建从锁定的 Erhai deb 中提取完整 IKCONFIG，在固定的 Ubuntu 24.04 amd64 容器里用 GCC 13、binutils 2.42、Rust 1.85 和 bindgen 0.71.1 编译。源码取自 linux-sm8750 的固定提交，本地补丁使 RPMh 驱动在首次启用已通电的稳压器时保留固件电压。构建核对配置、kernelrelease、导出符号表和 Image 的 SHA-256。Ubuntu 继续使用发行版模块、完整 initramfs 和原始命令行。

首次构建可联网取得输入。离线时预载 `pins/linux-build.lock.toml` 指定的 Ubuntu 容器，将锁定的 deb、Rust 和 bindgen 归档按文件名放入 `--inputs`，并在 `git/linux` 提供含指定提交的 Git 仓。Ubuntu 工具包文件名与 SHA-256 见 `pins/linux-toolchain-debs.sha256`。同一输出目录可增量重建。

## 在现有 Data 卷上增加 Wi-Fi

新建 `desktop` 已包含 PianoWifi、PianoWifiEthernet、WCN7860 固件、固件加载器、supplicant、桌面开关、CoreWLAN 入网程序和 launchd 服务。为已有持久 Data 单独构建内核集合和 Wi-Fi 安装文件时，传入当前使用的信任缓存：

```sh
tools/build wifi --persistent-data --inputs /path/to/inputs --output /path/to/build \
  --trust-cache /path/to/current.trustcache
```

产物为 `kernelcollection-persistent.bin`、`wifi/install.tar` 和 `wifi/wifi.trustcache`。合并后的信任缓存保留原有模块，加入四个 Mach-O 程序的 CDHash。打包时使用这一套内核集合与信任缓存，并沿用原 Data 种子。桌面启动入口设置 `piano-wifi=8 piano-wifi-iova=1 piano-wifi-apple80211=1 piano-wifi-native-boot=1 piano-wifi-phy=2`。桌面开关及入网程序从 PianoWifi80211 查询实际 BSD 接口名。

在 macOS 上以 root 执行 `/usr/bin/tar -xpf /path/to/install.tar -C /`，将 16 个 Wi-Fi 文件装入 Data。下次用匹配内核集合及信任缓存启动时，launchd 自动加载服务。若当前系统已经使用这套内核集合及信任缓存，解包后可直接注册：

```sh
for job in com.unixnu.piano-wifi-join com.unixnu.piano-wifi-supplicant \
           com.unixnu.piano-wifi-controls org.erhai.wcn7860-firmware \
           com.unixnu.piano-airportd-kick; do
  /bin/launchctl bootstrap system "/Library/LaunchDaemons/$job.plist"
done
```

回退时恢复此前的启动载荷，并删除 `tar -tf install.tar` 所列的 Wi-Fi 文件。如果安装前已有同名文件，请先备份。网络凭据保存在 macOS 本机。离线编译可提供 `inputs/git/wifi` 固定源码缓存。[Wi-Fi 源码及工具锁](../pins/wifi.lock.toml)

## 通过 USB NCM 传输安装包

桌面启动参数 `piano-usb-net=1` 启用 USB 以太网。在 Linux 构建主机上连接平板，为 NCM 接口添加临时 IPv6 链路本地地址，并在该接口提供安装包。

```sh
ncm=$(ip -o link | awk '/link\/ether 02:50:49:41:4e:03 / {gsub(/:$/, "", $2); print $2; exit}')
test -n "$ncm" || exit 1
managed=$(LC_ALL=C nmcli -g GENERAL.NM-MANAGED device show "$ncm" 2>/dev/null) || managed=no
if [ "$managed" = yes ]; then sudo nmcli device set "$ncm" managed no || exit 1; fi
sudo ip link set "$ncm" up && sudo ip -6 addr add fe80::1/64 dev "$ncm" nodad || exit 1
python3 -m http.server 8765 --bind "fe80::1%$ncm" --directory /path/to/build/wifi
```

macOS 会自动配置链路本地地址。按设备端 MAC 找到 NCM 接口，用该接口下载文件。

```sh
ncm=$(/sbin/ifconfig -a | awk '/^[^[:space:]]/ {n=$1; sub(/:$/, "", n)} /ether 02:50:49:41:4e:02/ {print n; exit}')
test -n "$ncm" || exit 1
/usr/bin/curl --noproxy '*' --interface "$ncm" -fS "http://[fe80::1%25${ncm}]:8765/install.tar" -o /private/tmp/wifi-install.tar
```

传输结束后，在 Linux 主机按 Ctrl-C 停止服务，在同一终端删除临时地址并恢复原有的 NetworkManager 管理状态。

```sh
sudo ip -6 addr del fe80::1/64 dev "$ncm"
if [ "$managed" = yes ]; then sudo nmcli device set "$ncm" managed yes; fi
```

### 内置扬声器与 ADSP 固件

`ErhaiAdsp` 启动时通过 `NativeUfs` 只读加载平板自己的原厂 `modem_a` 分区里的分段 ADSP 和 DTB 镜像（读不到再用 `modem_b`），所以构建不打包 ADSP 固件。功放配置编进了音频驱动，不需要另装文件。WCD9390 双麦通过标准系统音频接口提供 48 kHz 双声道输入，板级路由来自 `board.toml`，不需要额外提取固件。[音频输入清单](../pins/audio.lock.toml)、[双麦来源清单](../pins/audio-input.lock.toml)

## 蓝牙与待机（WCN7860 / `s2idle`）

桌面构建默认包含 `PianoBluetooth`（直接从原厂 `bluetooth_a` 分区加载 WCN7860 固件）、`PianoPolicy` 及 `s2idle` 系统待机支持（`piano-sleep=1 piano-policy=2 piano-bt=5`）。为已有持久 Data 单独构建内核集合与蓝牙用户态安装包时，传入当前信任缓存：

```sh
tools/build bluetooth --persistent-data --inputs /path/to/inputs --output /path/to/build \
  --trust-cache /path/to/current.trustcache
```

产物为 `kernelcollection-persistent.bin`、`bluetooth/install.tar` 和合并 5 个蓝牙 Mach-O CDHash 的 `bluetooth/bluetooth.trustcache`。在 macOS 上以 root 执行 `/usr/bin/tar -xpf /path/to/install.tar -C /`，下次使用匹配的内核集合与信任缓存启动时由 launchd 自动挂载蓝牙运行视图。并行度默认按 `ERHAI_BUILD_JOBS` 或宿主全部 CPU 核数设置。

## 原生显示（DPU 零拷贝与 PCC）、硬件视频解码、传感器与 USB 主机

桌面启动配方默认启用以下四项原生子系统（当命令行超过 1023 字节时，`tools/boot-build-kc.py` 自动将溢出参数写入 ADT `/chosen/piano-boot-args`，由 XNU `PE_boot_args_extend()` 合并至 4096 字节缓冲区）：

- **原生显示链（`PianoDpu` + `NativeGopDisplay`）**：启用 4 条 VIG 管线零拷贝 `'&BGA'` 帧翻转（`piano-dpu=2 piano-dpu-flip=4 native-gop-display-flip-lossless=1`）与 DSPP 色彩矩阵（`piano-dpu-pcc=1`，适配 macOS 27.3 120 字节 `IOMFBColorFixedMatrix`），ADT `gop.toml` 声明面板物理尺寸 `274x193 mm`。
- **硬件视频解码（`PianoVideo` SM8750 Iris VPU 3.5 + VideoToolbox）**：启用 `piano-video=6`；硬件解码器默认不接入 VideoToolbox（`piano-video-vt=0`），逐帧对照软件参考验证通过后，可以运行时 `sysctl -w kern.piano_video_vt=1` 打开。从本机原厂镜像或 Linux `/lib/firmware/qcom/sm8750/erhai/vpu35_4v.mbn` 提取对应哈希的 `vpu35_4v.mbn`（见 `boards/erhai/board.toml` `[video]` 与 `pins/video.lock.toml`），放入 `macos_esp` 的 `/EFI/DARWIN/FIRMWARE/PianoVideo/vpu35_4v.mbn`。
- **传感器、自动亮度与自动旋屏（`PianoSensors` + `PianoBacklight` + `PianoAuto`）**：启用 `piano-sensors=4 piano-backlight-auto=1 piano-rotate=3`。安装器和 `update` 会自动读取本机校准、生成私有 `erhai-sensors.pack` 并写入 `macos_esp` 的 `/EFI/DARWIN/erhai-sensors.pack`；手动生成用 `python3 drivers/soc/sensors/make-erhai-sensor-pack.py`（**切勿提交到公开仓**）。自动旋屏守护进程 `piano-rotated` 与 `ErhaiTouchHID` 四角度触控旋转默认随 `desktop` 构建；为已有持久 Data 单独生成旋屏安装包与信任缓存可执行 `tools/build rotate --persistent-data --inputs /path/to/inputs --output /path/to/build --trust-cache /path/to/current.trustcache` 并以 root 解包 `rotate/install.tar` 到 `/`。
- **USB-C 主机角色与 Apple xHCI（`PianoUsbHost` + `PianoXhciHost`）**：启用 `piano-usb-handoff=1 piano-usb-smmu=2 piano-usbhost=4 piano-usbhost-handoff=6 piano-usbhost-a2=1`，通过 `ErhaiPower` 共享 UCSI 与端口事件在设备模式（NCM/HID）与主机模式（`AppleUSBXHCI` A2 子类）间切换。

## 背光标定

Erhai 两颗 KTZ8868 使用随仓的 C.34 型号亮度表及同机原厂寄存器映射。构建自动生成匹配表，默认接入系统亮度调节和显示电源事件，无须从用户设备提取。表内 nits 为厂商标定，使用完整 2048 档范围；绝对出光亮度随面板而异。来源与哈希见 `pins/backlight.lock.toml`。

## 键盘盖

桌面构建自动包含键盘盖驱动及其共享 ADSP 依赖。键盘盖自身的 MCU 固件保留在外设中，无须用户提取或另外刷写；ADSP 通用固件已随仓提供。升级已有 Data 时，按上面的内置扬声器固件说明安装同一组 ADSP 文件即可。驱动处理固件服务启动、键盘连接与控制应答，系统可直接使用键盘、媒体键、Caps 状态及基础触控板。

## 版本标识

项目版本从根目录 `VERSION` 读取，提交号在构建时读取 Git HEAD。XNU、KC、相机 App 和 Data 种子共用此来源。用户可通过 `ioreg`、`uname -v` 及 `/Library/Application Support/onepluspad-2pro-macos/VERSION` 查版本；参见[怎么看版本](FAQ.md#怎么看版本)。

项目 bundle 的版权来自各驱动 JSON 描述文件的必填 `copyright` 字段；外部描述文件仍从钉住源码取得时，本地同名 JSON 只声明 bundle 元数据。相机使用 `APP_CONFIG` 中的同名字段。纯原创组件显式写空字符串，构建追加项目版权；缺字段或字段非字符串会失败。

## 独立安装器与安装包

安装主机仅需 Python 和 fastboot。安装包在 Linux 构建主机上用一条命令生成：

```sh
tools/build bundle --inputs /path/to/inputs --output /path/to/build \
  --layout dual --serial DEVICE_SERIAL
```

`--layout dual` 生成 Ubuntu 与 macOS 双系统的安装包，`--layout macos` 生成只装 macOS 的安装包。命令在第一步之前检查主机程序和库、Docker 及 Apple 链接器容器的权限、`/dev/kvm`、输出目录和 Docker 所在文件系统的剩余空间、内存表或 `--serial`，以及 Apple 输入及其 SHA-256，一次列出全部问题后退出，不开始构建。随后把本机 ECID 留在 `--inputs`（见[输入](#输入)），并先构建 XNU 内核：这一步用到 iPhoneOS SDK 和 KDK，Apple 输入有问题时几分钟内就停下。然后命令依次构建 Linux 内核和 RAM 安装器；然后构建桌面，固定为安装所用的配置（`--esp --persistent-data --reset-after 0`）；再封装直启 macOS 的 `boot_a`，双系统另加共存选择器；最后打包到输出目录的 `bundle-dual/` 或 `bundle-macos/`，并打印安装预览命令。Data 容量按布局和 root 实际长度自动计算：同一次构建先组装 root，再生成相应容量的 Data 种子。

`--inputs` 里没有内存表 `erhai-memory.json` 时，`--serial` 让命令在 RAM 安装器构建好之后、桌面构建开始之前，临时启动平板一次，只读取出内存表存入 `--inputs`，平板随后回到 fastboot。为此在开始前把平板置于 bootloader fastboot 并接好 USB，主机按[准备](INSTALL.md#准备)装好串口规则。已有内存表（例如按[上文](#目标平板的内存表)从 Ubuntu 取得）时可以省略 `--serial`，命令不碰平板。

在已经跑过 `desktop` 的输出目录上，内核、驱动、固件、图形库和系统卷按各自的输入核对后复用，Data 种子只在容量与布局不符时重建，随后重打 BOOT.BIN。Linux 内核按锁定的 SHA-256 复用 `linux/Image`。RAM 安装器、启动镜像和安装包每次重新生成，共需几分钟。同一输出目录先后打两种布局时，Data 种子和 BOOT.BIN 按后一种重建；先打好的安装包自带 BOOT.BIN，不受影响。加 `--dry-run` 先做上述检查，再只列出将执行的命令，以及 Data 种子会复用还是重建。

`--esp-files /path/to/esp-files` 把其他固件和本机校准文件按它们在 ESP 中的相对路径放入安装包，例如上文的硬件视频解码固件和传感器包。`--recipe` 的用法与 `desktop` 相同。

`--development` 打开 USB 调试通道：不需认证的 root shell 和远程 HID 输入，供开发者调试自己的测试机，主机通过 USB 读日志、截图、执行命令。默认关闭；它对插上 USB 线的任何人都开放，日常使用的设备不要打开。

安装包可能很大，且含 Apple 文件和本机输入，始终留在本地。使用方法见[安装](INSTALL.md#安装)。离线回归不触碰设备：

```sh
python3 tests/installer/test_install.py --logs /path/to/private-test-logs -v
python3 tests/installer/test_transport.py -v
```

第一条还可用 `--recorded-gpt /path/to/private-gpt-capture.txt` 输入同机 `sgdisk --print`、`--info` 和 `lsblk` 读数；源码夹具仅保留通用几何，真实设备 GUID 留在本地日志。

### 分步构建（开发者）

`bundle` 依次执行下面各步；单独修改或排查其中一步时可以手动运行。这些打包在 Linux 构建主机及固定容器里完成。内存安装镜像复用上节钉住的 Linux Image，无已装 Ubuntu 的依赖。BusyBox、发行版 `sgdisk` 及其运行库见 `pins/installer.lock.toml`，所有文件按锁下载和核对，不修改主机软件包。

```sh
python3 tools/installer-build --inputs /path/to/inputs \
  --linux-image /path/to/linux/Image --output /path/to/ram-installer
```

输出 `installer.img`、`initramfs.cpio.gz`、`initramfs.list`、`root/init` 和 `build.json`。RAM 环境通过 ACM 串口通信，不自动挂载内部文件系统；磁盘先设为只读。主机 900 秒没有发来命令，或一条命令运行满 900 秒时，它普通复位回到 fastboot（可用 `--session-seconds` 调整）；它还带、Gunyah 看门狗喂狗和明确的 `RESTART2("bootloader")` 回程工具。短时维护启动禁用深 idle，避免 hypervisor 在全机 idle 时冻结看门狗。首次用只读检查入口，必要时同时提取本机内存授权图：

```sh
python3 tools/install inspect --serial DEVICE_SERIAL \
  --installer-image /path/to/ram-installer/installer.img \
  --memory-output /path/to/memory.json
```

将该 JSON 作为桌面构建的 `--memory-map`；不再需要先从已装 Ubuntu 读取。准备匹配的 `root.img`、`BOOT.BIN`、Data 种子和生产配置 `boot-esp-persistent.img` 后，封装无选择器的 macOS 常驻入口：

```sh
python3 tools/boot-build-direct.py --inputs /path/to/inputs \
  --macos-image /path/to/build/boot-esp-persistent.img --output /path/to/direct
```

`direct/boot.img` 保留 ESP-loader 的 kernel 和 DTB，使用钉住的 A 槽容量、OS version、AVB 属性与回滚元数据封装；不含 Linux 或 pmsg 选择器。双系统另外按 [选择器文档](../boot/select/README.md) 生成 `sealed/boot.img`。新启动镜像先临时启动确认，再持久安装。

Data 容量须与目标布局和 root 实际长度一致。`tools/build desktop --layout dual`（或 `macos`）在组装 root 之后、生成 Data 种子之前自动取这个值，容量不符的已有种子会重建。手动指定 `--data-size-mib` 时先查询，打包时复用同一个值；更换 root 长度或布局时重新计算。

```sh
data_mib=$(python3 tools/installer-pack --print-data-size-mib --layout dual \
  --root /path/to/build/desktop/volumes/root.img)
```

```sh
python3 tools/installer-pack --inputs /path/to/inputs \
  --installer-image /path/to/ram-installer/installer.img \
  --root /path/to/build/desktop/volumes/root.img --payload /path/to/build/BOOT.BIN \
  --boot-macos /path/to/direct/boot.img --boot-dual /path/to/sealed/boot.img \
  --layout dual --data-size-mib "$data_mib" --version 0.1.0 --output /path/to/bundle
```

单系统使用 `--layout macos` 分别查询和打包，省略 `--boot-dual`。`--data-size-mib` 必须与生成 BOOT.BIN 的 Data 逻辑容量一致。用 `--esp-files /path/to/esp-files` 加入其他固件和本机校准文件，保持它们在 ESP 中的相对路径。打包生成 sparse root、1 GiB FAT ESP、BOOT.BIN、VERSION、启动镜像与 `install.json`；安装时按计算的 ESP LBA 修正 FAT hidden-sector 字段并转换为 sparse。VERSION 保存版本、原始 root 内容标识和 Data 长度，升级据此确认兼容性。原始 root 的零区域以 sparse FILL 表达，不能让旧文件系统内容残留在应为零的块中。

安装器的分区布局：GPT 由 RAM 环境的发行版 `sgdisk` 编辑，保留原厂前十四个分区及 `userdata` 的起点、类型、唯一 GUID 和属性；`userdata` 改为 16 GiB，其后按 8 MiB 对齐分配。双系统时 Linux 与 macOS 的总份额相等，差不超过 8 MiB；`linux_rootfs` 为 60 GiB，余下为 `linux_data`。`macos_root` 至少 48 GiB，以后更大的系统卷可以原地刷写，不用重新分区、清空 Data；完整 `root.img` 的逻辑长度更大时按它向上对齐，不能按稀疏文件的实际磁盘占用算。`macos_esp` 的类型必须是 EFI System，`macos_root` 与 `macos_data` 必须是 Apple APFS。

覆盖层容量：令 `N=ceil(Data逻辑字节数/4096)`，`macos_data` 至少需要 `4096*(1+ceil(N/32768)+N)` 字节。512 GB、48 GiB root 时，单装 macOS 的 Data 分区约 394.969 GiB，Data 容量 404435 MiB；双系统的 Linux 与 macOS 各约 221.984 GiB，macOS Data 分区约 172.984 GiB，Data 容量 177130 MiB。两种布局分别构建满容量的载荷，不自动扩大已有文件系统。ESP、完整 root 和 Data 初始化块用 `fastboot -S 256M flash` 写入 Android sparse 镜像。Data 种子在 `BOOT.BIN` 内；**不要向 `macos_data` 写入 APFS `data.img` 或 `scratch-data.img`**，安装只初始化覆盖层首块，之后由驱动展开种子。
