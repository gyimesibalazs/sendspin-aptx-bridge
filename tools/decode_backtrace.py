"""Pass a serial log through, adding decoded source lines after every
"Backtrace:" line (ESP32 panic output). Usage: ... | decode_backtrace.py app.elf
"""

import re
import shutil
import subprocess
import sys

ADDR2LINE = "xtensa-esp32-elf-addr2line"
PC_RE = re.compile(r"0x(4[0-9a-fA-F]{7}):0x[0-9a-fA-F]{8}")


def main() -> int:
    elf = sys.argv[1]
    tool = shutil.which(ADDR2LINE)
    if tool is None:
        print(f"decode_backtrace: {ADDR2LINE} not on PATH (source ESP-IDF export.sh); not decoding",
              file=sys.stderr)
    for line in sys.stdin:
        sys.stdout.write(line)
        if tool and "Backtrace:" in line:
            pcs = PC_RE.findall(line)
            if pcs:
                res = subprocess.run([tool, "-pfiaC", "-e", elf, *("0x" + pc for pc in pcs)],
                                     capture_output=True, text=True)
                for dec in res.stdout.splitlines():
                    sys.stdout.write("    " + dec + "\n")
        sys.stdout.flush()
    return 0


if __name__ == "__main__":
    sys.exit(main())
