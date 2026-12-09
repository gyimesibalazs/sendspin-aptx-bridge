# Implementation plan

This refines `PLAN.md` with what was checked against the sources, and splits the work into packages.
Where the two documents disagree, this one holds.

## Verified facts and pins

### Board

- Full bridge: ESP32-WROVER (4 MB PSRAM, 4 MB flash is enough). sendspin-cpp needs far more internal RAM than
  Wi-Fi plus Bluedroid leave free without PSRAM (inbound ring, decoder buffers, three task stacks).
- ESP32-WROOM-32 (no PSRAM): supported for the Bluetooth-only builds (encoder benchmark, A2DP proof of concept).
  The full bridge on a WROOM is a stretch goal, decided on measured free heap; see "WROOM track" below.
- All board differences live in `sdkconfig.defaults.wrover` / `sdkconfig.defaults.wroom`; code asks the heap
  (`heap_caps_malloc_prefer`) and never assumes PSRAM.

### ESP-IDF

- The A2DP source vendor codec API exists only on the master branch (v6.3-dev); no release branch or tag has it.
  The project pins a master commit; the hash is recorded in `DECISIONS.md` and checked at configure time.
- Kconfig: `BT_A2DP_ENABLE`, `BT_A2DP_USE_EXTERNAL_CODEC`, `BT_A2DP_CODEC_VENDOR_ENABLED`,
  `BT_A2DP_CODEC_VENDOR_VALUE_LEN_MAX` (default 11, enough for aptX HD's 5 value octets),
  `BT_A2DP_SEP_NUM_MAX=3`.
- API: `esp_a2d_source_register_stream_endpoint(seid, mcc)`, `esp_a2d_source_register_vendor_codec_ops(ops)`
  (`select_cfg`, `cfg_in_caps`, `no_rtp_hdr`), `esp_a2d_audio_buff_alloc/free`,
  `esp_a2d_source_audio_data_send(conn_hdl, buf)`. Negotiated codec arrives in `ESP_A2D_AUDIO_CFG_EVT`, MTU in
  `ESP_A2D_CONNECTION_STATE_EVT` (`audio_mtu`), all sink endpoints in `ESP_A2D_REPORT_SNK_ALL_CODEC_CAPS_EVT`.
- External codec mode removes the stack's SBC encoder and its pacing. Consequences:
  - the application encodes SBC itself (`espressif/esp_audio_codec`, `esp_sbc_enc_*`); the stack adds the SBC
    payload header, the app sets `number_frame`;
  - the application paces every send from its own clock; the stack sends at once;
  - overload is mostly silent: `ESP_FAIL` only when the 27-buffer queue is full, below that the stack drops
    packets without an event. Accurate pacing is the only protection.
- Lower SEID = higher priority when the ESP32 initiates: aptX HD on SEID 0, aptX on SEID 1, SBC on SEID 2 (a
  preference that excludes a vendor codec puts SBC in its place). One SBC endpoint is mandatory; every SEID is
  registered explicitly, SBC first.
- Vendor payload: the stack adds no header; with `no_rtp_hdr` the L2CAP payload is exactly the app's bytes and
  may be as large as the L2CAP MTU. SCMS-T is compiled out.
- AVRCP: the ESP32 is Controller for absolute volume (`esp_avrc_ct_send_set_absolute_volume_cmd_by_handle`,
  volume-change notifications) and Target for the speaker's buttons (`ESP_AVRC_TG_PASSTHROUGH_CMD_EVT`).
- Static footprint of Wi-Fi STA + Bluedroid classic + external codec: image about 1.3 MB, IRAM close to full.
  IRAM is the tight static resource; Wi-Fi/lwIP IRAM optimisations are the first thing to switch off.

### aptX

- libfreeaptx vendored unpatched in `components/freeaptx`, encoder context about 4.4 KB, decoder dropped by the
  linker. `aptx16_encode()` takes 16-bit PCM; bit-exact against stock `freeaptxenc` (host test).
- Classic aptX endpoint: codec type `0xFF`, vendor ID `4F 00 00 00`, codec ID `01 00`, one value byte
  (rate nibble: 44.1 kHz `0x2`, 48 kHz `0x1`; channel nibble: stereo `0x2`) → configuration `0x22`.
  No RTP header, no payload header, 4 bytes per 4 stereo frames, 44100 bytes/s at 44.1 kHz.
- Reference pacing (Android): one packet per 15 ms, seven of 660 bytes then one of 672, sized for one 2-DH5
  baseband packet; never more than the MTU, always whole codewords.
- One encoder context per stream; reset only at stream start. Sync is carried in the bitstream.
- aptX HD endpoint: vendor ID `D7 00 00 00`, codec ID `24 00`, five value bytes (rate and channel nibbles as for
  aptX, then four reserved zero bytes) → configuration `22 00 00 00 00`. With RTP header (timestamp in PCM frames),
  no payload header, 6 bytes per 4 stereo frames. Packets of 660 bytes (440 frames, a nominal 9.98 ms), the largest
  whole-codeword payload that fits one 2-DH5 baseband packet with the L2CAP and RTP headers. Built when Kconfig
  `CODEC_APTX_HD` is on (default); the preference `auto` then means aptX HD, aptX, SBC.
- aptX HD carries about 1.5 times the bit rate of classic aptX and needs more packets per second, so it takes
  correspondingly more of the air time Wi-Fi and Bluetooth share; it is selectable (`codec aptxhd|aptx|sbc|auto`)
  so it can be compared with classic aptX.

### Sendspin

- `sendspin/sendspin-cpp` 0.10.x from the Component Registry (C++20). Noise encryption is mandatory.
- The library pushes decoded PCM: `PlayerRoleListener::on_audio_output(span pcm, format, timeout_ms)` on its sync
  task, with back-pressure through the return value. It owns no audio driver. The app reports progress with
  `PlayerRole::notify_audio_played(frames, finish_timestamp)` on the `esp_timer` clock; this is what keeps the
  player in sync, so it must be steady (derived from frames sent, not from callback times).
- Formats advertised: FLAC then PCM at the configured rate and sample width (setting `rate`, 44.1 or 48 kHz;
  `bits`, 16 or 24), stereo; a 24-bit configuration adds the same codecs at 16 bits as a fallback. See
  DECISIONS.md, "Sampling rate and sample width". Opus is not usable: the server
  encodes Opus at 48 kHz only. Opus, artwork, visualizer, colour and source roles are switched off in Kconfig.
- Pause and stop both arrive as `on_stream_end()`; seek is handled inside the library.
- Latency: `output_delay_ms` is the protocol's static delay (Music Assistant shows it as a player setting and can
  change it; the client persists it). `required_lead_time_ms` must cover the audio held in the A2DP ring.
