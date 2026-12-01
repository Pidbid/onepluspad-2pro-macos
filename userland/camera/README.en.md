<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
[中文](README.md)

# Erhai Camera clients

The AppKit window offers front/rear selection, live frame preview and PNG capture into `~/Pictures`. The CLI supports `--status`, `--probe`, `--rear PNG`, `--front PNG` and `--frames N`; `--frames` saves the last of N frames. `--probe` starts each camera and receives one frame. It powers the sensors and is not a read-only register survey.

Choose a camera, wait for its preview, then click **Record video** to start and **Stop recording** to finish. The app saves a silent Motion JPEG video track in `~/Movies/Erhai-<UUID>.mov` using preview frame delivery times. Capture, conversion and JPEG compression determine the frame rate.

Stopping, switching cameras or quitting finalizes the movie. The open window shows the saved path or the error. If the writer is congested at stop, the clip ends with the last sample it accepted.

On a Mac with Xcode Command Line Tools and FFmpeg, run `python3 userland/camera/tests/test_recording.py -v` from the repository root to check the files, timestamps and decoded colours using synthetic frames. For device validation, record visible movement with each camera, open each saved file in QuickTime Player, and check playback and duration after both a manual stop and a camera switch.

The clients require PianoCameraUserClient ABI 2. Preview follows camera frame delivery without a UI timer duplicating frames; 30 fps requires that rate from the sensor and kernel capture path. Status uses ABI 1 and is available to authorized clients.

The Linux build environment supplies `CC` (Clang), `LD` (a Mach-O linker), `SDK` (macOS SDK path) and `SIGNER` (rcodesign). Both compilation and linking use arm64e, with authenticated relocations supported by the existing Apple linker socket.

```sh
python3 build.py /path/to/output
python3 trust.py base.trustcache /path/to/output/install merged.trustcache
```

The build produces `install/usr/local/bin/erhai-camera` and `install/Applications/ErhaiCamera.app`, ad-hoc signed with the `com.unixnu.piano-camera.client` entitlement. Merge both CodeDirectory hashes into the boot TrustCache and install both clients at their original paths on Data. No developer certificate or SystemExtension is required.
