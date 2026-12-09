# Shared settings for the WSL -> Windows serial tools. Sourced, not run.
# Every value can be overridden from the environment.
#
#   PORT        Windows COM port of the board              (default COM10)
#   BAUD        flashing baud rate                         (default 921600)
#   WIN_PYTHON  Windows python.exe with esptool + pyserial (default: newest
#               C:\Users\*\AppData\Local\Programs\Python\Python3*\python.exe)
#   WIN_STAGE   WSL path of a Windows directory used to stage images and
#               scripts (default: <that user>\AppData\Local\Temp\esp32-aptx-bridge)
#
# Windows programs are run from a directory under /mnt/c: started from a
# \\wsl.localhost\ working directory some of them refuse to run or mangle
# relative paths, so files are copied to WIN_STAGE first.

PORT="${PORT:-COM10}"
BAUD="${BAUD:-921600}"

if [ -z "${WIN_PYTHON:-}" ]; then
    WIN_PYTHON="$(ls -1d /mnt/c/Users/*/AppData/Local/Programs/Python/Python3*/python.exe 2>/dev/null | sort -V | tail -n 1)"
fi
if [ -z "$WIN_PYTHON" ] || [ ! -f "$WIN_PYTHON" ]; then
    echo "tools: Windows python.exe not found; set WIN_PYTHON" >&2
    exit 2
fi
if [ -z "${WIN_STAGE:-}" ]; then
    _win_user_dir="${WIN_PYTHON%%/AppData/*}"
    WIN_STAGE="$_win_user_dir/AppData/Local/Temp/esp32-aptx-bridge"
fi
mkdir -p "$WIN_STAGE"

TOOLS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Run the Windows Python with WIN_STAGE as working directory.
win_python() {
    (cd "$WIN_STAGE" && "$WIN_PYTHON" "$@")
}
