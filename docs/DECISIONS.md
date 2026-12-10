# Decisions

Pinned versions and design-relevant findings. Measurements are not recorded
here; they belong to the gate reports.

## Pins

| Item | Pin |
|------|-----|
| ESP-IDF | one master commit (v6.3-dev), recorded only in `tools/ci/idf-version`. `tools/cmake/board.cmake` reads it and warns at configure time when the active ESP-IDF is at another commit; the CI build installs exactly that commit. |
| Toolchain | the one installed by that ESP-IDF commit (`xtensa-esp-elf` esp-16.2.0_20261109, GCC 16.2) |
| libfreeaptx | `476e2d56b0374c643c50bc37ab5cfee3012e2144`, vendored unmodified in `components/freeaptx` (see its README) |
| Flash tools | esptool 5.7 and pyserial 3.5 in the Windows Python used by `tools/` |

The A2DP source vendor codec API (`esp_a2d_source_register_stream_endpoint`,
`esp_a2d_source_register_vendor_codec_ops`) exists only on ESP-IDF master, so
no release can be used. Moving the pin means re-running the boot gate and the
A2DP tests: the API and the stack behaviour behind it are still changing.

## Build and board configuration

- One board configuration: an ESP32 with PSRAM (WROVER class), in
  `sdkconfig.defaults`. Boards without PSRAM are not supported: the Sendspin
  client with its buffers does not fit next to Wi-Fi and Bluetooth Classic
  in internal RAM, and a reduced configuration would leave too little
  network buffer to ride out the time the radio spends on Bluetooth.
  Optional variants are overlays (`-DOVERLAY=<name>`,
  `tools/sdkconfig.overlay.<name>`). Each build directory keeps its own
  `sdkconfig`.
- Missing PSRAM stops the device instead of running degraded:
  `SPIRAM_IGNORE_NOTFOUND` is off, so the startup code aborts when the chip
  does not answer, and the application checks again before it starts
  anything (`mem_report_require_psram()`), logging the reason repeatedly
  and doing nothing else. The build itself refuses a configuration without
  `CONFIG_SPIRAM` or with `SPIRAM_IGNORE_NOTFOUND` (`board_check_config()`,
  and an `#error` in `main/mem_report.c`).
- The build includes only `main`, `esp_psram` and their dependencies
  (`COMPONENTS`). `esp_psram` must stay in the build: a component outside the
  build has no Kconfig, and the PSRAM lines of the defaults would be
  dropped silently.
- Partition table: NVS, PHY data, one 3 MB factory app; no OTA on 4 MB flash.
- CPU 240 MHz, flash QIO 80 MHz, `-O2` for the whole image, FreeRTOS tick
  1 kHz, run-time statistics on (per-task CPU), task watchdog on with panic.
- C++: the toolchain default standard (gnu++26) covers C++20. Exceptions and
  RTTI are off (ESP-IDF default); a component that needs them must say so.

## Memory

- Flash in QIO mode and PSRAM at 80 MHz. Most code runs from flash through the cache and the large buffers live in
  PSRAM. With DIO flash and 40 MHz PSRAM, streaming aptX HD leaves each core
  only a small idle margin, and the extra load when a stream starts (the
  Sendspin server sends its buffer ahead while the Bluetooth stream starts)
  can starve an idle task for longer than the task watchdog allows, which
  resets the device. QIO doubles the flash read bandwidth and 80 MHz the PSRAM
  bandwidth, so each cache miss costs about half as long; the Bluetooth
  stack, FLAC decoding and the Wi-Fi tasks gain the most, and each change
  helps on its own.
- IRAM is the tight static resource with Wi-Fi and Bluedroid together. The
  lwIP IRAM speed optimisations and the extra Wi-Fi one are off. The main
  and RX Wi-Fi ones (`ESP_WIFI_IRAM_OPT`, `ESP_WIFI_RX_IRAM_OPT`) stay on:
  the image leaves room for them, and from flash the Wi-Fi driver's hot
  paths miss the cache more often because PSRAM traffic shares the bus, so
  Wi-Fi takes more of core 0, which it shares with the Bluetooth controller
  and host. SoftAP support is off.
