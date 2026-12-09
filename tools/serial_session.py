"""Capture the ESP32 serial console and send console lines at given times.

Runs under the Windows Python that owns the COM port (see tools/session.sh),
but is plain pyserial and works on any host.

    serial_session.py --port COM10 --seconds 60 [--reset] [--until REGEX]
                      [--send 10:"bt stats"] [--send 20:"get delay"] ...

Each --send is SECONDS:LINE, relative to the start of the capture; the line
is sent with a newline. Every output line is prefixed with the host time
offset in seconds, and sent lines are echoed as "  >>> LINE".

--reset pulses EN through RTS with IO0 (DTR) released, so the chip restarts
into the application. Without --reset the port is opened without touching
DTR/RTS, so a running chip keeps running.

The port is always closed on exit, also on Ctrl-C or an exception.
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
    ap.add_argument("--send", action="append", default=[], help="SECONDS:LINE")
    ap.add_argument("--until", help="stop early once a line matches this regex")
    args = ap.parse_args()

    sends = []
    for s in args.send:
        t, sep, line = s.partition(":")
        if not sep:
            print(f"serial_session: --send needs SECONDS:LINE, got {s!r}", file=sys.stderr)
            return 2
        sends.append((float(t), line))
    sends.sort(key=lambda x: x[0])
    until = re.compile(args.until) if args.until else None
    out = sys.stdout

    ser = serial.Serial()
    ser.port = args.port
    ser.baudrate = args.baud
    ser.timeout = 0.1
    ser.dtr = False
    ser.rts = False
    try:
        ser.open()
    except serial.SerialException as e:
        print(f"serial_session: cannot open {args.port}: {e}", file=sys.stderr)
        return 2

    matched = False
    try:
        if args.reset:
            ser.dtr = False
            ser.rts = True
            time.sleep(0.15)
            ser.reset_input_buffer()
            ser.rts = False
        t0 = time.monotonic()
        pending = b""
        while time.monotonic() - t0 < args.seconds and not matched:
            now = time.monotonic() - t0
            while sends and sends[0][0] <= now:
                _, line = sends.pop(0)
                ser.write((line + "\n").encode())
                out.write("%8.2f   >>> %s\n" % (now, line))
            chunk = ser.read(4096)
            if not chunk:
                continue
            pending += chunk.replace(b"\r", b"")
            *lines, pending = pending.split(b"\n")
            for raw in lines:
                s = raw.decode("utf-8", "replace")
                out.write("%8.2f %s\n" % (time.monotonic() - t0, s))
                if until and until.search(s):
                    matched = True
            out.flush()
        if pending:
            out.write("%8.2f %s\n" % (time.monotonic() - t0, pending.decode("utf-8", "replace")))
    except KeyboardInterrupt:
        pass
    finally:
        ser.close()
    if until is not None and not matched:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
