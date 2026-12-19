#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Stage a clean external tree. Never patch an input checkout or an installed GPU bundle.
set -euo pipefail
: "${OUT:?}" "${1:?NativeMetal Git store}" "${2:?Elden Git store}"
root=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$OUT"
out=$(cd "$OUT" && pwd)
src="$out/native-metal"
mkdir "$src"
pin() {
    python3 -c 'import sys, tomllib; print(tomllib.load(sys.stdin.buffer)[sys.argv[1]]["commit"])' "$1" < "$root/pins/native-metal.lock.toml"
}
git -C "$1" archive "$(pin native_metal)" | tar -xf - -C "$src"
export GIT_CEILING_DIRECTORIES="$out"
git -C "$2" show "$(pin elden):gpu-metal/native-metal-a830/patches/feat-a830-ipados27-phase1-delta.patch" |
    git -C "$src" apply --include='cpp/*' --include='rust/*' --include='schema/*' -
for delta in "$root"/userland/metal/Adreno830/*.patch; do
    git -C "$src" apply "$delta"
done