- Wi-Fi RX buffers and block-ack window are set to the values ESP-IDF uses
  without PSRAM. With PSRAM enabled ESP-IDF raises them by default, and the
  static RX buffers must be in internal DMA-capable RAM, which the radio
  stacks need. With PSRAM ESP-IDF also forces static Wi-Fi TX buffers
  (internal RAM, allocated at init); the player transmits little
  (acknowledgements, short protocol messages), so their number is halved.
- TCP receive window and socket mailbox are raised well above the lwIP
  defaults. Audio and the Sendspin time-sync messages share one TCP
  connection; with a window of a few segments the receiver takes little
  more than the audio rate while the radio is shared with Bluetooth, the
  server's backlog grows, time-sync replies arrive too late to be used,
  clock sync is lost and the player's buffer runs dry. The window's
  segments sit in Wi-Fi RX buffers, which are in PSRAM.
- Task stacks may be placed in PSRAM when a task asks for it
  (`FREERTOS_TASK_CREATE_ALLOW_EXT_MEM`); the Sendspin library's protocol
  and HTTP server tasks do. Such a task must never write flash or be timing
  critical: it cannot run while the flash cache is disabled.
- Wi-Fi/lwIP and Bluedroid allocations prefer PSRAM; BSS and task
  stacks stay internal. `malloc()` keeps blocks up to 16 KB internal: the aptX
  encoder context is a plain `malloc()` inside libfreeaptx and must not land
  in PSRAM.
- The image requires ESP32 revision 3 or later (`ESP32_REV_MIN_3`): older
  chips need the PSRAM cache workaround, which adds memory barriers to all
  code. WROVER-E modules are revision 3.
- The ESP32 maps at most 4 MB of PSRAM into its address space; a module with
  an 8 MB chip boots with 4 MB usable and a warning.

## Continuous integration and releases

- `.github/workflows/build.yml` runs the host tests and builds the bridge,
  the `spk` overlay, the proof of concept and the benchmark; the steps are
  scripts in `tools/ci/` so they run the same way locally.
- ESP-IDF is installed natively at the pinned commit (shallow fetch of that
  commit and its submodules, `install.sh esp32`), and the tree and its tools
  are cached per commit. The `espressif/idf` container images are built for
  releases and moving branches; checking out another commit inside one
  still needs that commit's submodules and toolchain, so it saves nothing
  and adds a second toolchain to keep apart.
- Release files are named after `git describe`. The merged image
  (`-full.bin`) starts at 0x0 and `merge-bin` fills the gaps between the
  images with 0xFF, so it also overwrites the NVS partition: it is for a
  first install. An update writes the app image alone (or bootloader,
  partition table and app at their offsets), which leaves NVS and with it
  the settings and pairings untouched.
- `dependencies.lock` is not versioned, so a CI build resolves the managed
  components' version ranges afresh; the direct dependencies are pinned
  exactly or to patch releases in the components' `idf_component.yml`.

## Bluetooth

- Bluedroid, Classic only: controller in BR/EDR mode, BLE memory released at
  init, BLE host off. A2DP source with `BT_A2DP_USE_EXTERNAL_CODEC`,
  `BT_A2DP_CODEC_VENDOR_ENABLED`, three stream endpoints
  (`BT_A2DP_SEP_NUM_MAX=3`, the most the stack allows with vendor codecs):
  aptX HD, aptX and SBC, best first, because the stack takes the lowest
  matching SEID when the ESP32 initiates. AVRCP controller and target.
- External codec mode removes the stack's SBC encoder and its pacing: the
  application encodes SBC as well as aptX, and paces every send itself.
- `esp_a2d_source_init()` succeeds without any stream endpoint registered;
  endpoints are registered after init and before connecting.
- `esp_avrc_tg_init()` is deprecated on this ESP-IDF; use
  `esp_avrc_tg_init_with_cfg()`.
- Controller and Bluedroid host tasks run on core 0, the stream task on
  core 1 at the highest application priority. The Sendspin library's
  threads (decode and sync, protocol; pthreads) are unpinned: on core 0
  alone they saturate it together with both radio stacks (the Bluetooth
  host then answers late and packets queue until the stack drops them), on
  core 1 alone together with the stream task and its encoder.
