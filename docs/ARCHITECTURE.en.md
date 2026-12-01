<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Architecture

[中文](ARCHITECTURE.md)

```text
Linux host
│  Inputs: macOS, SDKs and KDK obtained from Apple, plus this repository
│
├─▶ tools/build    builds the bundle (personal use only, not redistributable)
└─▶ tools/install  writes the macOS partitions over USB
                       │
                       ▼
OnePlus Pad 2 Pro starts
│  Stock bootloaders (XBL → ABL, unlocked, unmodified); the stock Gunyah hypervisor stays at EL2
│
├─▶ Ubuntu: the default in a dual boot
│
└─▶ Board UEFI: started directly with macOS only, or via "Restart to macOS" in Ubuntu; reads BOOT.BIN from the ESP
     └─▶ DarwinBoot: loads the kernel and drivers, builds the device tree from the board parameters
          └─▶ XNU kernel: Apple's open-source kernel plus this project's patches, at EL1
               └─▶ Native drivers: display, GPU, storage, touch, stylus, keyboard, Wi‑Fi, audio, sensors, power, cameras
                    └─▶ macOS desktop

Partitions: Android │ Linux (dual boot) │ macOS: ESP · system volume · Data
```

Where each layer lives in the repository:

```
stock XBL / TZ / Gunyah → ABL (unlocked, unmodified)
  → board UEFI (firmware/)
  → DarwinBoot: loads the kernel collection and generates the device tree from board parameters (boot/, boards/)
  → XNU at EL1 with 4 KiB pages (kernel/)
  → kernel extensions (drivers/)
  → macOS userland (userland/, image/)
```

- **Gunyah stays at EL2.** EL2 is not available on this device, so Apple's own 16 KiB kernel cannot run; the kernel is built from the published XNU source instead.
- **SoC and board are separate.** `drivers/soc/` depends only on the SM8750 SoC; board differences appear only in `boards/<board>/board.toml` and `drivers/board/<board>/`.
- **Hardware facts come from the Linux port.** Addresses, timings and power sequences follow the mainline Linux drivers and device tree of this tablet.

## Boot modes

| Mode | Entry | Use |
| --- | --- | --- |
| Temporary boot | `fastboot boot` from a computer | Development and testing; no boot partition is written |
| macOS only | Direct entry written to `boot_a` (`tools/boot-build-direct.py`) | Boots straight into macOS, no OS selector |
| Dual boot | Coexistence entry written to `boot_a` ([coexistence entry](../boot/select/README.en.md)) | Ubuntu by default, macOS on a one-time request |

An unlocked bootloader, dedicated macOS partitions and locally built payloads are required; the small boot image alone is insufficient. The [build guide](BUILD.en.md) covers dependencies and system volume construction; start with the [installation guide](INSTALL.en.md) for a first installation.

### Temporary boot

With the tablet in fastboot, run on the computer:

```sh
fastboot -s DEVICE_SERIAL boot /path/to/macos-boot.img
```

The default development configuration resets after five minutes, returning to the installed system. The read-only configuration uses temporary Data; `--persistent-data` saves Data in the dedicated `macos_data` partition. With `--esp`, firmware reads `EFI/DARWIN/BOOT.BIN` from `macos_esp`.

### Coexistence entry

Follow the [coexistence installation guide](../boot/select/README.en.md) to build the combined image, add AVB metadata, retain the original boot triplet and install the Ubuntu menu entry. The combined entry defaults to Ubuntu; “Restart to macOS” requests macOS once, and the next reset returns to the default selection.

When using the existing `erhai-switch` to switch Ubuntu and Android, update its Ubuntu archive. The tool preserves the original boot image, the Android archive and the other two boot components. The coexistence kernel inherits the firmware voltage when the panel is already powered, allowing a normal reboot from macOS directly to the Ubuntu login screen.

### Boot guard

The continuing system is built with `--reset-after 0`, without a fixed session timeout, and is watched by the boot guard: 180 seconds after power-on it checks whether WindowServer has executed, and resets if not. The reset reason selects the installed default system (`piano-reset-to=normal`): Ubuntu with dual boot, macOS again with macOS only. Builds without `--reset-after 0` reset after 300 seconds by default.

## Storage

Internal storage uses three dedicated partitions:

| Partition | Type | Contents |
| --- | --- | --- |
| `macos_esp` | EFI System, FAT32, 1 GiB | `EFI/DARWIN/BOOT.BIN`, `VERSION`, plus other firmware and this tablet's calibration files |
| `macos_root` | Apple APFS | System volume (OS and SystemOS), at least 48 GiB (`macos_root_gib` in `boards/erhai/board.toml`) |
| `macos_data` | Apple APFS type | Data overlay; its initial contents are the Data seed inside `BOOT.BIN`, expanded by the driver |

