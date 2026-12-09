# tools

Build configuration helpers and the scripts that flash and read the board from
WSL through a Windows COM port. All scripts are non-interactive and return when
done, so they can be used from scripts and agents.

## Board configurations

`tools/cmake/board.cmake` (included by the firmware and by `test/bench`) picks
the board configuration:

| Board  | Defaults applied                                    | sdkconfig file     |
|--------|-----------------------------------------------------|--------------------|
| wrover | `sdkconfig.defaults`, `sdkconfig.defaults.wrover`   | `sdkconfig.wrover` |
| wroom  | `sdkconfig.defaults`, `sdkconfig.defaults.wroom`    | `sdkconfig.wroom`  |

The board comes from `-DBOARD=wrover|wroom`, or, without it, from the build
directory name (`build-wrover`, `build-O3-wroom`, ...). One build directory
holds one board; both can be built side by side. It also warns at configure
time when the active ESP-IDF is not the pinned commit (see
`docs/DECISIONS.md`).

```sh
. ~/esp/esp-idf/export.sh
idf.py -B build-wrover build          # firmware, WROVER (PSRAM)
idf.py -B build-wroom build           # firmware, WROOM (no PSRAM)
idf.py -B build-wrover size
```

The defaults files only seed a new `sdkconfig.<board>`. After changing a
defaults file, delete `sdkconfig.<board>` so it is regenerated.

## Flashing and the serial log

The board's USB serial port is a Windows COM port; WSL has no serial device.
The scripts run the Windows Python (with `esptool` and `pyserial` installed)
through WSL interop and stage the files under the Windows temp directory.

```sh
tools/flash.sh build-wrover                 # flash a build directory
tools/flash.sh --erase build-wroom          # erase the whole chip first
tools/monitor.sh 20 --reset                 # restart, capture 20 s, exit
tools/monitor.sh 90 --reset --until 'BENCH DONE'
tools/monitor.sh 30 --reset --elf build-wrover/aptx_bridge.elf   # decode panics
PORT=COM7 tools/monitor.sh 10
```

- `flash.sh <build-dir>` reads `<build-dir>/flasher_args.json`, so offsets,
  flash mode/size/frequency and chip come from the build. The chip is reset
  into the application afterwards.
- `monitor.sh [seconds] [--reset] [--until REGEX] [--elf FILE]` prints the log
  to stdout. `--reset` pulses EN through RTS (IO0 released) so the log starts
  at the ROM banner; without it the running chip is not disturbed. `--until`
  stops at the first matching line (exit status 1 if it never appears).
  `--elf` decodes `Backtrace:` lines with `xtensa-esp32-elf-addr2line`, which
  needs the ESP-IDF environment on `PATH`.
- `session.sh SECONDS [--reset] [--until RE] [--send T:LINE]...` captures
  like `monitor.sh` and also types console lines at given times (seconds
  from the start), e.g. to drive the bridge's console during a measurement:

  ```sh
  tools/session.sh 330 --send "5:bt log show" --send "300:bt stats"
  ```

  Output lines carry the host time offset; sent lines appear as `>>> LINE`.
- The port is closed when a script exits, also on errors. Only one program can
  hold a COM port at a time: a running capture blocks flashing and the other
  way round.

Environment (all optional, see `tools/env.sh`):

| Variable     | Default |
|--------------|---------|
| `PORT`       | `COM10` |
| `BAUD`       | `921600` (flashing) |
| `WIN_PYTHON` | newest `C:\Users\*\AppData\Local\Programs\Python\Python3*\python.exe` |
| `WIN_STAGE`  | `<that user>\AppData\Local\Temp\esp32-aptx-bridge` |

The console runs at 115200 baud.

## Encoder benchmark

`test/bench` is a separate ESP-IDF app (gate G1) that uses
`components/freeaptx` and the same board configurations:

```sh
cd test/bench
idf.py -B build-wrover build
idf.py -B build-O2-wrover -DBENCH_OPT=-O2 build        # encoder at -O2
idf.py -B build-iram-wrover -DBENCH_IRAM=ON build      # encoder code in IRAM
cd ../..
tools/flash.sh test/bench/build-wrover
tools/monitor.sh 180 --reset --until 'BENCH DONE'
```

It encodes with classic aptX (660-byte packets every 15 ms) and with aptX HD
(660-byte packets every 9.98 ms) and prints one `RESULT` line per codec
(`codec=aptx`, `codec=aptxhd`) for the radios-off phase and again with Wi-Fi
scanning and Bluetooth inquiry running, then per-task run-time statistics. It
shares the firmware's partition table, so flashing it and then the firmware
again keeps the settings and pairings in NVS; it never erases NVS.