- The device runs the WebSocket server (port 8928, `/sendspin`) and must advertise `_sendspin._tcp` itself with
  `espressif/mdns`.
- Pairing: the device prints its pairing token on the serial console; the operator enters it in Music Assistant.
  Identity and pairings are stored through a persistence provider backed by NVS.
- Buttons: controller role, `send_command({PLAY|PAUSE|NEXT|PREVIOUS|…})`. Speaker volume changes are reported
  with `player.update_volume()`.

## Design

```
MA ──Wi-Fi/WebSocket──► sendspin-cpp (decrypt, decode, clock-align)
                            │ on_audio_output (PCM stereo, 44.1/48 kHz, 16/24-bit)
                            ▼
                     audio_pipe ring (PCM, 150–300 ms)  ──► gain/mute
                            │ pulled by the stream task
                            ▼
                     codec (aptx | sbc)  ──► esp_a2d_source_audio_data_send, paced by esp_timer deadlines
                            │ frames sent → steady clock → notify_audio_played
                            ▼
                         speaker
```

- **Stream task** (core 1, high priority): wakes on absolute `esp_timer` deadlines, pulls PCM for one packet from
  the ring, encodes, sends. An empty ring is filled with silence while the stream is started, so the link cadence
  never stops; underruns are counted. `ESP_FAIL` from the send skips that packet's audio and is counted; the
  deadline schedule is never stretched.
