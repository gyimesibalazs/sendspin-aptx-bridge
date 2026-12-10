# Speaker control protocol (Soundcore Motion+)

The Soundcore Motion+ (model A3116) has a vendor control channel next to its
audio link. The vendor's phone app uses it to read and change the EQ, volume,
auto power-off, voice prompts and similar settings. This file describes what
is known about that channel, in our own words. Source of the format: the
Soundcore support in Gadgetbridge (Codeberg, Freeyourgadget/Gadgetbridge:
the Motion+ coordinator and protocol classes and the shared Soundcore
protocol classes). Gadgetbridge is GPL. Our implementation
(`components/speaker_ctl`) was written separately from this description and
contains no code from it.

The firmware uses the channel **read-only**, in the optional build variant
described at the end.

## Transport

- RFCOMM over the same ACL link as A2DP, opened by the host (the speaker is
  the server). The existing bond is used; no new pairing takes place.
- The server channel is found through SDP. It is the record whose service
  class is the vendor's 128-bit UUID
  `0cf12d31-fac3-4553-bd80-d6832e7b3116`. In that UUID the last field is the
  model number (A3116) with bit 16 set, so other Soundcore models use other
  UUIDs. The record is a standard Serial Port-style record with an RFCOMM
  protocol descriptor. On the speaker we tested, its service name is the
  name of the vendor's chip-level control service ("GAIA"), not a Soundcore
  name.
- The RFCOMM channel number is **not fixed**: the speaker moves the service
  between channels from one opening to the next. An attempt on a channel
  remembered from an earlier opening can be refused. So the firmware looks
  the channel up through SDP every time it opens the link (a fraction of a
  second).
- With Bluedroid's SDP client (`esp_sdp_search_record`), the 128-bit UUID
  has to be given in network (big-endian) octet order.
- The speaker answers right away after the channel opens. It needs no
  handshake or "hello" packet first, and none is sent. (Gadgetbridge sends a
  session-start command to some other Soundcore models but turns it off for
  the Motion+. That command uses a code from the setting range, so we never
  send it.)

## Framing

All multi-octet numbers are little-endian.

| Offset | Size | Field |
|--------|------|-------|
| 0      | 5    | start marker: `08 EE 00 00 00` host to speaker, `09 FF 00 00 01` speaker to host (the last octet is the direction) |
| 5      | 2    | command code |
| 7      | 2    | length of the whole frame in octets, header included |
| 9      | n    | payload |

On the Motion+ there is **no checksum**: the length is 9 + n. Other
Soundcore devices add one more octet at the end, the 8-bit sum of all
octets before it, and that octet counts in the length. The parser can work
either way. It also reports whether the last octet happens to equal that
sum, so a unit that uses the other variant shows up in the log.
`spk info sum` sends and expects the checksummed variant.

RFCOMM may split frames or join them at any octet. The receiver collects
the stream and cuts frames out by start marker and length.

## Read requests (the only ones the firmware sends)

A read request is a header with no payload:

| Command | Request frame | Reply |
|---------|---------------|-------|
| `0x0101` device information | `08 EE 00 00 00 01 01 09 00` | layout below |
| `0x0105` extended information | `08 EE 00 00 00 05 01 09 00` | layout not documented for this model |

These are the two requests Gadgetbridge sends to the Motion+ when it
connects. The code (`spk_is_read_request()`) accepts only these two
commands, and the frame builder cannot carry a payload, so the firmware has
no way to send a setting.

### Device information reply (`0x0101`)

Payload layout for the Motion+, 36 octets:

| Offset | Size | Meaning |
|--------|------|---------|
| 0      | 1    | unknown (seen as 0 and 1; possibly a charging or power flag; not confirmed) |
| 1      | 1    | battery level in steps of 20 % (0..5) |
| 2      | 1    | volume step (0..16), per Gadgetbridge; follows the speaker volume |
| 3      | 1    | unknown; seen as 0 with the link idle and 1 while audio streamed (possibly "playing") |
| 4      | 1    | unknown |
| 5      | 5    | firmware version, ASCII (`NN.NN`) |
| 10     | 16   | serial number, ASCII |
| 26     | 1    | EQ preset: 0..4 built-in (Gadgetbridge names them bass off, voice, heavy, classic, original), `0xFF` custom |
| 27     | 9    | custom EQ curve: one octet per band, 0..12 meaning -6..+6 dB (6 = flat); bands at 80, 150, 300, 500, 700, 1000, 5000, 8000 and 12000 Hz |

