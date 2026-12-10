#!/usr/bin/env bash
# Install ESP-IDF at exactly the commit pinned in tools/ci/idf-version, for
# the esp32 target only.
#
#   tools/ci/install-idf.sh [DIR]        (default: $HOME/esp-idf-pinned)
#
# Fetches only that commit and its submodules (shallow), then runs
# "install.sh esp32", which puts the toolchain and the Python environment
# under $IDF_TOOLS_PATH (default ~/.espressif). A DIR that is already at the
# pinned commit is reused as it is. Afterwards: . DIR/export.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
COMMIT="$(tr -d '[:space:]' < "$ROOT/tools/ci/idf-version")"
DIR="${1:-$HOME/esp-idf-pinned}"
REPO_URL="${IDF_REPO_URL:-https://github.com/espressif/esp-idf.git}"

# Check files out exactly as committed, whatever the user's git
# configuration says: shell scripts with CRLF line ends do not run.
export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=core.autocrlf GIT_CONFIG_VALUE_0=false

if [[ ! "$COMMIT" =~ ^[0-9a-f]{40}$ ]]; then
    echo "install-idf.sh: tools/ci/idf-version must hold one full commit hash" >&2
    exit 2
fi

if [ -d "$DIR/.git" ] && [ "$(git -C "$DIR" rev-parse HEAD 2>/dev/null)" = "$COMMIT" ]; then
    echo "install-idf.sh: $DIR is already at $COMMIT"
else
    if [ -e "$DIR" ] && [ -n "$(ls -A "$DIR" 2>/dev/null)" ]; then
        echo "install-idf.sh: $DIR exists and is not at $COMMIT; remove it or pick another directory" >&2
        exit 2
    fi
    mkdir -p "$DIR"
    git -C "$DIR" init -q
    git -C "$DIR" remote add origin "$REPO_URL"
    # A master commit is not reachable from a tag, so fetch it by hash.
    git -C "$DIR" fetch -q --depth 1 origin "$COMMIT"
    git -C "$DIR" -c advice.detachedHead=false checkout -q FETCH_HEAD
    git -C "$DIR" submodule update -q --init --recursive --depth 1 --jobs 8
fi

"$DIR/install.sh" esp32
echo "install-idf.sh: ESP-IDF $COMMIT ready in $DIR; run: . $DIR/export.sh"
