#!/usr/bin/env bash
# Flash an ESP-IDF build directory through the Windows COM port.
#
#   tools/flash.sh <build-dir>
#   PORT=COM7 tools/flash.sh build-spk-wrover
#   tools/flash.sh --erase <build-dir>     erase the whole flash first
#
# Reads <build-dir>/flasher_args.json (written by idf.py build), so offsets,
# flash mode/size/frequency and chip come from the build itself. The chip is
# reset into the application afterwards.
set -euo pipefail

ERASE=0
if [ "${1:-}" = "--erase" ]; then ERASE=1; shift; fi
if [ $# -lt 1 ]; then
    sed -n '2,10p' "$0" >&2
    exit 2
fi
BUILD_DIR="$(cd "$1" && pwd)"
. "$(dirname "$0")/env.sh"

ARGS_JSON="$BUILD_DIR/flasher_args.json"
[ -f "$ARGS_JSON" ] || { echo "flash.sh: $ARGS_JSON missing; build first" >&2; exit 2; }

STAGE="$WIN_STAGE/flash"
rm -rf "$STAGE"
mkdir -p "$STAGE"

# Copy the images into the stage directory and print the esptool arguments,
# one per line.
mapfile -t ESPTOOL_ARGS < <(python3 - "$ARGS_JSON" "$BUILD_DIR" "$STAGE" <<'PY'
import json, os, shutil, sys
args_json, build, stage = sys.argv[1:4]
j = json.load(open(args_json))
x = j["extra_esptool_args"]
out = ["--chip", x["chip"], "--before", x["before"], "--after", x["after"]]
if not x.get("stub", True):
    out.append("--no-stub")
out.append("write-flash")
out += j["write_flash_args"]
for off, rel in sorted(j["flash_files"].items(), key=lambda kv: int(kv[0], 16)):
    name = rel.replace("/", "_")
    shutil.copyfile(os.path.join(build, rel), os.path.join(stage, name))
    out += [off, name]
print("\n".join(out))
PY
)

echo "flash.sh: $BUILD_DIR -> $PORT at $BAUD baud" >&2
cd "$STAGE"
if [ "$ERASE" = 1 ]; then
    "$WIN_PYTHON" -m esptool --port "$PORT" --baud "$BAUD" --chip esp32 --after no-reset erase-flash
fi
"$WIN_PYTHON" -m esptool --port "$PORT" --baud "$BAUD" "${ESPTOOL_ARGS[@]}"