- The ESP32 asks to be piconet master on the audio link. Bluedroid's role
  table only prefers master for A2DP when several links exist, and many
  speakers make themselves master when they accept a connection. As slave,
  the speaker polls and transmits on its own schedule and picks the hopping
  channels, without knowing when software coexistence has handed this
  device's radio to Wi-Fi; those exchanges fail and are retransmitted, the
  link is congested much of the time, the stack's transmit queue overflows
  and audio packets are dropped (heard as short dropouts, worse with aptX HD,
  whose larger packets need more air time). The retransmission churn also
  costs the Bluetooth host and controller tasks noticeable CPU on core 0. As
  master, the controller schedules the link around the coexistence slices.
  Two mechanisms: the bt component is compiled with
  `BTA_AV_ROLE=BTA_MASTER_ROLE_ONLY` (from `components/bt_source/CMakeLists.txt`),
  so the stack requests the switch when the link opens and at each stream
  start; and bt_source retries a few times while the link stays slave
  (`BTM_SwitchRole`, a stack internal), because the request at connect time
  does not always succeed. Stored setting `bt_role` (master | any; console
  `bt role`).
- The connected Wi-Fi channel plus a 2 MHz guard band is marked bad in the
  AFH host channel classification (stored setting `bt_afh`, auto | off;
  console `bt afh`). The range follows the station's channel, checked every
  stats period, and is re-applied on every Bluetooth connection. As master
  the controller uses it for the hop set; as slave it is only a report to
  the speaker. With the master role in place it did not measurably change
  the stack's queue or the access point's retransmissions to this device:
  the controller already learns the Wi-Fi channel from the coexistence
  module. It stays on because it costs nothing and protects the case where
  that does not happen.
- Raising the BR/EDR transmit power and restricting the ACL packet types
  (no 3 Mbit/s packets) were measured with the ESP32 as slave and did not
  reduce the losses; they remain diagnostics (`bt txpwr`, `bt pkt`, `bt afh`,
  `bt link`), not defaults.

## aptX encoder cost

- libfreeaptx is compute-bound on the ESP32: the QMF analysis and the
  adaptive predictor are 64-bit multiply-accumulate loops, and the Xtensa
  core has no 64-bit add, so each tap costs a multiply pair plus a carry
  branch. The component is therefore compiled at `-O3`, which is cheaper than
  `-O2`; `-funroll-loops` on top makes it slower, and placing the encoder code
  in IRAM changes almost nothing, so it stays in flash. Radio activity on
  core 0 does not slow the encoder on core 1.
- The encoder's lookup tables are placed in internal RAM
  (`components/codec/linker.lf`). In flash they share the small two-way
  flash cache with the encoder code, and whether they collide depends on
  where the linker happens to place them: an unrelated change elsewhere in
  the firmware can make the encoder several times slower, the stream task
  then misses its deadlines and the idle tasks starve until the task
  watchdog resets the device. With the tables in RAM the encoder's cost no
  longer depends on the rest of the image.
- Classic aptX at 44.1 kHz therefore takes a large share of one core; see the
  G1 report for the figures and the resulting decision.

## A2DP source (components/bt_source)

- All Bluedroid callbacks only copy their parameters into a queue; one
  bt_source task on core 0 owns the connection state, calls the stack's
  control functions and opens and closes encoders. A callback that blocked
  or allocated would stall the stack's own task and with it every profile.
- The SBC source endpoint must list the capabilities A2DP makes mandatory
  for a source (mono besides a stereo mode, all four block lengths, 8
  subbands, loudness). The stack refuses a narrower endpoint and silently
  keeps its default one, which offers configurations the encoder does not
  implement. The SBC codec's local capability therefore lists everything the
  encoder can do plus mono; when it configures the stream itself the stack
  prefers 44.1 kHz joint stereo, 16 blocks, 8 subbands, loudness, so mono is
  only chosen by a sink that supports nothing else, and the encoder refuses
  it when opened.
- Every SEID is registered explicitly, also those that carry SBC: the stack
  pre-fills an unregistered SEID with its default SBC endpoint, which offers
  configurations the encoder does not implement. The stack refuses a vendor
  registration that would replace the last SBC endpoint, so the highest
  SEID (SBC) is registered first, then the lower ones.