- **Clocking:** the ESP32 crystal paces Bluetooth; sendspin-cpp already aligns PCM to the server clock (inserting
  or dropping samples) using the progress reports, so the ring needs no drift logic of its own. The ring only
  absorbs jitter.
- **Codec interface** (`components/codec`): `codec_ops_t { name, mcc(), init(rate), packet_plan(mtu) → frames
  per packet + interval, encode(pcm, frames, out, cap), uses_rtp_header, close }`. Back ends: aptX, SBC.
  The bt_source picks the back end from `ESP_A2D_AUDIO_CFG_EVT`.
- **Connection manager** (`components/bt_source`): target speaker by address (NVS) or by name on first run;
  reconnect with back-off; opens the stream when audio is wanted and the link is up; suspends it after a period of
  silence. The speaker initiating the connection is also accepted.
- **Memory placement:** PCM ring and sendspin buffers prefer PSRAM; Bluedroid and Wi-Fi/lwIP allocations may go
  to PSRAM on the WROVER; task stacks and encoder state stay internal.
- **Flash:** 4 MB, one factory app of about 3 MB plus NVS. OTA is not planned on 4 MB.

## Work packages

Each package is one agent, owns the listed paths only, builds its work, and reports measurements. Only one
package at a time uses the board.

| # | Package | Owns | Needs | Board |
|---|---------|------|-------|-------|
| 1 | Scaffold: project files, board configs, flash/monitor scripts (Windows COM port from WSL), boot gate, on-device encoder benchmark | top level, `main/`, `tools/`, `test/bench/`, `docs/DECISIONS.md` | – | yes |
| 2 | Codec interface with aptX and SBC back ends; PCM ring with gain; host tests | `components/codec`, `components/audio_pipe`, `test/host/{codec,audio_pipe}` | freeaptx | no |
| 3 | A2DP source: endpoints, vendor ops, stream task, AVRCP, connection manager; proof-of-concept app playing a generated tone and an embedded clip | `components/bt_source`, PoC wiring in `main/` | 1, 2 | yes, speaker on |
| 4 | Settings and console: NVS settings, serial console (Wi-Fi, speaker, codec preference, player name), Wi-Fi bring-up | `components/config` | 1 | short |
| 5 | Sendspin glue: player, controller, persistence, mDNS, latency reporting; final `main` | `components/sendspin_player`, `main/` | 3, 4 | yes, speaker + Music Assistant |
| 6 | Robustness: reconnect paths, watchdogs, stats line, README | all | 5 | yes |

Packages 1 and 2 run in parallel; then 3 and 4 in parallel; then 5; then 6.

## Gates

| Gate | Measured by | Pass |
|------|-------------|------|
| G0 boot | package 1 | Wi-Fi and Bluedroid A2DP source both initialised; free internal heap and PSRAM logged, with and without PSRAM enabled |
| G1 encoder | package 1 | aptX encode ≤ 40 % of one core at 240 MHz with radios active (stop above 60 %) |
| G2 aptX link | package 3 + owner listening | aptX negotiated, clean tone and clip, zero send failures over 30 min; forced SBC also plays |
| G3 bridge | package 5 + owner listening | a track from Music Assistant plays over aptX for 2 h, no dropouts, ≥ 15 % idle per core |
| G4 soak | package 6 + owner | 24 h with speaker power cycles and a Wi-Fi outage, no manual reset |

## WROOM track

- G0 logs free internal heap with PSRAM disabled on the same board; that is the WROOM budget.
- Bluetooth-only builds (G1, G2) are built for both configurations from the start.
- The full bridge on a WROOM is attempted only after G3, and only if the measured budget makes it plausible:
  PCM transport, minimum sendspin buffer capacity, reduced Wi-Fi buffers, IRAM optimisations off. If it does not
  fit, the WROOM remains a Bluetooth-only test target.

## Owner input needed

- Before package 3: the speaker switched on and in pairing mode near the board.
- Before package 5: Wi-Fi credentials (entered on the serial console, stored in NVS only) and a Music Assistant
  instance with the Sendspin provider.
- Listening checks at G2 and G3.
