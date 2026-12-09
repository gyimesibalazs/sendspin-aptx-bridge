# freeaptx component

aptX / aptX HD encoder for the firmware: vendored libfreeaptx, a faster
encoder-only derivative of it (`fast/`, the default on the target), and a
small wrapper (`aptx16`) that feeds either of them 16-bit stereo PCM. Both
encoders produce the same bitstream.

## Upstream

| | |
|---|---|
| Project | libfreeaptx (fork of libopenaptx 0.2.0, derived from FFmpeg's aptX code) |
| URL | https://github.com/iamthehorker/libfreeaptx |
| Commit | `476e2d56b0374c643c50bc37ab5cfee3012e2144` (version 0.2.2 plus one fix) |
| Licence | LGPL-2.1-or-later, see `libfreeaptx/COPYING` |
| Vendored files | `libfreeaptx/freeaptx.c`, `libfreeaptx/freeaptx.h`, `libfreeaptx/COPYING` |
| Patches | none; the three files are byte-identical to the commit above |

The host test `freeaptx.vendored_matches_upstream.*` (see `test/host/`)
compares the vendored files with a fresh checkout of that commit. When
updating, change the commit both here and in
`test/host/freeaptx/CMakeLists.txt`.

The upstream command line tools (`freeaptxenc`, `freeaptxdec`) and the
Makefile are not vendored. The host tests build the stock `freeaptxenc` from
the upstream checkout as the reference encoder.

`aptx16.c` / `include/aptx16.h` are project code; they only use the public
libfreeaptx API.

## Fast encoder (`fast/`)

`fast/aptx_enc_fast.c` is a **modified derivative of libfreeaptx's
`freeaptx.c`** and is under the same licence (LGPL-2.1-or-later); the
original copyright notices are kept in its header. It contains the encoder
only, with the same public encoder API as `freeaptx.h` (`aptx_init`,
`aptx_reset`, `aptx_finish`, `aptx_encode`, `aptx_encode_finish`, version
constants) plus `aptx_fast_encode16()` (`fast/aptx_enc_fast.h`), which takes
16-bit samples directly so `aptx16_encode()` needs no staging copy. The
decoder functions are not part of it. The tables are copied unchanged.

Every value the encoder computes is the same as in the original; what
changes is how it is computed. On a core with 32-bit registers and no 64-bit
add (the ESP32's Xtensa LX6), the original's 64-bit multiply-accumulate
costs two multiplies plus a carry test with a branch per term. The rewrite:

- **Carry-free 64-bit sums** (QMF convolution, predictor sum, two-term
  predictor): the sum of products is split as `H * 2^24 + P`, where `H` is
  the sum of the signed multiply-high parts of `a * (b * 2^8)` and `P` is
  recovered from the sum of the multiply-low parts modulo 2^32. A range
  argument shows `P` is below 2^32, so no per-term carry is needed. The
  original's rounding shift is applied to `H` and `P` with 32-bit
  operations.
- **Rounding shift without a compare**: the original `rshift` (round half
  to even) is computed as `(v + 2^(s-1) - 1 + ((v >> s) & 1)) >> s`.
- **QMF analysis** (`qmf_convolution_pair`): both filters of a polyphase
  pair are computed together, using that the second filter's coefficients
  are the first filter's in reverse order, so one coefficient load serves
  two taps; the coefficient table holds each value and its 2^8 multiple.
  The 24-bit clip after the convolution is removed because the coefficient
  sums show it can never be active.
- **Quantiser** (`quantize_difference`, `bin_search`): the binary search
  compares with a multiply-high instead of a 64-bit product; the dither and
  interval products use exact multiply-high/low helpers.
- **Inverse quantiser and predictor** (`invert_quantization`,
  `prediction_filtering`, `process_subband`): 64-bit products whose result
  is known to fit 32 bits are narrowed to a multiply-high with pre-scaled
  operands; the predictor weight update is rewritten into an equivalent
  form that rounds the weight alone and adds the sign-dependent step
  afterwards; the history window is addressed
  with non-negative offsets and the prediction orders are compile-time
  constants so the loops unroll.
- **Structure**: all stages are inlined into one function per variant
  (aptX, aptX HD); the state is plain structs with the original's field
  layout.

Each narrowing or reformulation carries its bound argument as a comment
next to the code. The host tests (see `test/host/README.md`) compare the
fast encoder byte for byte with the stock `freeaptxenc` and in-process with
the unmodified library over several minutes of normal and adversarial audio
(full-scale squares, rail-to-rail alternation, full-scale noise, impulses
after silence, DC offsets), for aptX and aptX HD and for 16- and 24-bit
input, and test each rewritten stage against the original on random and
extreme states.

### Choosing the encoder

Kconfig, `Component config -> aptX encoder (freeaptx)`:
`FREEAPTX_ENCODER_FAST` (default) or `FREEAPTX_ENCODER_UPSTREAM`. In
`sdkconfig.defaults`:

```
CONFIG_FREEAPTX_ENCODER_UPSTREAM=y
```

A CMake cache variable overrides Kconfig: `idf.py -DFREEAPTX_ENCODER=upstream
build` (or `=fast`). With the upstream choice the component is exactly the
vendored library plus the staging wrapper, as before the fast encoder
existed.

## Build

`CMakeLists.txt` registers an ESP-IDF component (`idf_component_register`)
with include directories `include/` and `libfreeaptx/`. The component is
compiled with `-O3` whatever the project optimisation level is: the option
is a target option, which comes after the build-wide `-Os`/`-Og`/`-O2` on the
command line, and GCC uses the last `-O`. On the ESP32 the encoder is
compute-bound (64-bit multiply-accumulate loops), so `-O3` is cheaper than
`-O2`; adding `-funroll-loops` or moving the code to IRAM does not help.

The fast encoder file is additionally compiled with `-fno-schedule-insns`
(GCC's scheduling before register allocation hoists many filter-tap loads
of the fully inlined code and spills them to the stack) and
`-frename-registers` (lets the scheduling after register allocation move
loads and multiplies away from the instructions that use their results).
Its code is larger than the original's encoder because the stages are
inlined and unrolled, once for aptX and once for aptX HD.

### Decoder cost

The firmware only encodes. With the fast encoder there is no decoder code
at all. With the upstream library no patch is needed to keep the decoder
out of the image:

- ESP-IDF compiles every component with `-ffunction-sections -fdata-sections`
  and links with `--gc-sections`. `aptx_decode()`, `aptx_decode_sync()`,
  `aptx_decode_sync_finish()` and their static helpers
  (`aptx_qmf_tree_synthesis`/`aptx_qmf_polyphase_synthesis`,
  `aptx_decode_samples`, `aptx_unpack_codeword`, `aptxhd_unpack_codeword`,
  `aptx_reset_decode_sync`) are only reachable from the decode entry points,
  so they are dropped when nothing calls them. The host test
  `freeaptx.decoder_dropped_by_gc_sections` checks this on an
  encoder-only binary.
- The large tables are not decoder-only. The aptX encoder runs the inverse
  quantiser and the predictor itself (it must track what the decoder will
  reconstruct), so the quantisation, dither and factor tables and the QMF
  coefficients are all needed for encoding.
- The aptX HD tables (about 4.4 KB of `const` data) stay in the image even
  when only classic aptX is used, because the encoder selects the table set
  at run time from the `hd` flag in the context. They live in flash
  (`.rodata`), not in RAM. Removing them would need a source patch; it is
  not done.
- The context carries a few decoder-only fields (two `size_t` counters and a
  6-byte resync buffer); that is negligible.

### RAM

`aptx_init(hd)` does one `malloc(sizeof(struct aptx_context))`; nothing else
is allocated. The size is the same for aptX and aptX HD:

- 4404 bytes on 32-bit targets (ESP32 Xtensa, RISC-V32); computed from the
  struct layout and confirmed by compiling the source for 32-bit targets.
  Each channel is 2192 bytes: QMF delay lines 6 x 132, predictor state
  4 x 320, quantiser and inverse quantiser state 2 x 48, dither 24.
- 4416 bytes on 64-bit hosts (two `size_t` fields are wider).
- With the fast encoder the context has no decoder fields: 4388 bytes on
  32-bit targets, the per-channel state being the same as above.

On ESP-IDF, `malloc` takes this from internal DRAM. `aptx_reset()` clears
the context and must be called (or a new context made) for every new
stream. With the upstream library `aptx16_encode()` uses a
`APTX16_CHUNK_FRAMES * 6` byte stack buffer (192 bytes by default); together with the library's call chain the
encode path needs well under 1 KB of stack (check with `-fstack-usage` on
the target toolchain when sizing the encoder task).

### Hot loop of the upstream library

Per codeword (4 stereo frames) the encoder runs, for each channel, the QMF
analysis tree (4 polyphase filters of 16 taps with 64-bit accumulation),
dither generation, quantisation of 4 subbands (binary search in the
interval tables), sync parity insertion, and the inverse quantiser plus
adaptive predictor (order 24/12/6/12 per subband). Functions, from the
outside in (several are `static inline` and get folded into their callers
at `-O2`):

- `aptx16_encode` (wrapper, 16 -> 24 bit widening)
- `aptx_encode` (24-bit unpacking)
- `aptx_encode_samples`
  - `aptx_encode_channel` -> `aptx_qmf_tree_analysis` ->
    `aptx_qmf_polyphase_analysis` -> `aptx_qmf_convolution`;
    `aptx_generate_dither`; `aptx_quantize_difference` -> `aptx_bin_search`
  - `aptx_insert_sync` -> `aptx_check_parity` -> `aptx_quantized_parity`
  - `aptx_invert_quantize_and_prediction` -> `aptx_process_subband` ->
    `aptx_invert_quantization`, `aptx_prediction_filtering`
  - `aptx_pack_codeword` / `aptxhd_pack_codeword`

The tables read in that loop (`quantize_*`, `invert_quantize_*`,
`quantization_factors`, `aptx_qmf_*_coeffs`, `all_tables`) are candidates
for DRAM placement if flash cache misses turn out to matter. No IRAM or DRAM
attributes are applied now, so the upstream file stays unmodified.

## 16-bit input: aptx16

With the fast encoder, `aptx16_encode()` hands the 16-bit samples straight
to `aptx_fast_encode16()`. With the upstream library it works as follows.
libfreeaptx's API takes 24-bit signed little-endian packed PCM only:
`aptx_encode()` consumes 24 input bytes (`LLLRRR` x 4 frames) per codeword
and has no 16-bit entry point; the per-codeword function that takes 32-bit
samples is `static`. Rather than patching upstream, `aptx16_encode()`
widens 16-bit samples into a small stack buffer and calls `aptx_encode()`
on it. A 16-bit sample `s` becomes the 24-bit value `s << 8` (bytes
`00 lo hi`), which is what zero-padding 16-bit audio to s24le gives, so the
result is bit-exact with the stock `freeaptxenc` fed the padded audio (host
test `freeaptx.aptx16_matches_stock.*`, for aptX and aptX HD, with irregular
chunk sizes and short output buffers).

```c
#include "aptx16.h"

struct aptx_context *ctx = aptx_init(0);          /* 0 = aptX, 1 = aptX HD */
size_t n = aptx16_encode(ctx, pcm, frames, out, out_cap);   /* frames % 4 == 0 */
...
aptx_reset(ctx);                                  /* new stream */
aptx_finish(ctx);                                 /* free */
```

## 24-bit input: aptx24

`aptx24_encode()` takes `int32_t` samples that hold signed 24-bit values
(sign-extended, the format of the bridge's 24-bit PCM pipe), with the same
contract as `aptx16_encode()`. The fast encoder takes them as they are
(`aptx_fast_encode24()`); with the upstream library they are packed to
s24le on the stack and passed to `aptx_encode()`. Nothing is truncated:
the bitstream equals the stock `freeaptxenc` fed the same 24-bit audio
(host tests `freeaptx.aptx24*_matches_stock_*`, both encoders, aptX and
aptX HD, on true 24-bit audio; `freeaptx.fast_matches_upstream_stream.*`
also switches to this entry point in the middle of a stream). Values
outside the 24-bit range are not allowed.

Stream facts (also in `aptx16.h`):

- 1 codeword = 4 stereo frames; 4 bytes for aptX (left codeword then right,
  each 16-bit big-endian), 6 bytes for aptX HD (two 24-bit big-endian).
  Classic aptX is 1 byte per stereo frame, i.e. 44100 bytes/s at 44.1 kHz.
- Output starts with the first codeword, there is no stream header and no
  priming. Decoded audio lags the input by 90 frames (`APTX16_LATENCY_FRAMES`,
  the QMF filter delay). PipeWire reports the same 90 frames as encoder delay.
- Synchronisation is built into the bitstream: the encoder adjusts one
  subband per codeword so that, of every 8 consecutive codewords, exactly one
  has odd parity. A decoder (including the `aptx_decode_sync()` "autosync"
  mode) uses this to lock on. The caller does nothing for it, but must keep
  one context continuous for a stream: never reset between packets, send
  whole codewords only.
- `aptx16_flush()` (wrapping `aptx_encode_finish()`) emits 23 codewords of
  encoded silence to push the last 90 frames out of the filter, then resets
  the context. It is for finite streams (tests, files); a live stream does
  not need it.

## A2DP facts

Sources (fetched at the commits named in the links):

- BlueZ `profiles/audio/a2dp-codecs.h`:
  https://github.com/bluez/bluez/blob/8ac90df0cd920f04b80e8457715fad73e1d872e1/profiles/audio/a2dp-codecs.h
- PipeWire `spa/plugins/bluez5/a2dp-codec-aptx.c`, `a2dp-codec-caps.h`, `media-sink.c`:
  https://gitlab.freedesktop.org/pipewire/pipewire/-/blob/603cb961f1ea831903fbcb58eb1f36fc60cc277e/spa/plugins/bluez5/a2dp-codec-aptx.c
  https://gitlab.freedesktop.org/pipewire/pipewire/-/blob/603cb961f1ea831903fbcb58eb1f36fc60cc277e/spa/plugins/bluez5/a2dp-codec-caps.h
  https://gitlab.freedesktop.org/pipewire/pipewire/-/blob/603cb961f1ea831903fbcb58eb1f36fc60cc277e/spa/plugins/bluez5/media-sink.c
- AOSP Bluetooth module, `system/stack/include/a2dp_vendor_aptx{,_hd}_constants.h`,
  `system/stack/a2dp/a2dp_vendor_aptx{,_hd}.cc`, `a2dp_vendor_aptx{,_hd}_encoder.cc`:
  https://android.googlesource.com/platform/packages/modules/Bluetooth/+/745ee92b87ed62b5a8a1bac47d5df8cad623bf59/system/stack/

### Identifiers

| | aptX | aptX HD |
|---|---|---|
| Codec type (AVDTP) | `0xFF` (non-A2DP / vendor) | `0xFF` |
| Vendor ID | `0x0000004F` (APT Ltd.) | `0x000000D7` (Qualcomm Technologies International) |
| Codec ID | `0x0001` | `0x0024` |

(BlueZ `APTX_VENDOR_ID`/`APTX_CODEC_ID`, `APTX_HD_VENDOR_ID`/`APTX_HD_CODEC_ID`;
AOSP `A2DP_APTX_VENDOR_ID`, `A2DP_APTX_CODEC_ID_BLUETOOTH`,
`A2DP_APTX_HD_VENDOR_ID`, `A2DP_APTX_HD_CODEC_ID_BLUETOOTH`.)

### Media codec information element

As AOSP `A2DP_BuildInfoAptx()` / `A2DP_BuildInfoAptxHd()` write it, starting
with the LOSC octet of the Media Codec service capability:

| Octet | aptX | aptX HD | Meaning |
|---|---|---|---|
| 0 | `0x09` | `0x0D` | LOSC (length of what follows) |
| 1 | `0x00` | `0x00` | media type `AUDIO (0) << 4` |
| 2 | `0xFF` | `0xFF` | media codec type: non-A2DP |
| 3-6 | `4F 00 00 00` | `D7 00 00 00` | vendor ID, 32-bit **little-endian** |
| 7-8 | `01 00` | `24 00` | codec ID, 16-bit **little-endian** |
| 9 | bits `FFFFCCCC` | same | high nibble sampling frequency, low nibble channel mode |
| 10-13 | - | `00 00 00 00` | aptX HD only: reserved (AOSP `ACL_SPRINT_RESERVED0..3`, PipeWire `uint32_t rfa`) |

So the vendor-specific part (what follows the codec type) is 7 octets for
aptX and 11 for aptX HD. BlueZ and PipeWire declare it as a packed struct
`{ a2dp_vendor_codec_t info; uint8_t channel_mode:4; uint8_t frequency:4; }`
(bit-fields in little-endian order: `channel_mode` is the low nibble).

Octet 9 bit values (same for aptX and aptX HD):

| Sampling frequency | Nibble value | As octet bits | Channel mode | Value |
|---|---|---|---|---|
| 16000 Hz | `0x8` | `0x80` | mono | `0x1` |
| 32000 Hz | `0x4` | `0x40` | stereo | `0x2` |
| 44100 Hz | `0x2` | `0x20` | | |
| 48000 Hz | `0x1` | `0x10` | | |

BlueZ and PipeWire define all four rates; AOSP only defines 44.1 and 48 kHz.
PipeWire advertises all four rates and stereo only (`0xF2`), and refuses a
configuration without stereo. A configuration has exactly one bit set in each
nibble. Example, 44.1 kHz stereo: aptX value octets
`4F 00 00 00 01 00 22`; aptX HD `D7 00 00 00 24 00 22 00 00 00 00`.

### Media packets

- **aptX: no RTP header** and no media payload header. The L2CAP payload is
  only concatenated codewords. AOSP `A2DP_VendorUsesRtpHeaderAptx()` returns
  false ("no RTP header for aptX classic and no Copy Protection byte"); the
  encoder uses offset `AVDT_MEDIA_OFFSET - AVDT_MEDIA_HDR_SIZE`. PipeWire's
  `codec_start_encode()` writes no header for non-HD.
- **aptX HD: 12-byte RTP header**, then codewords (no media payload header).
  AOSP `A2DP_VendorUsesRtpHeaderAptxHd()` returns true. PipeWire fills it
  with version 2, payload type 96, sequence number incremented per packet,
  and timestamp = running count of PCM frames at the stream's sampling rate
  (`this->timestamp = this->sample_count` in `media-sink.c`). AOSP likewise
  advances the timestamp by the number of frames encoded into each packet.
- Frame sizes: a codeword is 4 bytes (aptX) or 6 bytes (aptX HD) for 4 PCM
  frames; packets carry whole codewords.
- PipeWire sizing (`codec_init()`): aptX `max_frames = mtu / 4` codewords,
  i.e. the payload is the largest multiple of 4 bytes not above the L2CAP
  write MTU; aptX HD `max_frames = (mtu - 12) / 6`. A packet is sent as soon
  as it is full (`need_flush` when `frame_count >= max_frames`); pacing comes
  from PipeWire's graph clock, not from a fixed per-codec interval.
- AOSP pacing (`aptx_update_framing_params()` and friends): fixed send
  interval with a varying packet size so the average rate is exact, sized for
  one 2-DH5 baseband packet. aptX 44.1 kHz: every 15 ms, seven packets of
  660 bytes then one of 672 (5292 bytes per 120 ms = 44100 frames/s);
  aptX 48 kHz: 672 bytes every 14 ms. With SCMS-T content protection the
  interval and sizes shrink (14 ms / 13 ms). aptX HD 44.1 kHz: every 9 ms,
  594 bytes, with 612 and 648 bytes on some packets of an 80-packet cycle;
  aptX HD 48 kHz: 648 bytes every 9 ms.