- The endpoint set follows the codec preference: the vendor codecs it allows
  best first, SBC on every other SEID (auto and aptxhd: aptX HD, aptX, SBC;
  aptx: aptX, SBC, SBC; sbc: SBC on all three). A codec the preference
  excludes is not registered, so a speaker that opens the connection itself
  cannot choose it either.
- Endpoints can only be registered while no link exists. A preference change
  on a live link therefore suspends the stream and asks for the new
  configuration with `esp_a2d_source_set_pref_mcc()`; the endpoints follow at
  the next disconnect. That only reaches codecs whose endpoint was registered
  when the link was opened: for any other one the stack never looked at the
  speaker's matching endpoint, so the link is reconnected with the new set.
  The preferred configuration is forgotten by the stack when the peer goes
  away, so it is applied again on every connection.
- Media start and suspend go through `esp_a2d_media_ctrl_by_handle()`; the
  stream task is only started on the audio-state STARTED event, because
  `esp_a2d_source_audio_data_send()` refuses packets until then.
- The stream task sends on absolute deadlines taken from the codec's packet
  plan, waits with an esp_timer one-shot and a task notification, and never
  stretches the schedule. The one-shot is dispatched from the timer
  interrupt (`ESP_TIMER_SUPPORTS_ISR_DISPATCH_METHOD`): dispatched by the
  esp_timer task, which runs on core 0 below the Wi-Fi and Bluetooth
  controller tasks, the wake-up is delayed for as long as the radios keep
  that core busy, and packets go out late in bursts. A deadline missed by more than a resync threshold
  moves the schedule to the present instead of sending a burst, because a
  burst overflows the stack's transmit queue and the speaker's buffer.
- The playback position reported to the application is derived from the same
  deadlines, so it is the time at which the speaker is expected to have
  received the audio, without its own latency.
- The speaker's endpoint list as reported by the stack contains only codecs
  the stack can match: SBC, AAC when AAC support is compiled in, and vendor
  codecs for which a local endpoint exists. A speaker's aptX HD endpoint is
  therefore only visible while a local aptX HD endpoint is registered;
  finding out whether it offers AAC would need a build that registers an
  AAC endpoint.
- Without a stored address the speaker is found by inquiry, which only sees
  it while it is discoverable (in pairing mode). Once connected, its address
  is stored and later connections page it directly, so pairing mode is only
  needed the first time or after the pairing was removed.
