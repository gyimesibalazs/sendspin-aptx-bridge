# Host tests

Tests for firmware components that run on the development machine with the
system C compiler and CMake. ESP-IDF is not needed. The configure step
clones the pinned libfreeaptx upstream commit (for the reference encoder),
so it needs network access and `git`.

```sh
cmake -S test/host -B build-host -G "Unix Makefiles"
cmake --build build-host -j
ctest --test-dir build-host --output-on-failure
```

Run from the repository root. Useful variants:

- `ctest --test-dir build-host -L bench -V` prints the encoder benchmark
  (multiple of real time on this host; informative only, never fails).
- `ctest --test-dir build-host -LE bench` skips the benchmark.
- Offline: add
  `-DFETCHCONTENT_SOURCE_DIR_LIBFREEAPTX_UPSTREAM=/path/to/libfreeaptx`
  (a checkout of the commit pinned in `freeaptx/CMakeLists.txt`) to the
  first command.

## Layout

- `CMakeLists.txt`: common settings, host libraries built from
  `components/` (e.g. `freeaptx_host` with the fast encoder,
  `freeaptx_host_upstream` with the unmodified library), and one `add_subdirectory()` per
  test group.
- `cmake/`: helper scripts usable by any group (`run_stdio.cmake` runs a
  program with stdin/stdout redirected to files, `check_symbols.cmake`
  checks a linked binary for present/absent symbols).
- `freeaptx/`: tests for `components/freeaptx`:
  - `freeaptx.vendored_matches_upstream.*`: vendored files are identical to
    the pinned upstream commit.
  - `freeaptx.gen_audio`: writes a deterministic test signal (sine sweep,
    noise, silence, full-scale edges, tones) as s16le and as zero-padded
    s24le.
  - `freeaptx.gen_adversarial`: writes seeded adversarial input (full-scale
    squares, +32767/-32768 alternation, full-scale white noise, long
    silence then an impulse, DC offsets, sweeps, abrupt switches, LSB
    patterns) as s16le, as zero-padded s24le and as s24le that uses the
    full 24-bit range.
  - `freeaptx.reference_encode*.*`: stock upstream `freeaptxenc` encodes the
    s24le files (aptX and aptX HD).
  - `freeaptx.aptx16_matches_stock.*`: `aptx16_encode()` with the fast
    encoder on the s16le file, in irregular chunks and with some short
    output buffers, must give the same bytes;
    `freeaptx.aptx16_upstream_matches_stock.*`: the same with the
    unmodified library.
  - `freeaptx.fast_matches_stock_adversarial.*`: the fast encoder on the
    adversarial s16le file; `freeaptx.fast_matches_stock_24bit.*`: through
    the 24-bit `aptx_encode()` API on the full-range s24le file.
  - `freeaptx.fast_matches_upstream_stream.*`: the fast encoder and the
    unmodified library (linked into one program under renamed symbols) on
    several minutes of generated audio each, fed in random chunks that mix
    the 16- and 24-bit entry points, with short output buffers, partial
    flushes and resets.
  - `freeaptx.fast_stages_match_upstream`: each rewritten stage (QMF
    convolution, binary search, quantiser, inverse quantiser and predictor,
    rounding helpers) against the original static functions, on random and
    extreme states including rounding ties and the predictor-sum wrap.
  - `freeaptx.decoder_dropped_by_gc_sections`: an encoder-only binary linked
    against the unmodified library with `--gc-sections` contains no decoder
    functions; `freeaptx.fast_has_no_decoder`: the fast build has none.
  - `freeaptx.bench`, `freeaptx.bench_upstream` (label `bench`): encode
    speed of either encoder on this host.
