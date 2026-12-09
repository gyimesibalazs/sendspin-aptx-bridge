#!/usr/bin/env bash
# Capture the serial console for a fixed time while sending console lines at
# given times (the bridge is driven through its console). Non-interactive;
# the port is closed when it returns.
#
#   tools/session.sh SECONDS [--reset] [--until REGEX] [--send T:LINE]...
#
#   SECONDS      capture duration
#   --send T:LINE  send LINE (plus newline) T seconds after the start;
#                quote it when it has spaces: --send "30:bt stats"
#   --reset      restart the chip (EN via RTS) before capturing
#   --until RE   stop as soon as a line matches RE (exit 1 if never seen)
#
# Output lines carry the host time offset in seconds; sent lines show as
# ">>> LINE". Environment: PORT (default COM10), see tools/env.sh.
set -euo pipefail

if [ $# -lt 1 ] || [ "$1" = "-h" ] || [ "$1" = "--help" ]; then
    sed -n '2,15p' "$0"
    exit 0
fi
SECS="$1"; shift

. "$(dirname "$0")/env.sh"
cp "$TOOLS_DIR/serial_session.py" "$WIN_STAGE/serial_session.py"
win_python -u serial_session.py --port "$PORT" --seconds "$SECS" "$@"