- The stack reports transmit congestion and dropped media packets only as
  log lines (L2CAP "is_cong_cback_context" when a congested channel clears
  with a packet waiting; "bta_av_co_audio_drop"; AVDTP "Dropped media
  packet"). The congestion line itself is harmless: the packet is queued and
  sent on the next completed-packets event. It is printed once per packet
  while the channel hovers at its limit, and printing it on the console
  blocks the stack's task. The queue-overflow warning is printed inside the
  send call, in the stream task. bt_source therefore counts these lines
  through a log hook (`bt_source_log_tap_start()`, counters in
  `bt_source_stats_t`) and suppresses the congestion and queue-overflow
  lines by default (console: `bt log show`). The L2CAP flush
  timeout of the media channel is infinite, so the controller never discards
  audio silently; a stall on the air shows up as congestion and as added
  delay, not as a lost packet.
- Congestion on the audio link follows Wi-Fi activity: Bluetooth and Wi-Fi
  share one radio, and a Wi-Fi scan takes it away from the audio link for
  long enough that packets back up in L2CAP. The send-side counters (queue
  full, drops, underruns) stay at zero through this; what the listener may
  hear is the speaker's buffer running short while delivery stalls. Periodic
  scans must therefore be avoided while streaming, and bt_source tells the
  coexistence scheduler when A2DP is streaming
  (`ESP_COEX_BT_ST_A2DP_STREAMING`). An active Wi-Fi link (the Sendspin
  stream itself, and much more while a server fills the player's buffer)
  still takes enough air time from the audio link for congestion to build
  until the stack's queue overflows and packets are lost; aptX's fixed bit
  rate leaves the link little reserve. The coexistence preference
  (deprecated `esp_coex_preference_set()`) does not remove this in either
  direction; it stays balanced and is only a console diagnostic
  (`bt coex`). The less air time Wi-Fi needs for the same stream, the less
  the audio link loses: a strong Wi-Fi signal (high rate, few retries)
  matters, which is why the station connects to the strongest access point
  of its network.
- A speaker that loses the link (our restart, or radio loss) pages us to
  reconnect. If we page it at the same moment, the two connection attempts
  collide: the stack ends up with two ACL links to the same device, one of
  them half open, and every further connection attempt is refused because a
  connection "already exists" until that link times out, which keeps the
  speaker silent for tens of seconds. bt_source therefore waits a few
  seconds after start-up before paging a known speaker, and does not page
  while a link from the speaker itself is coming up.
- Wi-Fi scanning in the proof of concept is off by default: a scan takes
  the shared radio away from the audio link for long enough to be heard.

## Logging

- The console is a UART at 115200 baud and ESP-IDF's log output makes the
  logging task wait until its line is transmitted. Lines logged by the
  Bluetooth stack's tasks, the stream task or the network tasks then hold
  up the audio link and the delivery of audio. The bridge formats log lines
  into a ring buffer in PSRAM and a low-priority task writes
  them out; when the ring is full lines are dropped and counted, never
  waited for. Console replies are written directly.

## Sampling rate and sample width

- One rate for the whole chain, set by `rate` (44100 or 48000): Sendspin
  is offered only that rate, the pipe runs at it, and the Bluetooth
  endpoints offer only it. Nothing on the device resamples, so a
  configuration at another rate would play at the wrong speed. The cost is
  that a speaker without the configured rate for a codec cannot fall back
  to the other rate for that codec; the codec preference falls through to
  the next codec instead.
- Defaults: 48 kHz / 24-bit. 48 kHz is the rate most streaming sources and
  the server's own processing use, and AOSP pairs aptX HD with it.
- 24 bits travel end to end only where the codec carries them: the pipe
  holds 24-bit samples in `int32_t`, and aptX HD encodes them unchanged
  (`aptx24_encode`, bit-exact against the stock encoder). SBC and classic
  aptX are 16-bit codecs; for them the stream task rounds to 16 bits
  (round to nearest, saturated at the top, no dither: the error is below
  half a 16-bit step, and the codecs' own quantisation noise is far above
  it).
- When the codec cannot use 24 bits (the codec preference excludes aptX HD,
  or the speaker negotiated another codec), the application switches the
  pipe to 16 bits, and Sendspin is asked for 16 bits: decoding and Wi-Fi
  carry no bits the codec would drop.
- The Sendspin format list is in preference order, the server takes the
  first entry it can produce: FLAC, then PCM, at the configured width; with
  24 bits the 16-bit entries follow as a fallback for a server that cannot
  produce 24 bits (the pipe widens them). The format the server announces
  is logged at each stream start and shown in the SS statistics line
  (`offer=` what is advertised, `got=` what the server chose).
- Gain and mute at 24 bits work on the 24-bit value with a 64-bit product,
  rounded to nearest; below unity the result never exceeds the input, so
  there is no clipping, and nothing is dithered. At unity the samples pass
  bit-exact.
- A change of format (rate, width, or a codec change that changes the
  width) builds a new pipe and hands it to both ends. The Sendspin client
  is restarted, because the formats are part of its hello message: the
  running stream ends, the server reconnects within seconds, and playback
  may have to be started again from the server. A new rate also needs new
  Bluetooth endpoints, which the stack only takes without a link, so the
  speaker link is dropped and reconnected: a few seconds of silence. A
  width change alone only restarts the Bluetooth stream task.
- Packet plans at 48 kHz: aptX HD keeps its 660-octet packet (440 frames,
  about 9.17 ms), which fits one 2-DH5 baseband packet with the RTP
  header. Classic aptX sends one 672-octet packet every 14 ms (as AOSP
  does at 48 kHz); without an RTP header it fits one 2-DH5 packet as well.
  SBC keeps its frames per packet; each frame is shorter in time.

## PCM pipe

- The pipe's lock only guards index and counter updates; both ring copies
  happen outside it, and on FreeRTOS it is a spinlock. With a mutex held
  around the reader's copy, the stream task could wait for a lower-priority
  writer or statistics reader that a busy core had preempted while holding
  it, and miss its packet deadline.
