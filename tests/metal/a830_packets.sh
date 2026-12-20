#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run after the metal-a830-fill producers. An AIR build adds the real compiler test.
set -euo pipefail
nm=${1:?prepared NativeMetal source tree}
out=${2:?host test artifacts}
src=userland/metal/Adreno830
kmd=drivers/soc/gpu/Sm8750Gpu
flags=(-std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all
       -I"$src" -I"$nm/schema/include" -I"$nm/cpp/pm4-a830/include" -I"$nm/cpp/pm4-a740/include"
       -I"$nm/cpp/pm4-a740/third_party/mesa-registers/generated" -I"$kmd/adreno830"
       -I"$kmd/kits/AdrenoPM4" -I"$nm/cpp/air-to-nir/include")
objects=("$out/pm4.o")
for unit in "$nm"/cpp/pm4-a830/src/{pm4_a830,descriptors_a830}.cpp "$src"/Adreno830{Batch,Blit,Compute,Draw}.cpp; do
    obj="$out/$(basename "${unit%.cpp}").o"
    clang++ "${flags[@]}" -c "$unit" -o "$obj"
    objects+=("$obj")
done
for kind in Batch Blit Draw; do
    clang++ "${flags[@]}" "tests/metal/Adreno830${kind}Test.cpp" "${objects[@]}" -o "$out/test-$kind"
    "$out/test-$kind" "$out/transfers.bin"
done
if [[ $(uname -s) == Darwin ]]; then
    clang++ "${flags[@]}" -fobjc-arc tests/metal/Adreno830StitchTest.mm -framework Foundation -framework Metal -o "$out/test-Stitch"
    "$out/test-Stitch"
fi
if [[ $# == 3 ]]; then
    air=$3
    mkdir -p "$out/air-cache"
    rustc --edition=2024 -L "$out" --extern metal_plan --extern native_metal_schema \
        "$nm/rust/metal-plan/examples/emit_a830_compute_grids.rs" -o "$out/grids"
    "$out/grids" "$out/grids.bin"
    clang++ "${flags[@]}" tests/metal/Adreno830ComputeTest.cpp "${objects[@]}" \
        "$air/$(uname -m)/libAdreno830Air.a" -lz -o "$out/test-Compute"
    "$out/test-Compute" "$air/runtime_examples.air" "$out/air-cache" "$out/grids.bin"
fi
