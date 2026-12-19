#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# From the repository root, set NATIVE_METAL_SOURCE and ELDEN_SOURCE to Git stores
# containing the pins, and OUT to a fresh build directory. No tablet required.
set -euo pipefail
: "${OUT:?}" "${NATIVE_METAL_SOURCE:?}" "${ELDEN_SOURCE:?}"
mkdir -p "$OUT"
mkdir "$OUT/native-metal"
pin() {
    python3 -c 'import sys, tomllib; print(tomllib.load(sys.stdin.buffer)[sys.argv[1]]["commit"])' "$1" < pins/native-metal.lock.toml
}
regs=cpp/pm4-a740/third_party/mesa-registers/generated
a830=gpu-metal/native-metal-a830
git -C "$NATIVE_METAL_SOURCE" archive "$(pin native_metal)" schema/include schema/rust/src rust/metal-plan/src "$regs" |
    tar -x -C "$OUT/native-metal"
# Overlay Elden's resource_contract.h and A8xx register headers on the matched base.
git -C "$ELDEN_SOURCE" archive "$(pin elden)" "$a830/schema/include" "$a830/$regs" \
    "$a830/cpp/pm4-a830/include" "$a830/cpp/pm4-a830/src" | tar -x -C "$OUT/native-metal" --strip-components=2
pm4="$OUT/native-metal/cpp/pm4-a830"
# The blit primitives share a TU with unrelated 3D register initializers that
# require relaxed diagnostics upstream. Compile just the pinned fill dependencies.
{
    head -n 1 "$pm4/src/pm4_a830.cpp"
    echo '#include "pm4_a830/pm4_a830.hpp"'
    echo '#include <algorithm>'
    echo 'namespace nm::pm4_a830 {'
    awk '/^(NmEmitStatus )?A830IbBuilder::(A830IbBuilder|push_word|emit_pkt7|emit_fill_buffer_u32)\(/,/^}/' \
        "$pm4/src/pm4_a830.cpp"
    echo '}'
} > "$OUT/a830-blit.cpp"
gpu=drivers/soc/gpu/Sm8750Gpu
common=(-std=c++20 -Wall -Wextra -Werror -Itools -I"$gpu/adreno830" -I"$gpu/board"
        -I"$OUT/native-metal/schema/include" -I"$pm4/include" -I"$OUT/native-metal/$regs"
        tools/erhai-a830-fill.cpp "$OUT/a830-blit.cpp")
clang++ "${common[@]}" -fsanitize=address,undefined -fno-sanitize-recover=all \
    tools/erhai-a830-dump.cpp -o "$OUT/erhai-a830-fill"
if [[ $(uname -s) == Darwin ]]; then
    # Match the tablet tools' deployment target (build-support/utilities.py:106).
    xcrun clang++ "${common[@]}" -target arm64e-apple-macos14.0 -O2 -framework IOKit -framework CoreFoundation \
        tools/erhai-a830-map.cpp -o "$OUT/erhai-a830-map"
fi
