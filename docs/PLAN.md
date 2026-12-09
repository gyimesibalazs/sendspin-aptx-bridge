# ESP32 aptX Bluetooth Bridge for Music Assistant — Project Plan

Dec 9, 2026 · @Balázs

## Summary

The project builds ESP32 firmware that appears in Music Assistant as a Sendspin player and forwards the audio to a Soundcore Motion+ over Bluetooth A2DP using the aptX codec. No ready-made firmware does this today; existing ESP32 bridges (squeezelite-esp32, ESP32-A2DP) send SBC only.

**Goals**

- A permanent, unattended Wi-Fi to Bluetooth bridge: power it on and the speaker is a Music Assistant player.
- aptX (16-bit, 44.1 kHz, about 352 kbps) as the preferred codec, SBC as automatic fallback.
- Automatic reconnect when the speaker powers on or returns to range.

**Non-goals**

- LDAC. The Motion+ does not support it.
- Tight multi-room sync in the first release. Bluetooth adds a variable delay; a static offset is planned, sample-accurate sync is not.
- A commercial product. This is a homelab build; codec licensing is not cleared for distribution.

**The go/no-go question** is CPU headroom: can one classic ESP32 run Wi-Fi, the Sendspin client with its decoder and encryption, the aptX encoder and the Bluetooth stack at the same time without underruns? Phase 1 answers this with a benchmark before any integration work starts.

## Background and verified facts

Four facts make the project feasible. Items marked *verify* were not confirmed from a primary source and must be checked in Phase 0.

