#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cmake -S "$ROOT" -B "$ROOT/build" -DCMAKE_BUILD_TYPE=Release -DQPL_ROOT="${QPL_ROOT:-}"
cmake --build "$ROOT/build" -j"$(nproc)"
