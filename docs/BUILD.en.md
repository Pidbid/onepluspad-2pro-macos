<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Building on x86_64 Linux

[中文](BUILD.md)

Installation, upgrades and recovery are in [installation](INSTALL.en.md). SDK `settings_sha256` checks only `SDKSettings.json`, not the entire SDK; acquisition sources are the Apple Developer Downloads pages in the lockfile.

Run `tools/build` from the clone on x86_64 Linux. The host needs Python 3.12+, Git, GNU patch, GNU tar, cpio, dpkg-deb, make, a C compiler and gcc-13, a static busybox, x86_64 QEMU with read and write access to `/dev/kvm`, mtools, the libelf runtime, and a Docker daemon this user can reach that starts containers with SYS_ADMIN, SYS_PTRACE and `seccomp=unconfined` (the Apple linker container; rootless Docker and Podman may refuse). Docker refuses more CPUs than the host has, and several build containers request 8, so the host needs at least 8 CPUs. On Ubuntu 24.04: `sudo apt install git patch tar cpio dpkg make gcc gcc-13 busybox-static qemu-system-x86 mtools libelf1t64 python3-cryptography liblzfse1 docker.io fastboot`. `tools/build bundle` checks all of this, the disk space and the Apple inputs before its first step and lists every problem at once. Keep the input and output directories outside the repository. The kernel, drivers and board firmware compile in a local x86_64 container built from a fixed Ubuntu snapshot. Allow about 8 GiB of working space for a boot image with cached sources. System volumes require additional space for the Apple inputs and root image. Install the Python cryptography package for IPSW downloads and liblzfse when decrypting AEA members. Use a fresh output directory after changing a source or pin.

## Target memory map

Collect the ABL device tree from Ubuntu on the specific tablet. Pipe it into the host extractor to keep only physical DDR banks, HLOS memory grants and reserved intersections. The resulting JSON contains no serial number, calibration data or boot identity.

```sh
ssh user@tablet 'sudo -n cat /sys/firmware/fdt' | \
  python3 tools/erhai-memory.py --fdt /dev/stdin --output /path/to/inputs/erhai-memory.json
```