The custom curve is reported even when a built-in preset is active (it is
the stored custom setting). Octets after offset 35 are not documented. The
decoder keeps them and prints them, so that a different hardware revision,
or a firmware that adds fields, is visible.

What a Motion+ actually returned: a 45-octet frame (36-octet payload)
exactly in this layout. The firmware field and the serial number were
printable ASCII, the preset was "custom", and all nine band values were
inside 0..12.

### Extended information reply (`0x0105`)

Gadgetbridge sends this request but does not decode the reply for the
Motion+. The speaker answers with a 32-octet payload. It looks like sixteen
little-endian 16-bit values, most of them small. Their meaning is unknown,
so it is printed raw. The last value changed together with the volume
octet of the device information; the others stayed the same across volume
and playback changes. Auto power-off, voice prompts and BassUp are not
present at any known position in either reply. They may be somewhere in
the unknown octets of the two replies, but that is not confirmed.

### Notifications

The speaker may send frames on its own, for example a battery change
(`0x0301`, one octet) or an EQ change (`0x0102`, one octet: the preset).
While the channel was open, the Motion+ also sent an unrequested `0x0201`
frame with a one-octet payload. Its meaning is unknown; its value matched
the battery octet of a later device-information reply, so it may be a
battery report.
The firmware logs every received frame and keeps the last few for
`spk raw`; it does not act on them.

## Commands that change the speaker (NOT used)

Listed only so they are recognisable in a capture. The firmware never sends
them:

| Command | Effect |
|---------|--------|
| `0x8101` | set volume (one octet, 0..16) |
| `0x8102` | select EQ preset (one octet; `0xFF` = custom) |
| `0x8302` | set custom EQ curve (nine octets, 0..12 per band) |
| `0x8601` | set auto power-off |
| `0x9001` | voice prompts on/off |
| `0x8901` | power off |
| `0x8105` | session start (sent to other models, not to the Motion+) |
| `0x8xxx` / `0x9xxx` in general | settings on Soundcore devices; pairing, connection and reset commands are in the same range |

The high octet does not reliably tell reads from writes across Soundcore
models (some models read with codes in that range). Only the two codes
above are known to be reads on the Motion+.

## Firmware support

`components/speaker_ctl`, enabled by `CONFIG_SPEAKER_CTL` (off by default,
so the normal bridge image is unchanged). Build the variant with the
configuration overlay:

```sh
idf.py -B build-spk-wrover -DOVERLAY=spk build    # tools/sdkconfig.overlay.spk
tools/flash.sh build-spk-wrover
```

The overlay turns on the stack's Serial Port Profile and SDP client
(`CONFIG_BT_SPP_ENABLED`, `CONFIG_BT_SDP_COMMON_ENABLED`). They cost about
75 KB of flash and about 1 KB of static RAM, and more heap while the channel
is open.

Console:

- `spk info [ch N] [sum]` opens the channel if it is closed (SDP lookup of
  the UUID above, or channel N), sends the two read requests, and prints the
  decoded fields, the raw frames and one `OK`/`ERR` line. It needs the A2DP
  link to be up.
- `spk raw` prints the last received frames.
- `spk close` closes the channel. Otherwise it is closed after
  `CONFIG_SPEAKER_CTL_IDLE_S` seconds (default 30) without a query, so that
  an RFCOMM channel does not stay open on the audio link.

When the control service is not found, the command lists the speaker's
Serial Port records with their channels; `spk info ch N` then tries one
directly.

## Writing settings later (not implemented)

A write-capable version (EQ from MQTT or a web page) would need:

- The set commands above, with the payloads Gadgetbridge documents. Before
  each one is exposed, check it against a capture from the vendor app on a
  phone. Android's "Bluetooth HCI snoop log", taken while changing one
  setting at a time in the Soundcore app, shows the exact frames and any
  acknowledgement the speaker sends.
- The effect of each write confirmed with a read-back (`0x0101`) and by
  listening. Writes probably trigger the speaker's EQ-change notification.
- A decision on how the channel is kept open: on demand, as now, is enough
  for occasional changes.
- A way to keep a setting from being sent while the speaker is in a state
  where it might do something unexpected (firmware update mode, low
  battery).
