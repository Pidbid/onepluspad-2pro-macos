#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build a separate arm64e test bundle; never touch the installed GPU plugin.
# OUT must be a fresh directory, AIR the result of tools/erhai-build-air.py.
# --probe-only isolates the principal class when MPS loads the installed driver.
set -euo pipefail
: "${AIR:?}" "${OUT:?}"
if [[ $# -gt 1 || ( $# -eq 1 && $1 != --probe-only ) ]]; then
    echo "usage: $0 [--probe-only]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/.." && pwd)
air=$(cd "$AIR" && pwd)
source_dir="$root/userland/metal/Adreno830"
bash "$root/tools/erhai-prepare-a830.sh" "$NATIVE_METAL_SOURCE" "$ELDEN_SOURCE"
out=$(cd "$OUT" && pwd)
src="$out/native-metal"
cd "$src"
for part in include src; do
    diff -qr "$air/cpp/air-to-nir/$part" "cpp/air-to-nir/$part"
done
export SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
export MACOSX_DEPLOYMENT_TARGET=26.0
# Match the tablet's Clang arm64e indirect-call ABI for both Rust and std.
# The built-in target triple alone leaves target_abi empty.
triple=arm64e-apple-darwin
export RUSTC_BOOTSTRAP=1
python3 - "$root" "$out/$triple.json" <<'PY'
import runpy, subprocess, sys
from pathlib import Path
spec = runpy.run_path(str(Path(sys.argv[1]) / 'tools/build-support/metal.py'))['_write_arm64e_target_spec']
chain = subprocess.check_output(['rustup', 'show', 'active-toolchain'], text=True).split()[0]
spec(chain, Path(sys.argv[2]))
PY
RUSTFLAGS='-D warnings -Zpointer-authentication=+calls,+return-addresses,+intrinsics,+indirect-gotos,+auth-traps' \
    cargo build --release --locked --target "$out/$triple.json" -Zjson-target-spec \
    -Zbuild-std=std,panic_unwind -p native-metal-v2-ffi
flags=(-target arm64e-apple-macos26.0 -isysroot "$SDKROOT" -O2 -Werror -Ischema/include -Icpp/air-to-nir/include
       -Icpp/pm4-a830/include -I"$source_dir")
objc=objc/NativeAdrenoMetalV2
if [[ ${1:-} == --probe-only ]]; then
    flags+=(-DNativeAdrenoMetalDevice=ErhaiProbeDevice)
fi
xcrun clang++ "${flags[@]}" -std=c++17 -fobjc-arc -fblocks -c "$objc/NativeAdrenoMetalV2.mm" -o "$out/frontend.o"
flags+=(-std=c++20 -Wall -Wextra -Icpp/pm4-a740/include
        -Icpp/pm4-a740/third_party/mesa-registers/generated -I"$root/drivers/soc/gpu/Sm8750Gpu/adreno830")
objects=("$out/frontend.o")
for unit in cpp/pm4-a830/src/{descriptors_a830,pm4_a830}.cpp "$source_dir"/Adreno830{Batch,Blit,Compute,Draw}.cpp; do
    obj="$out/$(basename "${unit%.cpp}").o"
    xcrun clang++ "${flags[@]}" -c "$unit" -o "$obj"
    objects+=("$obj")
done
bundle="$out/NativeAdrenoMetal.bundle"
mac="$bundle/Contents/MacOS"
mkdir -p "$mac"
cp "$source_dir/Info.plist" "$bundle/Contents/Info.plist"
if [[ ${1:-} == --probe-only ]]; then
    plutil -replace NSPrincipalClass -string ErhaiProbeDevice "$bundle/Contents/Info.plist"
fi
plugin="$mac/NativeAdrenoMetal"
xcrun clang++ -target arm64e-apple-macos26.0 -isysroot "$SDKROOT" -bundle -Wl,-dead_strip \
    -F"$SDKROOT/System/Library/PrivateFrameworks" "${objects[@]}" \
    "${CARGO_TARGET_DIR:-target}/$triple/release/libnative_metal_v2_ffi.a" "$air/arm64e/libAdreno830Air.a" \
    -framework Foundation -framework Metal -framework IOSurface -framework IOKit \
    -framework CoreFoundation -framework IOGPU -lobjc -lz -o "$plugin"
xcrun lipo "$plugin" -verify_arch arm64e
xcrun otool -L "$plugin" | tee "$out/linked.txt"
if grep -Ei 'vulkan|turnip|libLLVM|metal2vulkan' "$out/linked.txt"; then exit 1; fi
codesign --force --sign - --pagesize 4096 "$bundle"
codesign --verify --strict "$bundle"
shasum -a 256 "$plugin" | cut -d' ' -f1 > "$out/NativeAdrenoMetal.publish"
xcrun clang++ -target arm64e-apple-macos26.0 -std=c++20 -fobjc-arc -Wall -Wextra -Werror \
    "$root/tools/erhai-a830-probe.mm" -framework Metal -framework Foundation -framework IOKit -framework IOSurface \
    -framework MetalPerformanceShadersGraph -framework MetalPerformanceShaders -o "$out/erhai-a830-probe"
codesign --verify --strict "$out/erhai-a830-probe"