Without Ubuntu on the tablet, `tools/build bundle --serial DEVICE_SERIAL` reads it through the RAM installer, read-only; see [Standalone installer and bundle](#standalone-installer-and-bundle). The `firmware`, `boot`, `desktop` and `bundle` targets use this file by default. Use `--memory-map /path/to/map.json` to select another saved map from the same tablet. Collect a separate map for each RAM variant. Firmware and XNU put the collection in the first high grant, exclude its holes, and reclaim eligible low pages after the EFI handoff. The final EFI map preserves runtime and active device buffers. The kernel counts outside pages once they enter the VM. The bundle records a digest of the memory map it was built with; installation and update compare it with the tablet's actual map before writing and refuse on a mismatch. Build a new bundle for another tablet or another memory size.

## Complete desktop build

To produce an install bundle, run [`tools/build bundle`](#standalone-installer-and-bundle) instead; it includes this step. After placing the inputs below, run one command from this clone. Use a fresh output directory and a Linux filesystem that supports sparse files. The build stages sources, compilers, firmware, graphics libraries, APFS volumes and the boot image locally. Allow about 70 GiB of free working space in addition to input archives and Docker images.

```sh
tools/build desktop --inputs /path/to/inputs --output /path/to/build --persistent-data
```

The results are `boot-persistent.img`, `desktop/volumes/root.img` for the dedicated system partition, `desktop/volumes/scratch-data.img` for initial Data and the project image `desktop/volumes/scratch-project.img`. The boot image embeds this packed seed, the project image (the project's own components, shown read-only over the project's own directories at boot) and their matching `graphics.trustcache`. The persistent variant compiles a separate UFS driver with Data writes enabled and selects the matching boot arguments. The driver accepts the Apple APFS type and the board's `macos_data` partition. Omit `--persistent-data` for `boot.img` with volatile Data and a read-only UFS driver.

The default profile creates the local account `erhai` with the initial password `yzddmr6`, enables automatic login and skips Setup Assistant, so the tablet starts straight into the desktop. To supply account options or additional files, pass `--recipe /path/to/private.toml`. The output contains account data and locally assembled Apple and vendor components. Keep it private. The build creates files on the host and performs no device operations.

### Experiment with Apple Account services

The default desktop blocks execution of `/usr/libexec/mobileactivationd` through its kernel boot arguments and disables `com.apple.apsd` in the Data seed's launchd settings. The experimental recipe removes both restrictions. Keep your existing private desktop recipe and its local account settings. Add the Boolean below to `[settings]`, adding only the key if the table already exists.

```toml
[settings]
apple_account_services = true
```

Build a volatile Data desktop in a fresh output directory. The resulting `boot.img` is suitable for a temporary boot. Existing installed Data volumes do not migrate automatically. When repackaging the seed with the lower-level `tools/build boot --data-seed …`, pass the same `--recipe` that produced it so the boot arguments match the seed settings.

```sh
tools/build desktop --inputs /path/to/inputs --output /path/to/new-account-test \
  --recipe /path/to/private.toml --reset-after 0
```

After a temporary boot, these commands on the tablet show the apsd override and the current state of each service without requesting account credentials.

```sh
launchctl print-disabled system | grep -F '"com.apple.apsd"'
for label in com.apple.apsd com.apple.mobileactivationd; do
  launchctl print "system/$label" | awk -v label="$label" '/^[[:space:]]*state = / {print label, $0; exit}'
done
```

The upstream kernel patch records a `mobileactivationd` crash every 15 seconds with `Failed to validate OIC` and `Invalid UIK/UCRT` from `dealwith_activation`. This is why the default profile blocks the process. If that loop recurs on the tablet, end the experiment and use a temporary image built with the default profile. [Upstream patch 0035](https://raw.githubusercontent.com/Droid-VM/macOS-DroidVM/abcbc18f4791b9cd4a3b2a52c92ef8382435376d/patches/xnu-12377/0035-k27-deny-exec-exec-of-the-listed-paths-fails-with-EP.patch)

An empty result from the first command means launchd lists no explicit override for apsd. Services can start on demand, and these checks show their current state. The experiment retains the other service restrictions. The tablet still lacks a Secure Enclave and an AppleKeyStore keybag. Apple Account sign-in, iCloud and App Store access remain unverified on hardware.

## Load the desktop from the ESP

The `boot` and `desktop` targets reset after 300 seconds by default. Use `--reset-after 0` for continuous operation. The boot guard checks at 180 seconds whether WindowServer has executed, and an early failure returns to the default Ubuntu system on reset.

```sh
tools/build desktop --inputs /path/to/inputs --output /path/to/build --esp --persistent-data --reset-after 0
```

This produces `boot-esp-persistent.img` and a separate `BOOT.BIN`. The boot image contains the shim, board UEFI and ABL device tree. The bundle contains the KC, Apple device tree, Data seed and trust cache. Omitting `--persistent-data` produces `boot-esp.img`. The `boot` target also accepts `--esp` with an existing seed and trust cache. Both Data variants write the selected payload to `BOOT.BIN` in the output directory.

The ESP firmware uses its own `firmware-esp/` build tree and `erhai-esp.fd` output. An existing output directory can supply the kernel, matching collection, graphics and system volumes. The UFS reader uses the Git revision in `pins/ufs-loader.lock.toml`; offline builds can provide `inputs/git/sunuefi`. UEFI identifies the read-only window by its ESP type GUID and `macos_esp` GPT name and opens `EFI/DARWIN/BOOT.BIN` on FAT32.

To build a local FAT32 partition image, install mtools and set the ESP start and length from the target device's existing GPT, both in 4096-byte blocks. The tool reads back the bundle from the completed image and verifies its SHA-256.

```sh
tools/esp-image /path/to/build/BOOT.BIN /path/to/build/esp.fat \
  --first-lba "$esp_first_lba" --blocks "$esp_blocks"
```

## Inputs

The clone includes the C.34 UEFI configuration, four Adreno files and six WCN7860 files under `firmware/vendor/erhai/`. The build verifies the eleven files against their pins. Their source partitions, original paths and SHA-256 hashes are in the [firmware manifest](../pins/vendor-firmware.lock.toml). To reproduce these files from the stock system, see [reproduce the bundled stock firmware](#reproduce-the-bundled-stock-firmware).

Put the local files in the directory passed to `--inputs`. The build downloads the remaining fixed dependencies as needed. Versions, URLs, names and SHA-256 values are in `pins/kernel-build.lock.toml`, `pins/apple.lock.toml` and `pins/firmware.lock.toml`.

| Path under the input directory | Source and use |
|---|---|
| `iPhoneOS26.5.sdk/` | The iPhoneOS SDK in Xcode 26.5, under `Contents/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/`. Needed for XNU. On Linux, extract it from the `.xip` with `tools/apple-sdk` ([below](#apple-sdks-on-linux)). |
| `MacOSX26.1.sdk/` | The macOS SDK in Xcode 26.1, under `Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/`. Needed for kernel extensions and the desktop programs. On Linux, extract it with `tools/apple-sdk`; when copying from a Mac, copy the SDK contents and preserve internal symbolic links. |
| `Kernel_Debug_Kit_26.5.2_build_25F84.dmg` | Matching KDK from Apple Developer Downloads (sign-in required). Put the `.dmg` here unchanged: the build reads it on Linux itself and checks its SHA-256. |
| `erhai-memory.json` | This tablet's memory map, see [above](#target-memory-map). |
| `erhai-ecid` | This tablet's ECID for the Apple device tree, 16 hexadecimal digits. XNU derives the hardware UUID from it, so it stays with the inputs and survives a new build directory. The first build writes a random value, not one derived from the serial (any process can read the ECID). An existing file is used as is; keep it across reinstalls and upgrades and the tablet keeps its hardware UUID. |
| `CLTools-052-59890.pkg` | Optional local copy of the pinned Apple Command Line Tools package. The build extracts its kernel runtime archive. |
| `apple/<build>/<filename>` | Optional IPSW members extracted from the exact build in the Apple lock. The collection uses `26A434/kernelcache.release.vma2` and `26C5035r/kernelcache.release.mac17j`. For volumes, supply the three OS images (plain names from the lock) and the static, System and App trust caches from 26C5035r if Apple's URLs expire. |
| `erhai-kernel-image.deb` | Optional copy of the locked OnePlus Linux kernel package. The packager extracts the ABL device tree from its v4 vendor boot image and checks its SHA-256. |

For offline builds, place the remaining locked files directly under the input directory using their `filename` entries. The Dockerfile can be cached as `Dockerfile`. Optional Git mirrors live under `git/` using the names `builder`, `xnu`, `bootstrap_cmds-linux`, `cctools-port-linux`, `refer-libdispatch`, `refer-libplatform`, `refer-AvailabilityVersions`, `ArmCpu`, `ArmDTPlatform`, `native`, `IONetworkingFamily`, `lzfse`, `board-patch`, `DarwinBoot`, `UniXNU` and `soc-dts`. The optional `git/uefi/` cache is the UEFI source with the submodule checkouts in the paths in the firmware lock. Cached XNU patches use `kernel-patches/<sha256>`. The builder revision pins its Linux compiler adapters, cctools, MIG, platform libraries and generated IIG headers transitively in its own locks.

### Apple SDKs on Linux

Download Xcode 26.5 and Xcode 26.1 as `.xip` from Apple Developer Downloads (the links are in `pins/kernel-build.lock.toml`, sign-in required) and pass both to one command:

```sh
tools/apple-sdk --inputs /path/to/inputs Xcode_26.5_Apple_silicon.xip Xcode_26.1_Apple_silicon.xip
```

A `.xip` is a xar archive whose `Content` member is a pbzx stream of a cpio archive; the tool decompresses the stream in parallel and lets GNU cpio keep only the `iPhoneOS*.sdk` and `MacOSX*.sdk` directories, then installs an SDK only when the SHA-256 of its `SDKSettings.json` matches the lock. Other SDK versions are reported and discarded, SDKs already in place are skipped, and only the SDK directories are kept. The Xcode archives are not needed afterwards. A Command Line Tools `.pkg`, the same xar, pbzx and cpio layering, is read the same way; its macOS SDK is accepted only if it matches the lock too.

### Reproduce the bundled stock firmware

Normal builds do not need this. The commands below reproduce the eleven bundled C.34 model-wide firmware files (one UEFI configuration file, four Adreno files and six WCN7860 files) from stock inputs in a separate inputs directory, for comparison or maintenance.

Recover the UEFI configuration and GPU firmware from the tablet's Ubuntu:

```sh
python3 tools/stock-inputs.py --ssh user@tablet --inputs /path/to/inputs
```

The tablet needs Python 3, `lsblk` and SSH access; the tablet's `zstd` decompresses compressed firmware. The SSH account needs read access to the active UEFI partition; the tool tries `sudo -n cat` if direct access is denied, and uses read-only `sudo -n blkid -p` if partition attributes require it. All output stays on the build host. The tool checks the active slot from the kernel command line, bootconfig and device tree; this device's bootloader sometimes omits the slot, and then the active and unbootable GPT attributes of the two boot partitions identify the unique active slot, from whose `uefi_a` or `uefi_b` it extracts `SecParti.cfg`. GPU firmware is read from `/usr/lib/firmware/qcom`, including the model-signed ZAP under `sm8750/erhai`; generic Linux firmware with the same name may differ from C.34. The tool lists any files still missing and keeps the inputs that passed verification.

Reproduce all eleven files from the pinned full OTA: get the official full update `OPD2413_11.C.34_1340_202607031844`; the tool checks the whole archive against the [lock file](../pins/firmware.lock.toml). Vendor CDN links may need a fresh signature; a previously downloaded full ZIP of the same release works directly.

```sh
python3 tools/stock-inputs.py --ota /path/to/C.34-full.zip --inputs /path/to/inputs
```

`--ssh user@tablet` and `--ota` can be given in the same command. The tool selects the `uefi`, `vendor`, `modem` and `odm` partitions it needs from the OTA and removes the temporary extracts after verification. It uses `mcopy` for the modem FAT and `fsck.erofs` for the ODM and vendor EROFS images; when a utility is missing it extracts the pinned Ubuntu package into a temporary directory, and for offline use the `mtools` and `erofs` packages named in [the Wi-Fi lock](../pins/wifi.lock.toml) can be supplied. It reuses a matching `payload_dumper` from PATH, or fetches the pinned x86_64 Linux release of [payload-dumper-rust 0.8.4](https://github.com/rhythmcache/payload-dumper-rust/releases/tag/payload-dumper-rust-v0.8.4) and verifies it for this extraction; for offline use, place `payload_dumper-linux-x86_64.zip` in the inputs directory. The digests are in the [tool lock](../pins/image-tools.lock.toml). Wi-Fi uses `amss20.bin`, `phy_ucode20.elf`, `aux_ucode20.elf` and `qdss_trace_config_v2.cfg` from `modem:/image/peach`, and `bdwlan.elf` and `regdb.bin` from `odm:/etc/wifi/peach`, saved in `inputs/firmware/WCN7860/`; their sizes and SHA-256 digests are in [the board manifest](../boards/erhai/board.toml). `tools/wifi-stock.py --ota /path/to/C.34-full.zip --inputs /path/to/inputs` collects only this set.

`firmware/vendor/erhai/audio/` also holds the ODM AW88261 model profile. The build checks its SHA-256 and compiles it into the audio driver; the amplifiers' voltage and current calibration is read from each chip's own efuses at boot. [Members and provenance](../pins/audio.lock.toml)

### Reuse encrypted Apple images

Place each pinned `.dmg.aea` under `inputs/apple/<build>/`. If you already have its Apple FCS PEM, place it at `inputs/apple/<build>/keys/<full .aea filename>.fcs.pem`. The builder verifies the ciphertext and key digests and decrypts in the output directory; when a local key is absent, it retrieves the key from Apple. Alternatively, place decrypted images under their locked plaintext names in the same build directory. [Apple members and digests](../pins/apple.lock.toml)

## Kernel, firmware and boot image

```sh
tools/build boot --inputs /path/to/inputs --output /path/to/build
```

This builds the patched arm64e XNU, links ArmCpu and ArmDTPlatform, compiles the ten native drivers, links the mac17j kernel collection and compiles the board UEFI with DarwinBoot. The output is a temporary-boot Android v2 image at `boot.img`. With no Data seed, it is a diagnostic kernel boot. For individual components use the same command with the target `kernel`, `collection` or `firmware`. Their outputs are `builder/out/k27/kernel.macho`, `kernelcollection.bin` and `erhai.fd`.

To package an existing configured desktop, add `--data-seed /path/to/scratch-data.img --project-image /path/to/scratch-project.img --trust-cache /path/to/graphics.trustcache --root-image /path/to/root.img`. The seed, project image and trust cache must match the prepared system volumes. This boot profile uses volatile Data. The storage driver is compiled with UFS writes disabled. The `desktop` target builds these matching inputs automatically. The `boot` target also accepts `--persistent-data` with a seed and trust cache.

The desktop build finishes bundle metadata, signing and all file overlays before assembling the root image and Data seed. It then scans Mach-O files in those final images read-only and generates the trust cache using XNU's CodeDirectory selection order. The packager reads its actual output payload, checks that its Data matches the scanned seed, and checks each hash against the embedded trust cache. Missing entries list their paths and fail the build before replacing an existing artifact. `inventory.json` records the inventory; `non-user-executable.json` separately records GPU shaders and boot kernels without a userspace CodeDirectory, plus unselected unsigned x86 FAT slices whose signed ARM64 counterparts are checked. An unsigned ARM64 userspace program always fails. Direct invocations of `tools/boot-build-kc.py` with Data also require `--root-image` and `--trust-inventory` from the final scan. If programs on an initialized external Data volume are replaced, regenerate the trust cache from those replacement bytes.

## APFS volumes

The build host needs x86_64 QEMU with access to `/dev/kvm`, busybox-static, GNU tar, cpio, make, gcc-13, dpkg-deb, and the libelf runtime used by the kernel tools. The `desktop` and `volumes` targets fetch the guest kernel image, common headers and amd64 generic headers from a fixed Ubuntu snapshot, extract the three packages (about 31.5 MiB) into the output directory, and build the APFS module there. The host keeps its own kernel. For offline builds, place the three files named under `guest.debs` in `pins/image-tools.lock.toml` directly in `--inputs`. A disposable Linux guest reads and writes the local APFS images.

```sh
tools/build volumes --inputs /path/to/inputs --output /path/to/build
```

This writes `volumes/root.img` (OS and SystemOS), `volumes/data.img` (50 GiB sparse APFS by default), `volumes/scratch-data.img` (packed RAM seed), `volumes/scratch-project.img` (packed project image, built when the recipe has `volume = "Project"` files) and `volumes/apple.trustcache` (Apple modules). Set `--data-size-mib` to choose the Data capacity. Pass a private `--recipe /path/to/desktop.toml` to supply account settings and local file overlays. The APFS tools can use the pinned Git commits or the corresponding `apfsprogs-1bd1c1c2.tar.gz` and `linux-apfs-rw-03187127.tar.gz` archives in the input directory.

## Graphics userspace sources

```sh
tools/build graphics --inputs /path/to/inputs --output /path/to/build
```

`metal` applies the project patches to the pinned NativeMetal, metal2vulkan and builder sources. It compiles the single-plane IOSurface frontend, plugin entry point, error reporter and arm64e Rust bridge archive. The three objects are under `metal/`, and the archive is under `metal/builder/out/metal/bridge/target/arm64e-apple-darwin/release/`. Online builds use the dated official Rust nightly and Cargo.lock. Offline inputs can include `git/NativeMetal`, `git/metal2vulkan` and the standard `rustup/` and `cargo/` caches, including rust-src and the crate registry.

`turnip-source` takes the pinned upstream Mesa, applies the series in `userland/turnip/patches` in order (each file names its origin) and prepares the native driver ABI headers under `turnip/mesa` and `turnip/abi`. Supply an optional mirror as `git/mesa`. The `turnip` target builds the arm64e dylib using Apple ld-classic inside Darling. `graphics` also links the native Metal bundle, seals it with the pinned rcodesign, and builds the firmware loader and Metal probe. The resulting files are under `graphics/`. Optional local downloads for this stage are `debs_20260608.zip` and `apple-codesign-0.29.0-x86_64-unknown-linux-musl.tar.gz`. Darling uses a separate local Docker container with SYS_ADMIN and SYS_PTRACE for its runtime. The Linux cross-compiler communicates with ld-classic over a local link-request socket.

## Kernel source

```sh
python3 tools/xnu-tree sync /path/to/xnu
```

The kernel lock and patch series define the Apple revision, imported patch digests and local patch order. Use `--cache /path/to/kernel-patches --reference /path/to/xnu-git` to reuse existing inputs. Run `python3 tools/xnu-tree export /path/to/xnu` to export commits from the generated tree.

After appending implementation-only XNU patches, `tools/build kernel-update --inputs /path/to/inputs --output /path/to/build` fast-forwards the clean generated tree and rebuilds changed kernel objects. Re-run `boot` or `desktop` to relink its collection. Changes to the storage driver sources and shared storage headers trigger a rebuild of their objects. Use a fresh output when changing toolchain pins, kernel headers, graphics sources or the account/volume recipe.

## Ubuntu kernel for coexistence

The combined-image builder builds the Ubuntu arm64 Image automatically. To build it separately or populate a reusable cache, run:

```sh
python3 tools/boot-build-linux.py --inputs /path/to/inputs --output /path/to/linux
```

The output is `/path/to/linux/Image`. The builder extracts the full IKCONFIG from the locked Erhai deb and compiles the pinned linux-sm8750 revision in an Ubuntu 24.04 amd64 container with GCC 13, binutils 2.42, Rust 1.85 and bindgen 0.71.1. The local patch preserves the firmware voltage when the RPMh driver first enables an already powered regulator. The build checks the configuration, kernel release, exported symbol table and Image digest. Ubuntu keeps the release modules, complete initramfs and original command line.

The first build can download its inputs. For offline use, preload the Ubuntu image in `pins/linux-build.lock.toml`, place the locked debs and Rust and bindgen archives by filename in `--inputs`, and provide a Git repository containing the pinned commit at `git/linux`. Ubuntu tool package filenames and digests are in `pins/linux-toolchain-debs.sha256`. Reusing the same output directory enables incremental builds.

## Wi-Fi on an existing Data volume

A fresh `desktop` build includes PianoWifi, PianoWifiEthernet, the WCN7860 firmware, the firmware loader, the supplicant, the desktop controls, the CoreWLAN join helper and launchd jobs. To build just the kernel collection and Wi-Fi installation files for an existing persistent Data volume, supply its current trust cache:

```sh
tools/build wifi --persistent-data --inputs /path/to/inputs --output /path/to/build \
  --trust-cache /path/to/current.trustcache
```

This produces `kernelcollection-persistent.bin`, `wifi/install.tar` and `wifi/wifi.trustcache`. The merged trust cache retains the original modules and trusts all four new Mach-O executables. Use it with the matching kernel collection and existing Data seed. The desktop boot entry sets `piano-wifi=8 piano-wifi-iova=1 piano-wifi-apple80211=1 piano-wifi-native-boot=1 piano-wifi-phy=2`. The controls and join helper look up the BSD interface published by PianoWifi80211.

Install the tar on macOS as root with `/usr/bin/tar -xpf /path/to/install.tar -C /`. It adds 16 Wi-Fi files to Data. Launchd loads the jobs on the next boot with the matching kernel collection and trust cache. For a running system already using that pair, register the new jobs with:

```sh
for job in com.unixnu.piano-wifi-join com.unixnu.piano-wifi-supplicant \
           com.unixnu.piano-wifi-controls org.erhai.wcn7860-firmware \
           com.unixnu.piano-airportd-kick; do
  /bin/launchctl bootstrap system "/Library/LaunchDaemons/$job.plist"
done
```

For rollback, restore the previous boot payload and remove the Wi-Fi files listed by `tar -tf install.tar`. Back up any existing files at those paths before replacing them. Network credentials remain local to macOS. For an offline source build, provide the optional Git mirror at `inputs/git/wifi`. [Wi-Fi sources and tool pins](../pins/wifi.lock.toml)

## Transfer the install tar over USB NCM

The desktop boot argument `piano-usb-net=1` enables USB Ethernet. Connect the tablet to the Linux build host, add a temporary IPv6 link-local address to its NCM interface and serve the install tar on that interface.

```sh
ncm=$(ip -o link | awk '/link\/ether 02:50:49:41:4e:03 / {gsub(/:$/, "", $2); print $2; exit}')
test -n "$ncm" || exit 1
managed=$(LC_ALL=C nmcli -g GENERAL.NM-MANAGED device show "$ncm" 2>/dev/null) || managed=no
if [ "$managed" = yes ]; then sudo nmcli device set "$ncm" managed no || exit 1; fi
sudo ip link set "$ncm" up && sudo ip -6 addr add fe80::1/64 dev "$ncm" nodad || exit 1
python3 -m http.server 8765 --bind "fe80::1%$ncm" --directory /path/to/build/wifi
```

macOS configures its link-local address automatically. Find the NCM interface by its device MAC and download the file through that interface.

```sh
ncm=$(/sbin/ifconfig -a | awk '/^[^[:space:]]/ {n=$1; sub(/:$/, "", n)} /ether 02:50:49:41:4e:02/ {print n; exit}')
test -n "$ncm" || exit 1
/usr/bin/curl --noproxy '*' --interface "$ncm" -fS "http://[fe80::1%25${ncm}]:8765/install.tar" -o /private/tmp/wifi-install.tar
```

After the transfer, press Ctrl-C on the Linux host to stop the server. In the same terminal, remove the temporary address and restore the previous NetworkManager setting.

```sh
sudo ip -6 addr del fe80::1/64 dev "$ncm"
if [ "$managed" = yes ]; then sudo nmcli device set "$ncm" managed yes; fi
```

### Internal speaker and ADSP firmware

`ErhaiAdsp` loads the split ADSP and DTB images read-only from the tablet's own stock `modem_a` partition at boot through `NativeUfs` (falling back to `modem_b`), so the build packages no ADSP firmware. The amplifier profile is compiled into the audio driver; nothing else is installed. The WCD9390 microphones expose 48 kHz stereo input through the standard system audio interface, with board routing from `board.toml` and no additional firmware extraction. [Audio input manifest](../pins/audio.lock.toml), [microphone source manifest](../pins/audio-input.lock.toml)

## Bluetooth and suspend-to-idle (WCN7860 / `s2idle`)

Desktop builds include `PianoBluetooth` (loading WCN7860 firmware directly from the stock `bluetooth_a` partition), `PianoPolicy` and `s2idle` system suspend (`piano-sleep=1 piano-policy=2 piano-bt=5`). To build just the kernel collection and Bluetooth userspace package for an existing persistent Data volume, pass its current trust cache:

```sh
tools/build bluetooth --persistent-data --inputs /path/to/inputs --output /path/to/build \
  --trust-cache /path/to/current.trustcache
```

This produces `kernelcollection-persistent.bin`, `bluetooth/install.tar` and `bluetooth/bluetooth.trustcache` with the five Bluetooth Mach-O CDHashes merged. Unpack on macOS as root with `/usr/bin/tar -xpf /path/to/install.tar -C /`; launchd mounts the verified runtime view automatically on the next boot with the matching kernel collection and trust cache. Build parallelism defaults to `ERHAI_BUILD_JOBS` or all host CPU cores.

## Native display (zero-copy DPU & PCC), hardware video decode, sensors, and USB host

Desktop builds enable four additional native subsystems by default (when `boot-args` exceeds 1023 bytes, `tools/boot-build-kc.py` automatically spills the tail into ADT `/chosen/piano-boot-args`, merged by XNU's `PE_boot_args_extend()` up to 4096 bytes):

- **Native display (`PianoDpu` + `NativeGopDisplay`)**: Enables 4-pipe VIG zero-copy `'&BGA'` flips (`piano-dpu=2 piano-dpu-flip=4 native-gop-display-flip-lossless=1`) and DSPP color matrix (`piano-dpu-pcc=1`, adapted to macOS 27.3's 120-byte `IOMFBColorFixedMatrix`), with physical panel dimensions (`274x193 mm`) in `boards/erhai/gop.toml`.
- **Hardware video decode (`PianoVideo` SM8750 Iris VPU 3.5 + VideoToolbox)**: Enables `piano-video=6`; the hardware decoder stays out of VideoToolbox by default (`piano-video-vt=0`) and, once its output matches a software reference frame by frame, can be enabled at run time with `sysctl -w kern.piano_video_vt=1`. Stage the pinned `vpu35_4v.mbn` from stock device firmware (digest in `boards/erhai/board.toml` `[video]` and `pins/video.lock.toml`) at `/EFI/DARWIN/FIRMWARE/PianoVideo/vpu35_4v.mbn` on `macos_esp`.
- **Sensors, auto-brightness, and auto-rotation (`PianoSensors` + `PianoBacklight` + `PianoAuto`)**: Enables `piano-sensors=4 piano-backlight-auto=1 piano-rotate=3`. The installer and `update` read this tablet's calibration, build the private `erhai-sensors.pack` and write it to `/EFI/DARWIN/erhai-sensors.pack` on `macos_esp`; to build it by hand, use `python3 drivers/soc/sensors/make-erhai-sensor-pack.py` (**never commit it to a public repository**). The `piano-rotated` LaunchAgent and `ErhaiTouchHID` 4-way touch rotation are bundled in `desktop` builds; for an existing persistent Data volume, run `tools/build rotate --persistent-data --inputs /path/to/inputs --output /path/to/build --trust-cache /path/to/current.trustcache` and unpack `rotate/install.tar` as root at `/`.
- **USB-C host role and Apple xHCI (`PianoUsbHost` + `PianoXhciHost`)**: Enables `piano-usb-handoff=1 piano-usb-smmu=2 piano-usbhost=4 piano-usbhost-handoff=6 piano-usbhost-a2=1`, sharing UCSI/port notifications via `ErhaiPower` to switch cleanly between USB device mode (NCM/HID) and Apple xHCI host mode (`PianoXhciHost` A2 subclass).

## Backlight calibration

The paired Erhai KTZ8868 controllers use the bundled C.34 model luminance table and matching factory register map. The build generates their mapping and enables system brightness and display power control without extracting files from the user's device. Nits are factory calibration values across all 2048 levels; absolute luminance varies between panels. Sources and digests are in `pins/backlight.lock.toml`.

## Keyboard cover

Desktop builds include the keyboard cover driver and its shared ADSP dependency. The cover retains its own MCU firmware; users do not need to extract or flash it. Common ADSP firmware is bundled with the project. When upgrading an existing Data volume, install the same ADSP files described under internal speaker firmware above. The driver handles firmware service startup, cover attachment and control responses, exposing the keyboard, media keys, Caps state and basic touchpad to the system.

## Version identity

The root `VERSION` supplies the project version; builds read the revision from Git HEAD. XNU, the KC, the camera App and Data seed share this source. Users can inspect it with `ioreg`, `uname -v` and `/Library/Application Support/onepluspad-2pro-macos/VERSION`; see [how to check the version](FAQ.en.md#how-to-check-the-version).

Project bundle attribution comes from the required `copyright` field in each driver JSON descriptor. When link descriptors remain in pinned upstream sources, the local same-name JSON owns only bundle metadata. The camera uses the same field in `APP_CONFIG`. An explicit empty string denotes original project code; the build appends the project copyright. Missing or non-string fields fail the build.

## Standalone installer and bundle

The installation host needs only Python and fastboot. One command on the Linux build host produces the install bundle:

```sh
tools/build bundle --inputs /path/to/inputs --output /path/to/build \
  --layout dual --serial DEVICE_SERIAL
```

`--layout dual` produces a bundle for Ubuntu and macOS side by side; `--layout macos` produces a macOS-only bundle. Before the first step the command checks the host programs and libraries, Docker and the privileges of the Apple linker container, `/dev/kvm`, the free space of the output and Docker filesystems, the memory map or `--serial`, and the Apple inputs with their SHA-256 values; it lists every problem at once and exits without building. It then keeps this tablet's ECID in `--inputs` (see [inputs](#inputs)) and builds the XNU kernel first, the step that uses the iPhoneOS SDK and the KDK, so that a wrong Apple input stops the build within minutes. The command then builds the Linux kernel and the RAM installer; then the desktop, always in the configuration an installation uses (`--esp --persistent-data --reset-after 0`); then seals the direct macOS `boot_a`, plus the coexistence selector for dual boot; and finally packs `bundle-dual/` or `bundle-macos/` in the output directory and prints the installation preview command. The Data capacity follows from the layout and the actual root length: the same build assembles the root first and then builds a Data seed of that capacity.

When `--inputs` holds no memory map `erhai-memory.json`, `--serial` makes the command boot the tablet once into the RAM installer it has just built, before the desktop build starts, read the map without writing anything, and save it in `--inputs`; the tablet then returns to fastboot. Put the tablet in bootloader fastboot and connect USB before starting, with the host's serial rule installed as described in [preparation](INSTALL.en.md#preparation). With a memory map already in place, for example one read from Ubuntu as described [above](#target-memory-map), omit `--serial`; the command then does not touch the tablet.

In an output directory where `desktop` has already run, the kernel, drivers, firmware, graphics libraries and system volumes are reused once their own inputs check out; the Data seed is rebuilt only when its capacity does not match the layout, followed by a new BOOT.BIN. The Linux kernel `linux/Image` is reused by its locked SHA-256. The RAM installer, boot images and bundle are regenerated each time, which takes a few minutes. Building both layouts in turn in one output directory rebuilds the Data seed and BOOT.BIN for the later one; the bundle built first carries its own BOOT.BIN and stays valid. `--dry-run` runs the checks, then only lists the commands it would run and whether the Data seed would be reused or rebuilt.

`--esp-files /path/to/esp-files` adds other firmware and this device's calibration files at their relative ESP paths, such as the hardware video decode firmware and sensor pack described above. `--recipe` works as for `desktop`.

`--development` opens the USB debug channel: an unauthenticated root shell and remote HID input, for developers debugging their own test device; the host reads logs, takes screenshots and runs commands over USB. It is off by default; anyone who plugs in a USB cable can use it, so leave it off on a device in daily use.

Bundles can be large and contain Apple files and device inputs; keep them local. See [installation](INSTALL.en.md#installation). Offline regressions do not touch devices:

```sh
python3 tests/installer/test_install.py --logs /path/to/private-test-logs -v
python3 tests/installer/test_transport.py -v
```

The first command also accepts `--recorded-gpt /path/to/private-gpt-capture.txt` containing this tablet's `sgdisk --print`, `--info` and `lsblk` capture. Source fixtures retain only shared geometry; real device GUIDs remain in local logs.

### Step by step (developers)

`bundle` runs the following steps in order; run one by hand when changing or debugging it. These steps run on the Linux build host in fixed containers. The RAM installer reuses the pinned Linux Image above without depending on installed Ubuntu. BusyBox, distribution `sgdisk` and runtime libraries are locked in `pins/installer.lock.toml`; downloads are checked without modifying host packages.

```sh
python3 tools/installer-build --inputs /path/to/inputs \
  --linux-image /path/to/linux/Image --output /path/to/ram-installer
```

Outputs include `installer.img`, `initramfs.cpio.gz`, `initramfs.list`, `root/init` and `build.json`. RAM userspace communicates over ACM serial, mounts no internal filesystem automatically and initially sets the disk read-only. It returns to fastboot with a normal reset once the host has sent no command for 900 seconds, or one command has run that long (adjust with `--session-seconds`); it also has Gunyah watchdog feeding and an explicit `RESTART2("bootloader")` return helper. Deep idle is disabled for this short maintenance boot so the hypervisor does not freeze the watchdog when all CPUs idle. Start with read-only inspection, optionally extracting this tablet's authorized memory map:

```sh
python3 tools/install inspect --serial DEVICE_SERIAL \
  --installer-image /path/to/ram-installer/installer.img \
  --memory-output /path/to/memory.json
```

Pass that JSON as `--memory-map` to the desktop build; installed Ubuntu is no longer needed to collect it. After preparing matching `root.img`, `BOOT.BIN`, Data seed and production `boot-esp-persistent.img`, package a persistent direct macOS entry without a selector:

```sh
python3 tools/boot-build-direct.py --inputs /path/to/inputs \
  --macos-image /path/to/build/boot-esp-persistent.img --output /path/to/direct
```

`direct/boot.img` retains the ESP loader's kernel and DTB, packaging them with the pinned slot-A capacity, OS version, AVB properties and rollback metadata. It contains no Linux or pmsg selector. For dual boot, also generate `sealed/boot.img` following the [selector guide](../boot/select/README.en.md). Temporarily boot new images before persistent installation.

The Data capacity must match the target layout and the actual root length. `tools/build desktop --layout dual` (or `macos`) takes this value after assembling the root and before building the Data seed, and rebuilds an existing seed of another capacity. When you set `--data-size-mib` yourself, query it first and reuse the value for packaging; recalculate when the root length or layout changes.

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

For a macOS-only bundle, use `--layout macos` for both the query and packaging, and omit `--boot-dual`. `--data-size-mib` must match the logical Data capacity used to generate BOOT.BIN. Add other firmware and this device's calibration using `--esp-files /path/to/esp-files`, preserving their relative ESP paths. Packaging produces sparse root, a 1 GiB FAT ESP, BOOT.BIN, VERSION, boot images and `install.json`. Installation patches FAT hidden-sector fields to the calculated ESP LBA and converts it to sparse. VERSION records the version, raw root content identity and Data length for update compatibility. Raw root zero regions use sparse FILL so old filesystem bytes cannot remain in blocks that should be zero.

The installer's partition layout: the RAM environment's distribution `sgdisk` edits GPT, preserving the first fourteen stock partitions and userdata's start, type, unique GUID and attributes; `userdata` becomes 16 GiB and later allocations use 8 MiB alignment. With dual boot, Linux and macOS get equal total shares within 8 MiB; `linux_rootfs` is 60 GiB and `linux_data` takes the remainder. `macos_root` is at least 48 GiB, so a later, larger system volume can be flashed in place without repartitioning and erasing Data; a longer full logical length of `root.img` is rounded up to alignment instead, never the sparse file's allocated disk space. `macos_esp` must have the EFI System type; `macos_root` and `macos_data` must have the Apple APFS type.

Overlay capacity: with `N=ceil(logical_Data_bytes/4096)`, `macos_data` needs at least `4096*(1+ceil(N/32768)+N)` bytes. On the 512 GB layout with a 48 GiB root, macOS only gives a Data partition of about 394.969 GiB and a Data capacity of 404435 MiB; dual boot gives about 221.984 GiB each to Linux and macOS, a macOS Data partition of about 172.984 GiB and a Data capacity of 177130 MiB. Each layout needs its own full-capacity payload; existing file systems are not grown automatically. ESP, the complete root and the Data initialization block are written as Android sparse images with `fastboot -S 256M flash`. The Data seed is inside `BOOT.BIN`; **never flash APFS `data.img` or `scratch-data.img` to `macos_data`**: installation initializes only the overlay header, and the driver then expands the seed.
