# sendspin-aptx-bridge

[![build](https://github.com/gyimesibalazs/sendspin-aptx-bridge/actions/workflows/build.yml/badge.svg)](https://github.com/gyimesibalazs/sendspin-aptx-bridge/actions/workflows/build.yml)

ESP32 firmware that shows up in [Music Assistant](https://music-assistant.io)
as a [Sendspin](https://components.espressif.com/components/sendspin/sendspin-cpp) player and forwards the audio
to a Bluetooth speaker over A2DP, with **aptX HD**, **aptX** or **SBC**.

```
Music Assistant ──Wi-Fi, Sendspin (FLAC or PCM)──▶ ESP32 ──Bluetooth A2DP (aptX HD / aptX / SBC)──▶ speaker
```

It turns a Bluetooth speaker into a synchronised Music Assistant player
without a phone, a computer or a cloud service in between.

## Features

- **Sendspin player**: discovered over mDNS, encrypted and paired with a token,
  synchronised playback, static output delay, volume and mute from Music
  Assistant. The player becomes unavailable in Music Assistant while the
  speaker is not connected.
- **Codecs**: aptX HD, aptX and SBC, chosen by preference (`auto` takes the best
  one the speaker offers) and switchable at run time. aptX and aptX HD come
  from the vendored [libfreeaptx](https://github.com/iamthehorker/libfreeaptx)
  plus a bit-exact faster encoder; SBC from Espressif's `esp_audio_codec`.
- **48 kHz / 24-bit** for aptX HD (44.1 kHz and 16-bit are settings). aptX and SBC receive 16-bit samples.
- **Speaker handling**: finds the speaker by name or address, remembers the
  bond, reconnects on its own, asks for the piconet master role (more robust
  next to Wi-Fi), AVRCP absolute volume.
- **Serial console** for setup and diagnostics; all settings are stored in NVS.

## Status

Working on an ESP32-WROVER with an aptX HD speaker. Not yet
done: OTA updates, a web or MQTT interface for settings, long-run soak tests.
See [Limitations](#limitations).

## Hardware

| Board | Status |
|---|---|
| ESP32 with PSRAM (WROVER, WROVER-E), chip revision 3 or later | **Required.** The PSRAM holds the network buffer, so Music Assistant can send well ahead of playback. |
| ESP32 without PSRAM (WROOM) | Not supported: the Sendspin client does not fit next to Wi-Fi and Bluetooth Classic in internal RAM. |
| ESP32-S2/S3/C3/C5/C6 | Not supported: no Bluetooth Classic, so no A2DP. |

Only the original ESP32 has Bluetooth Classic. A 4 MB flash is enough. On a
board without working PSRAM the firmware does not start; the serial log says
why.

The speaker must support A2DP sink; aptX or aptX HD are used when it offers
them.

## Building

Requirements: ESP-IDF at the master commit in
[`tools/ci/idf-version`](tools/ci/idf-version). The A2DP source API for
external codecs (needed for aptX) exists only on ESP-IDF master, not in a
release yet. The build warns when a different ESP-IDF commit is active;
`tools/ci/install-idf.sh` installs exactly the pinned one.

```sh
. ~/esp/esp-idf/export.sh
idf.py -B build-wrover build
```

Managed components (sendspin-cpp, mDNS, the SBC codec) are fetched on the
first build. Optional variants and the CI scripts are described in
[`tools/README.md`](tools/README.md).

## Download

Latest release:

- **[aptx-bridge-full.bin](https://github.com/gyimesibalazs/sendspin-aptx-bridge/releases/latest/download/aptx-bridge-full.bin)**:
  first install, written at `0x0` (erases the settings, see below)
- **[aptx-bridge-app.bin](https://github.com/gyimesibalazs/sendspin-aptx-bridge/releases/latest/download/aptx-bridge-app.bin)**:
  update, written at `0x10000` (keeps the settings and pairings)

These two links always point at the newest release. Every version tag
publishes the full set of files on the
[Releases](https://github.com/gyimesibalazs/sendspin-aptx-bridge/releases)
page, and every push to `main` builds them on GitHub Actions (attached to the
workflow run):

| File | Use |
|---|---|
| `aptx-bridge-<version>-full.bin` (also `aptx-bridge-full.bin`) | First install: bootloader, partition table and app in one image, written at offset `0x0`. |
| `aptx-bridge-<version>-app.bin` (also `aptx-bridge-app.bin`) | Update: the app alone, written at `0x10000`. |
| `aptx-bridge-<version>-bootloader.bin`, `-partition-table.bin`, `-flash_args.txt` | The separate images and their offsets, for `esptool write-flash @aptx-bridge-<version>-flash_args.txt`. |
| `aptx-bridge-<version>.elf` | Symbols for decoding a crash backtrace; not flashed. |
| `SHA256SUMS` | Checksums. |

### Flashing a release

**First install.** Write the full image at offset 0, with
[esptool](https://docs.espressif.com/projects/esptool/) or a web flasher
such as the [ESP Tool](https://espressif.github.io/esptool-js/) page in a
Chromium-based browser (address `0x0`):

```sh
esptool --chip esp32 write-flash 0x0 aptx-bridge-<version>-full.bin
```

The full image also covers the settings area (NVS) and erases it: Wi-Fi
credentials, the speaker bond and the Music Assistant pairing are gone
afterwards. Use it for a new board, or on purpose for a clean start.

**Update.** Write the app image alone at `0x10000`:

```sh
esptool --chip esp32 write-flash 0x10000 aptx-bridge-<version>-app.bin
```

This keeps the settings, the speaker bond and the Music Assistant pairing.
Writing the three separate images with `@aptx-bridge-<version>-flash_args.txt`
keeps them too (run it in the folder that holds the files); use them
instead of the app alone when a release says the bootloader or the
partition table changed. Only the full image and a full chip erase remove
the settings. In a web flasher, add only the app file at `0x10000` and
leave any "erase flash" option off.

## Flashing a local build

With a serial port the host can reach directly:

```sh
idf.py -B build-wrover -p /dev/ttyUSB0 flash monitor
```

From WSL, where the board's USB serial port exists only as a Windows COM port,
use the scripts in [`tools/`](tools/README.md) (`tools/flash.sh`,
`tools/monitor.sh`, `tools/session.sh`).

Flashing a new build keeps the settings, the speaker bond and the Music
Assistant pairing: they live in NVS, which the firmware never erases.

## First-time setup

Open the serial console at 115200 baud. Every command answers with one line
starting with `OK` or `ERR`.

1. **Wi-Fi**

   ```
   bridge> wifi "My Network" "my pass phrase"
   ```

2. **Speaker**: put the speaker in pairing mode, then give its name (or part
   of it) or its Bluetooth address:

   ```
   bridge> speaker Motion+
   ```

   The bridge searches for it, pairs, and remembers the address. Later it
   reconnects by itself whenever the speaker is on.

3. **Music Assistant**: the player appears as `aptx-bridge-xxxx` (the last
   digits come from the MAC address). When Music Assistant asks for the
   player token, read it from the console:

   ```
   bridge> sendspin token
   OK token=SP:...
   ```

Then play something on the player in Music Assistant.

## Console reference

| Command | Purpose |
|---|---|
| `status` | One line per component: Wi-Fi, speaker link, codec, Sendspin |
| `get [key]` / `set <key> <value>` | Show or change any setting (`""` restores the default) |
| `wifi <ssid> [password]` | Store Wi-Fi credentials and reconnect |
| `speaker <address>\|<name>\|clear` | Choose the speaker |
| `codec auto\|aptxhd\|aptx\|sbc` | Codec preference; switches the running link |
| `rate 44100\|48000`, `bits 16\|24` | Sampling rate and sample width of the whole chain |
| `delay <ms>` | Static output delay towards Music Assistant (0..5000) |
| `transport auto\|flac\|pcm` | Formats offered to Sendspin |
| `name <name>` | Player name, also the host name |
| `bt scan` | Forget the remembered address and search by name again |
| `bt pair [s]` | Be discoverable for a while, for speakers that pair from their side |
| `bt unpair`, `bt disc` | Forget the bond / drop the link (it reconnects) |
| `bt stats` | Link and stream counters |
| `bt role master\|any`, `bt afh auto\|off` | Link role policy and channel avoidance next to Wi-Fi |
| `sendspin [status\|token\|guest on\|off\|restart]` | Sendspin client state and pairing token |
| `sendspin unpair confirm` | Erase the Music Assistant pairings |
| `factory-reset confirm` | Erase the bridge settings (keeps the Sendspin pairing) |
| `reboot` | Restart |

While streaming, the bridge prints a statistics line every few seconds
(`STATS`, `BT`, `SS`): queue overflows (`qfull`), late packets, underruns,
idle time per core, heap, sync error and Wi-Fi state. They are the first place
to look when the sound drops out.

## Limitations

- **One radio for Wi-Fi and Bluetooth.** The ESP32 time-shares its 2.4 GHz
  radio. aptX HD needs a steady share of airtime; the bridge asks to become the
  piconet master and keeps a large network buffer so the Wi-Fi side can work in
  bursts. A speaker that refuses the role switch leaves less margin. A strong
  Wi-Fi signal helps.
- **CPU headroom at 48 kHz / 24-bit** is the smallest of all settings, mainly
  for 24-bit FLAC decoding. If crackles appear, `bits 16` is the first thing to
  try.
- **Fixed sampling rate.** The Bluetooth link cannot change rate per track
  without a gap, so Music Assistant resamples everything to the configured
  rate.
- **Format changes are not seamless.** Changing codec, rate or bits causes a
  short silence; a rate change reconnects the speaker.
- **No OTA, no web UI, no MQTT yet.** Setup is through the serial console.

## Repository layout

| Path | Contents |
|---|---|
| `main/` | Application: start-up, console commands, statistics |
| `components/bt_source/` | A2DP source: connection manager, stream task, AVRCP, link policy |
| `components/codec/` | Codec plans and configurations for aptX HD, aptX and SBC |
| `components/freeaptx/` | Vendored libfreeaptx, 16/24-bit wrappers, fast encoder |
| `components/audio_pipe/` | PCM ring between the Sendspin client and the encoder |
| `components/sendspin_player/` | Sendspin player on sendspin-cpp |
| `components/config/` | Settings, serial console, Wi-Fi station |
| `test/host/` | Host test suite (CMake + CTest, no hardware needed) |
| `test/bench/` | On-device encoder benchmark |
| `tools/` | Build configuration, CI scripts, flashing and console scripts |
| `.github/workflows/` | CI: host tests, firmware builds, release files |
| `docs/` | Plan and design decisions |

Host tests:

```sh
cmake -S test/host -B build-host -G "Unix Makefiles"
cmake --build build-host -j
ctest --test-dir build-host --output-on-failure -LE bench   # without the encoder benchmark
```

## Documentation

- [`docs/DECISIONS.md`](docs/DECISIONS.md): pinned versions and the reasoning
  behind the design choices (codec plans, link role, coexistence, memory).
- [`docs/IMPLEMENTATION_PLAN.md`](docs/IMPLEMENTATION_PLAN.md): work packages
  and acceptance gates.
- Component READMEs under `components/*/README.md` and
  [`tools/README.md`](tools/README.md).

## Licence

Third-party code keeps its own licence: libfreeaptx in
`components/freeaptx/libfreeaptx/` is LGPL-2.1-or-later (see its `COPYING`).
A licence for the rest of the project is still to be added.

aptX and aptX HD are trademarks of Qualcomm. This project is not affiliated
with Qualcomm, Music Assistant or any speaker manufacturer.
