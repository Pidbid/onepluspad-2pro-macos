#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# From the repository root, set NATIVE_METAL_SOURCE and ELDEN_SOURCE to Git stores
# containing the pins, and OUT to a fresh build directory. No tablet required.
set -euo pipefail
bash tools/erhai-prepare-a830.sh "$NATIVE_METAL_SOURCE" "$ELDEN_SOURCE"
regs=cpp/pm4-a740/third_party/mesa-registers/generated
pm4="$OUT/native-metal/cpp/pm4-a830"
gpu=drivers/soc/gpu/Sm8750Gpu
common=(-std=c++20 -Wall -Wextra -Werror -Itools -I"$gpu/adreno830" -I"$gpu/board"
        -I"$OUT/native-metal/schema/include" -I"$pm4/include" -I"$OUT/native-metal/$regs"
        tools/erhai-a830-fill.cpp "$pm4/src/pm4_a830.cpp")
clang++ "${common[@]}" -fsanitize=address,undefined -fno-sanitize-recover=all \
    tools/erhai-a830-dump.cpp -o "$OUT/erhai-a830-fill"
if [[ $(uname -s) == Darwin ]]; then
    # Match the tablet tools' deployment target (build-support/utilities.py:106).
    xcrun clang++ "${common[@]}" -target arm64e-apple-macos14.0 -O2 -framework IOKit -framework CoreFoundation \
        tools/erhai-a830-map.cpp -o "$OUT/erhai-a830-map"
fi
