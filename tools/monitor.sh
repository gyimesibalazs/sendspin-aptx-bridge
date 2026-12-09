#!/usr/bin/env bash
# Capture the serial console of the board for a fixed time, print it, exit.
# Non-interactive; the port is closed when it returns.
#
#   tools/monitor.sh [seconds] [--reset] [--until REGEX] [--elf FILE]
#
#   seconds      capture duration (default 15)
#   --reset      restart the chip (EN via RTS) before capturing, so the log
#                starts at the ROM bootloader banner
#   --until RE   stop as soon as a line matches RE (exit 1 if never seen)
#   --elf FILE   decode "Backtrace:" lines with xtensa-esp32-elf-addr2line
#                against FILE (needs the ESP-IDF environment on PATH)
#
# Environment: PORT (default COM10), see tools/env.sh.
set -euo pipefail

SECONDS_ARG=15
RESET=()
UNTIL=()
ELF=""
while [ $# -gt 0 ]; do
    case "$1" in
        --reset) RESET=(--reset) ;;
        --until) UNTIL=(--until "$2"); shift ;;
        --elf) ELF="$2"; shift ;;
        -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
        *) SECONDS_ARG="$1" ;;
    esac
    shift
done

. "$(dirname "$0")/env.sh"
cp "$TOOLS_DIR/serial_capture.py" "$WIN_STAGE/serial_capture.py"

run_capture() {
    win_python serial_capture.py --port "$PORT" --seconds "$SECONDS_ARG" "${RESET[@]}" "${UNTIL[@]}"
}

if [ -n "$ELF" ]; then
    set +e
    run_capture | python3 -u "$TOOLS_DIR/decode_backtrace.py" "$ELF"
    rc=${PIPESTATUS[0]}
    exit "$rc"
else
    run_capture
fi
