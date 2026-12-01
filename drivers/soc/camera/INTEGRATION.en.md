<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
[中文](INTEGRATION.md)

# Native camera integration

## Board input

`[camera]` in `boards/erhai/board.toml` is the single source for board parameters. It lists every required field and the fixed order of nine rail records. Duplicate DOVDD/AVDD entries refer to the same physical supplies; one sequence lock serializes both cameras. `board-header.py BOARD OUTPUT` reads only the supplied TOML, without built-in board defaults.

Rear: CCI0 master 1, address 0x36, GPIO115/116, MCLK1/GPIO90, reset PPID 0x88c, PHY4 at 600 MHz. Front: software I²C GPIO4/5, address 0x10, MCLK4/GPIO93, reset TLMM7, PHY5 at 368 MHz. Both use four lanes and 24 MHz MCLK.

Sensor rails: DOVDD ldob4/1800 mV; rear DVDD ldoi1/1200 mV, front DVDD ldob11/1200 mV; AVDD ldob16/2800 mV. Shared rails: rear ldoi3/880 mV, front ldof1/880 mV, and ldog3/1200 mV for both. Shared rails are enabled as needed and never receive enable=0 on shutdown. The focus motor is outside the current fixed-focus capture path.

## Automatic build and packaging

The camera driver, dedicated app and CLI are already part of the full desktop build. Prepare the inputs in the [build guide](../../../docs/BUILD.en.md), then run from the repository root without editing the build scripts:

```sh
tools/build desktop --inputs /path/to/inputs --output /path/to/build --esp --persistent-data --reset-after 0
```

This command generates images and installation files on the host. The camera stages are listed below; `output` is the directory outside the repository selected by `--output`:

1. `tools/build:extra_drivers()` obtains the common headers, SPMI/CmdDb headers and `NativeKextGlue.cpp` at the commit pinned in `pins/camera.lock.toml`, extracting them into `output/camera/`.
2. `tools/build-support/drivers.py:extra_driver('camera')` generates `ErhaiCameraBoard.h` from the board TOML, invokes `build-kext.py`, writes `output/native-kexts/PianoCamera/` and publishes the descriptor.
3. `tools/build-support/collection.py` already includes `PianoCamera` in `MODULES`. Bundle `com.unixnu.driver.PianoCamera` depends on `ARMPlatformStandIn` and `PianoA830` and uses the existing collection readback dependency checks.
4. `tools/build-support/utilities.py` invokes `userland/camera/build.py` to compile and sign the app and CLI, producing `output/utilities/install/` and `output/utilities/install.tar`.
5. `tools/build-support/desktop.py` automatically adds the installation entries to the Data volume and merges the final signed executable CDHashes into the desktop TrustCache through `utilities.py:trust()`.

With an existing kernel build directory, `tools/build camera --inputs /path/to/inputs --output /path/to/build` updates the extra driver artifacts. `tools/build utilities` with the same input and output arguments updates the userspace installation archive. These component targets do not replace the full desktop's KC, volume and TrustCache packaging.

## Driver behavior

Compilation uses the current XNU C++ recipe, arm64e, and `-Wframe-larger-than=6144 -Werror -fstack-usage`. The common lock header is `drivers/common/smmu/Sm8750SmmuLock.h`; the shared lock and multimedia vote arrays use the existing providers.

DMA uses managed, physically contiguous memory, checking every page with `pmap_valid_address`. Memory can be reserved at startup without camera MMIO. This implementation does not map the `camera`/`camera-2` reserved ranges directly and needs no new reserved-memory entry. ISP runs in userspace; the kernel performs no floating-point processing.

Production needs no `piano-camera` argument: the published service waits for client requests. Explicit `piano-camera=1` runs a read-only survey, `=2` powers sensors to read IDs, `=3` performs bounded RAW capture, and `=5` surveys before serving clients. Output is native RGGB with black level 64; the userspace ISP rotates it 180 degrees. `piano-camera-full=1` selects full readout, otherwise binning is used. Test patterns are unimplemented and explicit requests fail rather than returning scene frames as patterns.

## Dedicated app and CLI

The installation files are `output/utilities/install/Applications/ErhaiCamera.app` and `output/utilities/install/usr/local/bin/erhai-camera`. The full desktop recipe places them on the Data volume at `/Applications/ErhaiCamera.app` and `/usr/local/bin/erhai-camera`, without a camera LaunchDaemon. Compilation and linking target arm64e through the existing container compiler and Apple linker socket. Both clients carry the `com.unixnu.piano-camera.client` entitlement and access the driver through ABI 2.

The app provides front/rear selection, continuous frame preview and PNG saving. Its silent recorder uses AppKit to compress preview frames to JPEG and AVFoundation to write a QuickTime movie. The CLI supports `--status`, `--rear PNG`, `--front PNG` and `--frames N`; the last option captures N frames and saves only the final frame, without producing a video.

CLI `--probe` starts both sensors and takes frames; it is not the L1 survey. Closing the window cancels reception and waits for worker cleanup. Kernel clientClose also waits for power-down and returns an error on timeout instead of claiming completion. Actual DMA faults retain quarantined resources so memory cannot be freed while hardware may still access it.

## Support boundaries

The current path provides fixed-focus capture from both sensors with a userspace ISP. Silent recording awaits tablet testing. Autofocus and a Core Media I/O extension that exposes the camera to other apps remain open.

Provenance and licenses are recorded in the top-level [NOTICE](../../../NOTICE), [pins/camera.lock.toml](../../../pins/camera.lock.toml) and individual source files. Component details are in this directory's `NOTICE.md`.