- `codec/`: tests for `components/codec`, built against `codec_host` (the
  codec sources with the ESP-IDF headers replaced by the test shim in
  `codec/shim/`, and the SBC library binding replaced by
  `codec/sbc_lib_stub.c`, because `esp_audio_codec` ships only target
  binaries). `codec_host` is built with aptX HD (Kconfig `CODEC_APTX_HD=y`),
  `codec_host_nohd` without it:
  - `codec.vendor_ops`: aptX and aptX HD `select_cfg` / `cfg_in_caps` /
    `no_rtp_hdr` against tables of peer capabilities (rates, channel modes,
    value lengths, reserved octets, both vendor codecs side by side),
    back-end lookup, `open()`, and the aptX HD encoder's output, `reset()`
    and whole-codeword bookkeeping against `aptx16`; the 48 kHz
    capabilities and configuration choice, `encode_s24` against
    `aptx24_encode`, and the 24 -> 16 bit reduction for SBC and classic
    aptX (rounded, top saturated).
    `codec.vendor_ops_nohd`: the same without aptX HD, which must then be
    refused like any unknown vendor codec.
  - `codec.packet_plan`: aptX, aptX HD and SBC packet plans for several
    payload limits, at 44.1 and 48 kHz; ten simulated minutes each, the
    deadline sum must match the plan's rate exactly after every packet.
    At 48 kHz: classic aptX one 672-octet packet every 14 ms, aptX HD 440
    frames every 9166/9167 us, SBC at the new frame duration. `codec.packet_plan_nohd`:
    aptX and SBC in the build without aptX HD.
  - `codec.sbc`: SBC capability, configuration parsing, bitpool choice,
    frame length formula, `encode()` bookkeeping.
  - `codec.aptx_matches_stock`, `codec.aptx_hd_matches_stock`: the test
    signal through an `audio_pipe` at unity gain and the aptX (aptX HD)
    back end, packet by packet as planned, gives the stock `freeaptxenc`
    bitstream, and the RTP timestamp advanced by `frames_consumed` counts
    the PCM frames sent (uses the `freeaptx` group's files).
- `audio_pipe/`: tests for `components/audio_pipe` with its POSIX platform
  layer: `audio_pipe.wrap`, `.partial`, `.blocking`, `.flush`, `.underrun`,
  `.stress` and `.stress_flush` (writer and reader threads, sequence and
  accounting checks), `.gain` (ramps, mute), `.unity` (bit transparency),
  `.fmt24` (24-bit pipe: conversions from 16-bit and packed 24-bit input,
  bit transparency through wraps, 24 -> 16 rounding) and `.gain24`
  (24-bit ramps, no overflow at full scale, sub-16-bit resolution kept).

- `config/`: tests for `components/config`, built against `config_host`
  (the value parser and the settings store, with NVS, the lock and the MAC
  replaced by the in-memory `config/fake_port.c` and `esp_err.h` by
  `config/shim/`; the console and Wi-Fi parts are target-only):
  - `config.bdaddr`, `.codec`, `.transport_values`, `.uint`,
    `.wifi_values`, `.names`, `.hostname`, `.quote`: parsing, validation and
    formatting of setting values (Bluetooth addresses, codec and transport
    names, on/off values, ranges, SSID and password rules, default name from
    the MAC, host name derived from the player name, quoting for console
    output).
  - `config.defaults`, `.persist`, `.invalid_stored`, `.set_by_key`,
    `.secrets`, `.notify`, `.unchanged_no_write`, `.write_failure`,
    `.open_failure`, `.speaker`, `.factory_reset`, `.sendspin_settings`,
    `.bt_link_settings`, `.audio_format`: the settings store (defaults,
    values surviving a simulated reboot, bad stored data falling back to
    defaults, the console's text interface, the password never appearing in
    formatted output, change listeners, no flash write for an unchanged
    value, storage errors leaving the cache unchanged, the Sendspin and
    Bluetooth link options, sampling rate and sample width).
- `speaker_ctl/`: tests for the protocol part of `components/speaker_ctl`
  (`spk_proto.c`, built as `speaker_ctl_host`; the RFCOMM transport is
  target-only), with frames built from `docs/SPEAKER_PROTOCOL.md`:
  `speaker_ctl.build_requests`, `.refuses_writes` (setting commands can
  never be built), `.parse_device_info`, `.short_payload`, `.checksum`
  (both frame variants, wrong sums), `.truncated`, `.bad_header`,
  `.unknown_frame`, `.rx_split_and_joined` (stream reassembly with
  garbage), `.rx_bad_csum_and_overflow`, `.eq_helpers`, `.hex`.

To add a group (for example a ring buffer or codec interface test), create a
subdirectory with its own `CMakeLists.txt`, add it with `add_subdirectory()`
in the top-level file, prefix its test names with the group name, and add a
host library for any new component in the top-level file so other groups
can link it.
