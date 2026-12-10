# tools

Build configuration helpers and the scripts that flash and read the board from
WSL through a Windows COM port. All scripts are non-interactive and return when
done, so they can be used from scripts and agents.

## Build configuration

`tools/cmake/board.cmake` (included by the firmware and by `test/bench`)
sets up the one supported configuration, an ESP32 with PSRAM (WROVER
class), from `sdkconfig.defaults`. Boards without PSRAM are not supported.
Each build directory keeps its own `sdkconfig`, so several builds can live
side by side. The configuration step stops if PSRAM support is off in the
resulting `sdkconfig`, and warns when the active ESP-IDF is not the commit
pinned in `tools/ci/idf-version` (see `docs/DECISIONS.md`).

```sh
. ~/esp/esp-idf/export.sh
idf.py -B build-wrover build          # firmware
idf.py -B build-poc-wrover -DAPP=poc build   # A2DP proof of concept (APP is kept per build dir)
idf.py -B build-wrover size
```

The defaults only seed a new `sdkconfig` in the build directory. After
changing `sdkconfig.defaults` or an overlay, delete the build directory (or
run `idf.py -B <dir> fullclean`) so the configuration is regenerated.

### Configuration overlays

`-DOVERLAY=<name>` applies `tools/sdkconfig.overlay.<name>` after
`sdkconfig.defaults`. It is for optional variants that the normal build
must not carry. The overlay is fixed for a build directory.

| Overlay | What it adds |
|---------|--------------|
| `spk`   | read-only speaker control channel, console command `spk` (`components/speaker_ctl`, `docs/SPEAKER_PROTOCOL.md`) |

```sh
idf.py -B build-spk-wrover -DOVERLAY=spk build
tools/flash.sh build-spk-wrover
```

### CI and release images

`tools/ci/` holds the steps the GitHub Actions workflow
(`.github/workflows/build.yml`) runs, so they can be run locally as well:

| Script | What it does |
|--------|--------------|
| `idf-version` | the pinned ESP-IDF commit (read by `board.cmake` and the workflow) |
| `install-idf.sh [DIR]` | fetch ESP-IDF at exactly that commit, with submodules, and run `install.sh esp32` |
| `build-firmware.sh` | build the bridge, the `spk` overlay, the proof of concept and `test/bench` |
| `package.sh BUILD_DIR OUT_DIR` | release files for one build: merged image, separate binaries with `flash_args`, ELF |
| `host-tests.sh [BUILD_DIR]` | build and run the host test suite |
| `release-notes.md` | text of a GitHub Release (`@VERSION@` is replaced); GitHub appends the commit list |

```sh
. ~/esp/esp-idf/export.sh
tools/ci/build-firmware.sh
tools/ci/package.sh build-wrover dist
```

## Flashing and the serial log

The board's USB serial port is a Windows COM port; WSL has no serial device.
The scripts run the Windows Python (with `esptool` and `pyserial` installed)
through WSL interop and stage the files under the Windows temp directory.

```sh
tools/flash.sh build-wrover                 # flash a build directory
tools/flash.sh --erase build-wrover         # erase the whole chip first (settings too)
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
`components/freeaptx` and the same configuration:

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
