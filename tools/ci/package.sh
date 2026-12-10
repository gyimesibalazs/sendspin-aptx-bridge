#!/usr/bin/env bash
# Collect the release files of one firmware build into OUT_DIR, named after
# the version (git describe of the repository unless VERSION is given):
#
#   aptx-bridge-<ver>-full.bin           bootloader, partition table and app
#                                        in one image, to be written at 0x0
#                                        (first install; also erases settings)
#   aptx-bridge-<ver>-bootloader.bin     separate images; offsets in
#   aptx-bridge-<ver>-partition-table.bin  aptx-bridge-<ver>-flash_args.txt
#   aptx-bridge-<ver>-app.bin            (written at its offset: update,
#                                        keeps settings and pairings)
#   aptx-bridge-<ver>-flash_args.txt     esptool arguments for the three
#   aptx-bridge-<ver>.elf                for decoding backtraces
#   SHA256SUMS
#
#   tools/ci/package.sh BUILD_DIR OUT_DIR [VERSION]
#
# Needs esptool (the one in the ESP-IDF environment). Offsets, flash mode,
# size and frequency come from BUILD_DIR/flasher_args.json, as for
# "idf.py flash".
set -euo pipefail

if [ $# -lt 2 ]; then
    sed -n '2,20p' "$0" >&2
    exit 2
fi
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="$(cd "$1" && pwd)"
OUT="$2"
VERSION="${3:-$(git -C "$ROOT" describe --tags --always --dirty)}"
NAME="aptx-bridge-$VERSION"
ESPTOOL=(python -m esptool)
command -v python >/dev/null 2>&1 || ESPTOOL=(python3 -m esptool)

[ -f "$BUILD/flasher_args.json" ] || { echo "package.sh: $BUILD/flasher_args.json missing; build first" >&2; exit 2; }
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"

# Copy the images under release names and write the esptool argument files.
# Prints the arguments for merge-bin, one per line.
mapfile -t MERGE_ARGS < <(python3 - "$BUILD" "$OUT" "$NAME" <<'PY'
import json, os, shutil, sys
build, out, name = sys.argv[1:4]
j = json.load(open(os.path.join(build, "flasher_args.json")))
role = {
    j["bootloader"]["file"]: "bootloader",
    j["partition-table"]["file"]: "partition-table",
    j["app"]["file"]: "app",
}
opts = j["write_flash_args"]          # --flash-mode, --flash-size, --flash-freq
pairs = []
for off, rel in sorted(j["flash_files"].items(), key=lambda kv: int(kv[0], 16)):
    if rel not in role:
        sys.exit(f"package.sh: unexpected flash file {rel}; extend package.sh")
    dst = f"{name}-{role[rel]}.bin"
    shutil.copyfile(os.path.join(build, rel), os.path.join(out, dst))
    pairs.append((off, dst))
chip = j["extra_esptool_args"]["chip"]
with open(os.path.join(out, f"{name}-flash_args.txt"), "w") as f:
    # Same layout as the flash_args file idf.py writes: options on the first
    # line, then one "offset file" pair per line. Use from this directory:
    #   esptool --chip esp32 write-flash @<this file>
    f.write(" ".join(opts) + "\n")
    for off, dst in pairs:
        f.write(f"{off} {dst}\n")
print("--chip"); print(chip)
print("merge-bin")
print("--output"); print(os.path.join(out, f"{name}-full.bin"))
for o in opts:
    print(o)
for off, dst in pairs:
    print(off); print(os.path.join(out, dst))
PY
)

ELF="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["app"]["file"])' "$BUILD/flasher_args.json")"
cp "$BUILD/${ELF%.bin}.elf" "$OUT/$NAME.elf"

# merge-bin pads the gaps between the images with 0xFF from 0x0 on, so the
# full image also covers (and erases) the NVS partition: settings, Wi-Fi
# credentials and Bluetooth pairings are lost when it is written.
"${ESPTOOL[@]}" "${MERGE_ARGS[@]}"

(cd "$OUT" && sha256sum "$NAME"-* "$NAME.elf" > SHA256SUMS)
echo "package.sh: $NAME files in $OUT:"
ls -l "$OUT"
