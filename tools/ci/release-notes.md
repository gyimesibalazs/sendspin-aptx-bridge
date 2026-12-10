Firmware for an ESP32 with PSRAM (WROVER class, chip revision 3 or later).
Boards without PSRAM are not supported.

**First install:** write `aptx-bridge-@VERSION@-full.bin` at offset `0x0`
(esptool or a web flasher):

    esptool --chip esp32 write-flash 0x0 aptx-bridge-@VERSION@-full.bin

The full image also overwrites the settings area (NVS): Wi-Fi credentials,
the speaker bond and the Music Assistant pairing are erased.

**Update:** write only the app at `0x10000`; settings and pairings are kept:

    esptool --chip esp32 write-flash 0x10000 aptx-bridge-@VERSION@-app.bin

The three separate images with their offsets
(`esptool write-flash @aptx-bridge-@VERSION@-flash_args.txt`, run in the
folder holding the files) keep the settings as well. Use them instead of
the app alone when the bootloader or the partition table changed.

`aptx-bridge-@VERSION@.elf` holds the symbols for decoding a crash
backtrace. `SHA256SUMS` lists the checksums.
