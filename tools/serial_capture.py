"""Capture the ESP32 serial console for a fixed time and print it to stdout.

Runs under the Windows Python that owns the COM port (see tools/monitor.sh),
but is plain pyserial and works on any host.

    serial_capture.py --port COM10 --seconds 20 [--reset] [--until REGEX]

--reset pulses EN through RTS with IO0 (DTR) released, so the chip restarts
into the application. Without --reset the port is opened without touching
DTR/RTS, so a running chip keeps running.

The port is always closed on exit, also on Ctrl-C or an exception: a port
left open blocks every later flash or capture until the process dies.
"""

import argparse
import re
import sys
import time

import serial


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", required=True)
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--seconds", type=float, default=15.0)
    ap.add_argument("--reset", action="store_true")
    ap.add_argument("--until", help="stop early once a line matches this regex")
    args = ap.parse_args()

    until = re.compile(args.until) if args.until else None
    out = sys.stdout.buffer

    ser = serial.Serial()
    ser.port = args.port
    ser.baudrate = args.baud
    ser.timeout = 0.1
    # Set the modem lines before opening: pyserial asserts both by default on
    # open, which on the usual auto-reset circuit can hold the chip in reset
    # or put it into the ROM bootloader.
    ser.dtr = False
    ser.rts = False
    try:
        ser.open()
    except serial.SerialException as e:
        print(f"serial_capture: cannot open {args.port}: {e}", file=sys.stderr)
        return 2

    matched = False
    try:
        if args.reset:
            ser.dtr = False      # IO0 high: normal boot
            ser.rts = True       # EN low: hold in reset
            time.sleep(0.15)
            ser.reset_input_buffer()
            ser.rts = False      # release EN
        deadline = time.monotonic() + args.seconds
        pending = b""
        while time.monotonic() < deadline:
            chunk = ser.read(4096)
            if not chunk:
                continue
            pending += chunk.replace(b"\r", b"")
            *lines, pending = pending.split(b"\n")
            for line in lines:
                out.write(line + b"\n")
                if until and until.search(line.decode("utf-8", "replace")):
                    matched = True
            out.flush()
            if matched:
                break
        if pending:
            out.write(pending + b"\n")
            out.flush()
    except KeyboardInterrupt:
        pass
    finally:
        ser.close()

    if until and not matched:
        print(f"serial_capture: pattern not seen within {args.seconds} s", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