| Topic | What is known | Source |
| --- | --- | --- |
| Speaker codecs | The Motion+ is marketed with Qualcomm aptX. A third-party review reports aptX HD on hardware revisions from about 2023, and SBC and AAC alongside. An Anker forum answer says iOS falls back to SBC. *Verify* the actual codec list by reading the speaker's A2DP capabilities. | [aptx.com](https://www.aptx.com/products/soundcore-motion), [review](https://mychooz.com/?p=143426), [Anker forum](https://community.anker.com/t/does-the-soundcore-motion-use-the-aac-codec/71048) |
| ESP-IDF vendor codec | The latest ESP-IDF A2DP API lets a source register SBC, AAC or a vendor codec endpoint. Vendor codecs use `esp_a2d_source_register_vendor_codec_ops()` behind `CONFIG_BT_A2DP_CODEC_VENDOR_ENABLED`, with external codec mode (`BT_A2DP_USE_EXTERNAL_CODEC`). The ops struct has `select_cfg`, `cfg_in_caps` and `no_rtp_hdr`. *Verify* which release first ships this. | [ESP-IDF A2DP API](https://docs.espressif.com/projects/esp-idf/en/latest/api-reference/bluetooth/esp_a2dp.html) |
| aptX encoder | libfreeaptx is an open aptX and aptX HD implementation derived from FFmpeg, LGPL-2.1+, plain C. PipeWire uses the same library. | [libfreeaptx](https://github.com/iamthehorker/libfreeaptx/) |
| Sendspin client | `sendspin/sendspin-cpp` is the Open Home Foundation's C++ client library, published on the ESP-IDF Component Registry under Apache 2.0. It implements the player role and decodes FLAC, Opus and PCM. Recent versions require ESP-IDF v5.5.2 or later and make Noise encryption mandatory on every connection. | [sendspin-cpp](https://components.espressif.com/components/sendspin/sendspin-cpp), [spec](https://github.com/Sendspin/spec) |

**aptX on the wire** (from the Android and BlueZ codec definitions; *verify* against `a2dp-codecs.h` in BlueZ before coding):

- Classic aptX: vendor ID `0x0000004F`, codec ID `0x0001`. Capability byte = sample-rate bits (44.1 kHz `0x20`, 48 kHz `0x10`) OR channel mode (stereo `0x02`).
- Classic aptX frames are sent **without** an RTP header, which is what `no_rtp_hdr` exists for.
- Fixed 4:1 compression: 4 stereo PCM frames (16 bytes) become 4 bytes. At 44.1 kHz this is 352.8 kbps.
- aptX HD: vendor ID `0x000000D7`, codec ID `0x0024`, 24-bit input, 6 bytes per 4 frames, sent **with** an RTP header.

## Architecture

Audio moves through the device in one straight line, with the Sendspin library on the network side and the ESP-IDF Bluedroid stack on the radio side.

1. **Music Assistant** (Sendspin server) streams FLAC, Opus or PCM over a WebSocket on Wi-Fi.
2. **sendspin-cpp player role** receives, decrypts and decodes to PCM, 16-bit stereo at 44.1 kHz.
3. **PCM ring buffer** in PSRAM decouples network jitter from the Bluetooth cadence. Target depth 300 to 500 ms.
4. **Codec abstraction** pulls PCM and encodes with the codec negotiated for this connection: libfreeaptx for aptX, the ESP-IDF SBC encoder as fallback.
5. **A2DP source** (external codec mode) packs encoded frames into audio buffers and sends them with `esp_a2d_source_audio_data_send()` on a fixed timer.
6. **Motion+** decodes and plays.

**Tasks and core pinning** (starting point, to be tuned in Phase 1):

| Task | Core | Notes |
| --- | --- | --- |
| Wi-Fi, lwIP, Bluetooth controller | 0 | ESP-IDF defaults |
| Sendspin client and decoder | 1 | The heaviest network-side work |
| aptX encoder and A2DP send timer | 1 | High priority, must never starve |
| Control: connection manager, AVRCP, config | 0 | Low priority |

**Design points**

- **Codec interface.** One small C interface (`init`, `encode`, `frame_bytes`, `caps`, `uses_rtp_header`) with aptX and SBC behind it. aptX HD plugs in later without touching the pipeline.
- **Negotiation.** Register aptX on the lowest stream endpoint ID so it is preferred, and keep SBC registered; A2DP requires an SBC endpoint.
- **Clocking.** The ESP32 paces the Bluetooth stream from its own clock, while Sendspin expects playback locked to the server clock. The first release uses buffer-level control: drop or duplicate a few samples when the ring buffer drifts past thresholds.
- **Latency reporting.** Bluetooth adds roughly 150 to 250 ms. A configurable static delay is reported to, or compensated in, the Sendspin player so grouped playback is close.
- **Volume and transport.** Sendspin volume maps to AVRCP absolute volume when the speaker supports it, with software gain as fallback. Speaker button presses arriving over AVRCP are forwarded through the Sendspin controller role.
- **Sample rate.** The pipeline runs at 44.1 kHz only. The Sendspin player advertises that as its sole supported rate so the server resamples, not the ESP32.

## Hardware and toolchain

The target is a classic dual-core ESP32 with PSRAM; no other ESP32 family member can do this job.

- **Module:** ESP32-WROVER-E (or WROVER-IE with an external antenna), 4 MB PSRAM, 8 MB flash or more. The ESP32-S3, C3 and C6 have no Bluetooth Classic and cannot run A2DP.
- **Antenna:** Wi-Fi and Bluetooth share one 2.4 GHz radio. An external antenna and a strong Wi-Fi signal at the mounting spot matter more than any software setting.
- **Power:** a stable 5 V USB supply. Brown-outs during combined Wi-Fi and Bluetooth transmission are a common cause of resets.
- **ESP-IDF:** the newest stable release that contains the A2DP vendor codec API, and at least v5.5.2 for sendspin-cpp. Phase 0 pins the exact version.
- **Components:** `sendspin/sendspin-cpp` from the Component Registry; libfreeaptx vendored as a local component.
- **Key sdkconfig options:** Bluedroid with Classic Bluetooth and A2DP enabled, `BT_A2DP_USE_EXTERNAL_CODEC`, `BT_A2DP_CODEC_VENDOR_ENABLED`, software Wi-Fi/Bluetooth coexistence, SPIRAM enabled with Wi-Fi and lwIP allocations allowed in PSRAM, 240 MHz CPU, compiler optimisation for performance.
- **Flash layout:** a single large factory app partition at first. Wi-Fi plus Classic Bluetooth plus the Sendspin dependencies will not fit a default dual-OTA layout on 4 MB.

## Phases

Six phases run in order; each ends in a gate that must pass before the next starts. Phases 0 to 2 contain all the technical risk and need no network code.

### Phase 0: Verification and scaffolding

- Read the ESP-IDF source for the vendor codec API and the `a2dp_source_aac` example. Pin the ESP-IDF version.
- Confirm the aptX capability layout and IDs against BlueZ `a2dp-codecs.h`.
- Read the sendspin-cpp integration docs; note the player-role audio callback, the sync hooks and the pairing flow.
- Create the project skeleton, sdkconfig defaults and partition table.

**Gate:** an empty app builds and boots with Wi-Fi and Bluedroid A2DP source both initialised; free heap and PSRAM are logged.

### Phase 1: aptX encoder benchmark (go/no-go)

- Vendor libfreeaptx as a component; strip the decoder and CLI tools.
- Host unit test: encode a reference WAV on the PC with the vendored code and compare byte-for-byte with stock `freeaptxenc`.
- On-device benchmark: encode 10 s of generated audio, report microseconds per second of audio, with Wi-Fi and Bluetooth idle and then active.

**Gate:** encoding uses at most 40% of one core at 240 MHz. Above that, try compiler flags and IRAM placement of the hot loops; if it stays above 60%, stop and fall back to the SBC-only design.

### Phase 2: aptX A2DP proof of concept

- Register the aptX vendor endpoint plus SBC. Implement `select_cfg`, `cfg_in_caps` and `no_rtp_hdr`.
- Scan, pair and connect to the Motion+ by name or address. Log the speaker's full capability list.
- Stream a generated 1 kHz sine and an embedded music clip through the encoder on a paced timer.

**Gate:** the log shows aptX selected, the clip plays cleanly for 30 minutes with zero send failures, and forcing SBC also works.

### Phase 3: Sendspin integration

- Add sendspin-cpp, bring up Wi-Fi, complete pairing with Music Assistant.
- Implement the player role: decoded PCM into the ring buffer, 44.1 kHz only, format preference FLAC first.
- Wire play, pause, stop and stream-clear to the A2DP media control and buffer flush.
- Measure CPU per task and heap under real playback. Compare FLAC, Opus and PCM as the transport format.

**Gate:** a track started from Music Assistant plays on the Motion+ over aptX for 2 hours with no audible dropouts and at least 15% idle time on each core.

### Phase 4: Robustness and control

- Connection manager: auto-reconnect with back-off when the speaker powers off, auto-off or leaves range; Sendspin player state follows Bluetooth state.
- Volume through AVRCP absolute volume with software fallback; speaker buttons forwarded as controller commands.
- Buffer-drift control and the static latency offset.
- Wi-Fi reconnect, watchdogs, brown-out and crash recovery.

**Gate:** a 24-hour soak including five speaker power cycles and one Wi-Fi outage recovers every time without a manual reset.

### Phase 5: Configuration and release

- Provisioning for Wi-Fi credentials and the target speaker (serial console first; a captive portal is optional).
- Settings in NVS: speaker address, codec preference, latency offset, player name.
- OTA updates if the flash size allows, README with build and flash steps.
- Optional: aptX HD endpoint, enabled only if Phase 2 showed the speaker advertises it and Phase 3 left the CPU headroom.

**Gate:** a factory-fresh board can be flashed, provisioned and playing in under 10 minutes using only the README.

## Risks and fallbacks

CPU budget and the maturity of the vendor codec API are the two risks that could end the project; the rest degrade quality without blocking it.

| Risk | Likelihood | Mitigation or fallback |
| --- | --- | --- |
| CPU budget exceeded once the decoder, Noise encryption and aptX run together | Medium | Phase 1 and 3 measurements. Switch the Sendspin transport to PCM or Opus, whichever is cheapest. Last resort: ship SBC at high bitpool. |
| Vendor codec API missing in a stable release, or buggy | Medium | Pin a specific commit. Fallback is BTstack's ESP32 port, which has its own A2DP source with vendor codec support, at the cost of rewriting the Bluetooth layer. |
| Speaker rejects the aptX configuration | Low | Capture the capability exchange in Phase 2; compare with a Linux PipeWire trace of the same speaker. |
| Wi-Fi and Bluetooth coexistence causes dropouts | Medium | External antenna, deeper ring buffer, lower-bitrate Sendspin transport, a quiet Wi-Fi channel. |
| RAM exhaustion with Bluedroid, Wi-Fi and the WebSocket stack | Medium | PSRAM for buffers and Wi-Fi allocations, release BLE memory, trim unused Bluedroid profiles. |
| Sendspin clock sync fights the Bluetooth pacing | Medium | Accept loose sync in the first release; the bridge is primarily a single-room player. |
| Speaker auto-off breaks the always-on promise | High | Cannot be fixed in firmware. Check the Soundcore app for an auto-off setting; otherwise the speaker must be woken by hand. |
| libfreeaptx licence (LGPL) and aptX trademark | Low for private use | Keep the encoder as a separable component. Do not distribute binaries without a licence review. |

## Repository layout and notes for the implementing agent

The repository is a standard ESP-IDF project with each concern in its own component so phases can be built and tested in isolation.

```
esp32-aptx-bridge/
  CMakeLists.txt
  sdkconfig.defaults
  partitions.csv
  main/
    app_main.c            startup, task creation
    idf_component.yml     sendspin/sendspin-cpp dependency
  components/
    freeaptx/             vendored encoder, upstream commit noted
    codec/                codec interface, aptx and sbc back ends
    bt_source/            A2DP source, endpoints, AVRCP, connection manager
    audio_pipe/           PSRAM ring buffer, drift control, gain
    sendspin_player/      C++ glue to sendspin-cpp player and controller roles
    config/               NVS settings, serial console provisioning
  test/
    host/                 encoder bit-exactness test, ring buffer tests
    bench/                on-device encoder benchmark app
  docs/
    PLAN.md               this plan
    DECISIONS.md          pinned versions and findings per phase
```

**Working rules**

- Do not trust API names or constants in this plan without checking them. Read the pinned ESP-IDF headers and the sendspin-cpp docs first and record what was found in `DECISIONS.md`.
- Work one phase at a time and stop at each gate. Gates in Phases 1 to 4 need measurements or listening on real hardware, which only the owner can do; provide the exact log lines or commands to run.
- Everything that can be tested on the host must be: the encoder, the codec interface, the ring buffer and the drift logic.
- Log through `ESP_LOGx` with one tag per component. Print a periodic stats line: buffer fill, underruns, send failures, CPU per task, free heap.
- Keep SBC working at every commit. It is the fallback and the reference for A/B listening.
- No secrets in the repository. Wi-Fi credentials and pairing tokens live in NVS only.

## Open questions

- [ ] Which ESP32 board is on hand, and does it have PSRAM and an external antenna connector?
- [ ] Which ESP-IDF release first contains the A2DP vendor codec API?
- [ ] Does this Motion+ unit advertise aptX HD and AAC, or aptX and SBC only?
- [ ] Does sendspin-cpp expose decoded PCM through a callback, or does it assume an I2S sink that must be replaced?
- [ ] Can the mandatory Noise encryption in current sendspin-cpp run on a classic ESP32 at audio bitrates, and which library version is the best fit?
- [ ] How does the Sendspin player role report or accept a fixed output latency?
- [ ] Is a single bridge enough, or should the design allow several boards, one per speaker?
