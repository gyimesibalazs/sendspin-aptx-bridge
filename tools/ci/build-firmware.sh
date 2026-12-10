#!/usr/bin/env bash
# Build the firmware variants the CI checks. Needs the ESP-IDF environment
# (. <idf>/export.sh). Run from anywhere; build directories are created in
# the repository:
#
#   build-wrover        the bridge (the release image)
#   build-spk-wrover    the bridge with the speaker control overlay
#   build-poc-wrover    the A2DP proof of concept (-DAPP=poc)
#   test/bench/build-wrover   the on-device encoder benchmark
#
#   tools/ci/build-firmware.sh [bridge|spk|poc|bench]...   (default: all)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
if ! command -v idf.py >/dev/null 2>&1; then
    echo "build-firmware.sh: idf.py not found; source ESP-IDF's export.sh first" >&2
    exit 2
fi

targets=("$@")
[ ${#targets[@]} -gt 0 ] || targets=(bridge spk poc bench)

# Collapsible log sections on GitHub Actions; plain headers elsewhere.
group()    { if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::group::$1"; else echo "=== $1"; fi; }
endgroup() { if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::endgroup::"; fi; }

for t in "${targets[@]}"; do
    group "build $t"
    case "$t" in
        bridge) (cd "$ROOT" && idf.py -B build-wrover build) ;;
        spk)    (cd "$ROOT" && idf.py -B build-spk-wrover -DOVERLAY=spk build) ;;
        poc)    (cd "$ROOT" && idf.py -B build-poc-wrover -DAPP=poc build) ;;
        bench)  (cd "$ROOT/test/bench" && idf.py -B build-wrover build) ;;
        *) echo "build-firmware.sh: unknown target '$t'" >&2; exit 2 ;;
    esac
    endgroup
done
