#!/usr/bin/env bash
# The same native, display-free checks for each release architecture.
set -euo pipefail
build="${1:?Build directory required}"
cmake --build "$build" --target steep-package-check --parallel 1
