#!/usr/bin/env bash
# Build and run the host test suite (test/host), without the long encoder
# benchmark (label "bench").
#
#   tools/ci/host-tests.sh [BUILD_DIR]   (default: build-host-ci)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="${1:-$ROOT/build-host-ci}"
JOBS="$(nproc 2>/dev/null || echo 2)"

cmake -S "$ROOT/test/host" -B "$BUILD" -G "Unix Makefiles"
cmake --build "$BUILD" -j "$JOBS"
ctest --test-dir "$BUILD" --output-on-failure -LE bench -j "$JOBS"