`BOOT.BIN` holds the kernel collection, the Apple device tree, the Data seed, the project image and the trust cache. The project image carries the project's own components and is shown read-only over the project's own directories at boot, so they are replaced together when an upgrade replaces `BOOT.BIN`; see [building](BUILD.en.md#complete-desktop-build). UEFI identifies the read-only window by GPT type and the `macos_esp` name and reads `BOOT.BIN` from it.

Storage write rule: code that can write internal storage accepts only partitions whose type GUID is Apple APFS and whose name is `macos_root` or `macos_data`; `macos_esp` is read-only inside firmware and XNU. The stock firmware chain, B slot and calibration partitions are not modified. Build outputs contain locally acquired Apple and stock components and are not distributed with the source.

## How each subsystem is implemented

| Subsystem | Implementation |
| --- | --- |
| CPU and memory | All eight CPU cores enabled; usable memory follows the target memory map, about 14.8 GiB on the 16 GB model. The memory map is read from this tablet before building. PianoThermal scales frequency with load and keeps thermal protection |
| System root volume | macOS is read from internal UFS storage |
| Display and graphics | Rendered by the Adreno 830 GPU (Turnip) with native DPU zero-copy flips and neutral PCC color matrix; measured panel scan rate about 119.876 Hz (not an application frame-rate claim) |
| Applications | Command-line programs and AppKit windows, including ad-hoc signed applications; keyboard editing and saving in original CotEditor |
| Touchscreen | Controller initialization, firmware communication and HID input driver integration |
| Active pen | HID pen input, pressure, tilt and scan controls |
| Keyboard cover | Keyboard, media keys, Caps state synchronization and sleep quiescing; the cover MCU's touchpad switch is turned on at each control session; gestures are recognized in the driver (`drivers/board/erhai/keyboard/TrackpadGestures.h`) |
| Wi‑Fi | PianoWifi, WCN7860 firmware, supplicant, desktop toggle and CoreWLAN join program; 5 GHz WPA2, association through the system interface, DHCP, DNS and HTTPS access |
| Bluetooth | WCN7860 firmware loaded from the stock `bluetooth_a` partition, HCI transport and BLE scan integration |
| Sound | Native system audio output, six AW88261 amplifiers; ADSP firmware loaded read-only from the stock `modem_a` partition; WCD9390 dual microphones with 48 kHz stereo recording |
| Battery and charging | System battery level, external power connection and net charging/discharging state; standard PD fixed 9 V charging, contract current limits and fallback |
| Backlight and auto-brightness | System brightness control, synchronized dual backlights (two KTZ8868), ambient-light automatic brightness and display off/on |
| Auto-rotation | Accelerometer-driven four-edge screen rotation with synchronized touch coordinate mapping |
| Sleep and wake | `s2idle` system sleep with power-key, hall-lid and timer wake, plus automatic Wi‑Fi rejoin |
| USB-C | Type-C UCSI role notifications and xHCI host controller loan/return switching. In device mode the development configuration provides live kernel logs, a userspace serial console, keyboard and pointer input, and CDC-NCM file transfer |
| Video decoding | Iris VPU 3.5 driver and VideoToolbox integration; VideoToolbox is not taken over by default (`piano-video-vt=0`), and 1080p H.264/HEVC playback still has problems |
| External displays | USB-C port state is available; actual DP link training and external scanout remain unimplemented |
| Cameras | Fixed-focus front/rear PNG capture through `ErhaiCamera.app` / `erhai-camera`; the app can also write preview frames to a silent Motion JPEG movie (pending device testing). Autofocus and a system-wide camera interface are still unavailable |
| Torch | Rear four-channel on/off, 400 mA by default and up to 1000 mA; controlled with the `piano-torch` command |
| Temperature | Hardware temperature readings |

## Testing a Bluetooth connection

BrcmPatchRAM hands its USB controller to the system driver after firmware upload. IntelBluetoothFirmware publishes `FirmwareLoaded` after successful setup. The WCN7860 on this board carries H4 over UART. At handoff the firmware must be ready, the UART loopback capture empty and the H4 parsers at a packet boundary before the endpoint reports ready. An ordinary power query on a running controller should preserve in-flight packets. [BrcmPatchRAM](https://github.com/acidanthera/BrcmPatchRAM/blob/65389020769837e92e9fb939bac34bd9a3e25bb2/README.md#L267-L284) · [IntelBluetoothFirmware](https://github.com/OpenIntelWireless/IntelBluetoothFirmware/blob/a414375505fa3b014be32f8fca31b5bbfdf9f10f/IntelBluetoothFirmware/IntelBluetoothFirmware.cpp#L81-L102)

On a tablet running this branch's kernel and userspace, put the BLE peripheral in connectable advertising mode. Run the following in the macOS terminal. Replace `DEVICE_UUID` with the peripheral's `peer=` value from the first command.

```sh
/opt/erhai/libexec/piano-bt-probe --le-list 15
/opt/erhai/libexec/piano-bt-probe --le-connect DEVICE_UUID 30
```

`connected=1` means CoreBluetooth reported a connection. The subsequent `discovered=N` gives the number of GATT services returned. The probe releases its connection when finished. If the peripheral has a known readable characteristic, use `--le-read DEVICE_UUID SERVICE_UUID CHARACTERISTIC_UUID 30` to read it once. The probe prints the byte count only. A protected characteristic may trigger a macOS pairing prompt. A successful unprotected read establishes GATT access only.

On timeout or failure, record the last `stage=`, error domain and error code. Compare the same peripheral after a fresh boot and after waking the tablet. To verify a keyboard or mouse, pair it in System Settings, test actual input and reconnect after sleep. A classic Bluetooth headset requires its own pairing and audio playback test. Remove names and peer UUIDs before sharing logs.

## Where the names come from

The OnePlus Pad 2 Pro's codename is `erhai`; drivers and tools written by this project use the `Erhai` / `erhai-` prefix.

Many drivers and boot arguments start with `Piano` / `piano-` (for example PianoVideo, PianoA830, `piano-video=6`, `kern.piano_bootargs`). They come from Leo Zhang's [UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro); piano is the codename of the Xiaomi Pad 8 Pro, which uses the same Snapdragon 8 Elite (SM8750) as the OnePlus Pad 2 Pro. These drivers are built from the pinned upstream sources plus this project's patches, so they keep the upstream names and can keep taking upstream fixes. The name does not mean they are specific to the Xiaomi tablet. Sources and licences are in [NOTICE](../NOTICE).
