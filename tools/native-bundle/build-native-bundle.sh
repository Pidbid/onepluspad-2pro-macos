#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
exec python3 -B "$(dirname "$0")/preflight.py" --build "$@"
