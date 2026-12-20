#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Input: crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll
# at 46e7cc96a284150bdf19b4a6a7890b0a8bc0ef71. Only AIR data is used.
set -eu -o pipefail
out=${1:?erhai-build-air.py output directory required}
host=$(uname -m)
fixture=${2:?path to runtime_examples.ll required}
compiler=${LLVM_AS:-llvm-as}
source_dir=$(cd "$(dirname "$0")" && pwd)
printf '%s  %s\n' 186eea4a11433b2c5be5fd4e540199ef647b631d2280be07ea56937761de6679 "$fixture" | shasum -a 256 -c -
"$compiler" "$fixture" -o "$out/runtime_examples.air"
python3 "$source_dir/a830_metallib.py" "$fixture" "$out/runtime_examples.metallib" "$compiler"
for arch in "$host" arm64e; do
    xcrun lipo "$out/$arch/libAdreno830Air.a" -verify_arch "$arch"
    bin="$out/$arch/verify"
    xcrun clang++ -target "$arch-apple-macos14.0" -std=c++20 -O2 -Wall -Wextra -Werror \
        -I"$out/cpp/air-to-nir/include" -I"$source_dir/../../drivers/soc/gpu/Sm8750Gpu/board" \
        "$source_dir/a830_air.cpp" "$out/$arch/libAdreno830Air.a" -lz -o "$bin"
    xcrun lipo "$bin" -verify_arch "$arch"
    xcrun otool -L "$bin" >"$bin.libs"
    awk 'NR>1 && $1 !~ /^\/usr\/lib\/lib(z\.1|c\+\+\.1|System\.B)\.dylib$/ { print; exit 1 }' "$bin.libs"
done
export MESA_SHADER_CACHE_DIR="$out/cache"
disasm="$out/$host/src/freedreno/isa/ir3-disasm"
status=0
"$out/$host/verify" "$out/runtime_examples.air" absent_entry "$out/absent.ir3" || status=$?
test "$status" -eq 3
test ! -e "$out/absent.ir3"
for entry in scale_and_offset colored_vertex colored_fragment invert_texels; do
    code="$out/$entry.ir3"
    "$out/$host/verify" "$out/runtime_examples.air" "$entry" "$code"
    "$out/$host/verify" "$out/runtime_examples.metallib" "$entry" "$out/$entry.dynamic.ir3"
    "$disasm" -c 44050001 "$code" >"$code.txt" 2>"$code.err"
    test ! -s "$code.err" || { cat "$code.err" >&2; exit 1; }
    grep -Eq '[[:space:])]end$' "$code.txt"
    if grep -Ei 'unknown|invalid|\?\?\?' "$code.txt"; then exit 1; fi
done
"$out/$host/verify" "$out/runtime_examples.metallib" exchange_waves "$out/barrier.ir3"
"$out/$host/verify" "$out/runtime_examples.metallib" exchange_waves_wide "$out/barrier-wide.ir3"
"$out/$host/verify" "$out/runtime_examples.metallib" solid_fragment "$out/solid.ir3"
"$out/$host/verify" "$out/runtime_examples.metallib" sampled_fragment "$out/sampled.ir3"
"$out/$host/verify" "$out/runtime_examples.metallib" feedback_fragment "$out/feedback.ir3"
# MPS links float functions from libraries that also declare bfloat helpers.
{ cat "$fixture"; printf '\ndeclare bfloat @bf_helper(<4 x bfloat>)\n'; } | "$compiler" -o "$out/mixed.air" -
"$out/$host/verify" "$out/mixed.air" scale_and_offset "$out/mixed.ir3"
cmp "$out/scale_and_offset.ir3" "$out/mixed.ir3"
# The vector PHI is planned before constant branches are pruned. The dead
# variant must compile identically; a live BF16 edge must not become half.
for enabled in false true; do
    sed "/^define void @scale_and_offset(/a\\
  br i1 $enabled, label %bf, label %normal\\
 bf:\\
  br label %merge\\
 merge:\\
  %values = phi <4 x bfloat> [ undef, %bf ]\\
  %lane = extractelement <4 x bfloat> %values, i32 0\\
  %wide = fpext bfloat %lane to float\\
  store float %wide, ptr addrspace(1) %1, align 4\\
  ret void\\
 normal:
" "$fixture" | "$compiler" -o "$out/bf-$enabled.air" -
done
"$out/$host/verify" "$out/bf-false.air" scale_and_offset "$out/dead.ir3"
cmp "$out/scale_and_offset.ir3" "$out/dead.ir3"
if "$out/$host/verify" "$out/bf-true.air" scale_and_offset "$out/live.ir3" 2>"$out/live.err"; then exit 1; fi
grep -F 'BF16' "$out/live.err"
# The pinned vertex program has a padded binary, unlike the compute and fragment cases.
test "$(wc -c < "$out/colored_vertex.ir3.bin")" -gt "$(wc -c < "$out/colored_vertex.ir3")"
for op in 'ldib\..*base0 .*, 0$' 'ldc\..*, 2$' 'mad\.f32 ' 'stib\..*base0 .*, 1$'; do
    grep -E "$op" "$out/scale_and_offset.ir3.txt"
done
if [[ -n ${QUARTZCORE_METALLIB:-} ]]; then
    xcrun clang++ -std=c++20 -O2 -Wall -Wextra -Werror -I"$out/cpp/air-to-nir/include" \
        -I"$source_dir/../../drivers/soc/gpu/Sm8750Gpu/board" "$source_dir/a830_compositor.cpp" \
        "$out/$host/libAdreno830Air.a" -lz -o "$out/$host/compositor"
    "$out/$host/compositor" "$QUARTZCORE_METALLIB"
fi
