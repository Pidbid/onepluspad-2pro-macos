<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# NativeMetal-A830 integration

The system repository owns the kernel, plugin selection and device tests. The
[driver repository](https://github.com/deanu/NativeMetal-A830) owns the userland
and experimental arm64e-apple-macos27.0 build recipe. Turnip builds do not fetch it.

Run from the system repository with Python 3.11+, Git and a C++17 compiler.

```sh
python3 tools/native-bundle/preflight.py
tools/native-bundle/build-native-bundle.sh
```

Both commands use pins/nativemetal.lock.toml and an isolated checkout under
build/native-metal/<commit>. Preflight checks the exact commit, tree, clean
worktree, A830 profile and kernel ABI against that checkout. The build additionally
requires macOS, Xcode and the dependencies in A830.md. Output goes under the
userland checkout's build directory. Neither command installs the plugin.

For an offline checkout at the pinned revision append `--source ../NativeMetal-A830`.
To try a clean local development commit explicitly append `--dev --source ../NativeMetal-A830`.
The latter is experimental and prints the selected hashes. Never use it for a
release. To advance the pin, test the candidate, push it, update commit and tree
from `git rev-parse HEAD HEAD^{tree}`, then rerun the pinned checks without overrides.
Keep the legacy userland/nativemetal snapshot for comparison until the first
Mac build is validated. It is never selected by the bundle build.
