/*
 * spk_proto: frames of the Soundcore Motion+ control protocol, without any
 * transport. Builds the read requests, cuts frames out of a received byte
 * stream and decodes the device-information reply. Pure C, no ESP-IDF
 * headers: the host tests (test/host/speaker_ctl) build it as it is.
 *
 * Frame layout (see docs/SPEAKER_PROTOCOL.md):
 *
 *   offset 0..4  start marker: 08 EE 00 00 00 towards the speaker,
 *                09 FF 00 00 01 from the speaker
 *   offset 5..6  command, little-endian
 *   offset 7..8  length of the whole frame in octets, little-endian
 *   offset 9..   payload
 *   last octet   only in the checksummed variant: 8-bit sum of every
 *                octet before it (counted in the length)
 *
 * Read-only by construction: the builder only produces payload-less
 * requests and only for the commands spk_is_read_request() accepts. There
 * is no function here that can put a setting into a frame.
 */

#ifndef SPK_PROTO_H
#define SPK_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SPK_HDR_LEN    9u
#define SPK_FRAME_MAX  512u   /* longest frame accepted from the speaker */

/* Read requests. */
#define SPK_CMD_DEVICE_INFO    0x0101u  /* battery, firmware, serial, EQ preset and bands */
#define SPK_CMD_EXTENDED_INFO  0x0105u  /* layout not documented for this model */

#define SPK_EQ_BANDS 9u

typedef enum {
    SPK_CSUM_NONE = 0,   /* no trailing checksum (the Motion+ layout) */
    SPK_CSUM_SUM8,       /* trailing 8-bit sum (other Soundcore models) */
} spk_csum_t;

/* True for the commands this code is allowed to send. */
bool spk_is_read_request(uint16_t cmd);

/*
 * Writes a payload-less request for cmd into out. Returns the frame length,
 * or 0 if cmd is not a read request or cap is too small.
 */
size_t spk_build_read_request(uint16_t cmd, spk_csum_t csum, uint8_t *out, size_t cap);

typedef enum {
    SPK_PARSE_OK = 0,      /* a complete frame */
    SPK_PARSE_NEED_MORE,   /* a valid beginning, the rest has not arrived */
    SPK_PARSE_BAD_SYNC,    /* the data does not start with the start marker */
    SPK_PARSE_BAD_LENGTH,  /* the length field is shorter than a header or too long */
    SPK_PARSE_BAD_CSUM,    /* checksummed variant: complete, but the sum is wrong */
} spk_parse_t;

typedef struct {
    uint16_t cmd;
    const uint8_t *payload;   /* points into the parsed buffer */
    size_t payload_len;
    size_t frame_len;         /* the length field: whole frame */
    bool trailer_is_sum;      /* last octet equals the sum of the octets before it */
} spk_frame_t;

/*
 * Parses the frame at the start of buf (len octets) as sent by the speaker.
 * *consumed is how many octets to drop before the next attempt: the frame
 * length after OK and BAD_CSUM, 1 after BAD_SYNC and BAD_LENGTH (search for
 * the next start marker from the following octet), 0 after NEED_MORE.
 * f is filled after OK and BAD_CSUM.
 */
spk_parse_t spk_parse_frame(const uint8_t *buf, size_t len, spk_csum_t csum,
                            spk_frame_t *f, size_t *consumed);

/*
 * Reassembly of the byte stream: RFCOMM delivers frames split or joined at
 * any octet. Push what arrives, then take frames out until NEED_MORE.
 */
#define SPK_RX_BUF 1024u

typedef struct {
    uint8_t buf[SPK_RX_BUF];
    size_t len;
    uint32_t skipped;    /* octets dropped while looking for a start marker */
    uint32_t overflow;   /* octets dropped because the buffer was full */
} spk_rx_t;

void spk_rx_reset(spk_rx_t *rx);
void spk_rx_push(spk_rx_t *rx, const uint8_t *data, size_t len);

/*
 * Takes the next frame out of rx and copies it into out (cap octets, at
 * least SPK_FRAME_MAX); f->payload then points into out. Returns OK or
 * BAD_CSUM when a frame was taken, NEED_MORE when no complete frame is
 * left. Octets that cannot start a frame are dropped and counted.
 */
spk_parse_t spk_rx_next(spk_rx_t *rx, spk_csum_t csum, spk_frame_t *f, uint8_t *out, size_t cap);

/*
 * Device information (reply to SPK_CMD_DEVICE_INFO), Motion+ layout.
 * Octets whose meaning is not known are kept raw so they can be compared
 * between speakers and hardware revisions.
 */
#define SPK_DEVINFO_MIN_LEN 36u

typedef struct {
    uint8_t unknown0;          /* payload[0] */
    uint8_t battery_raw;       /* payload[1]: level in steps of 20 % (0..5) */
    uint8_t volume_raw;        /* payload[2]: speaker volume step (0..16), per the reference */
    uint8_t unknown3;          /* payload[3] */
    uint8_t unknown4;          /* payload[4] */
    char firmware[6];          /* payload[5..9], ASCII, e.g. "01.23" */
    char serial[17];           /* payload[10..25], ASCII */
    uint8_t eq_preset;         /* payload[26]: see spk_eq_preset_name() */
    uint8_t eq_band_raw[SPK_EQ_BANDS]; /* payload[27..35]: custom curve, 0..12 = -6..+6 dB */
    size_t extra_len;          /* octets after the documented layout */
} spk_device_info_t;

/* Returns false if the payload is shorter than the documented layout. */
bool spk_decode_device_info(const uint8_t *payload, size_t len, spk_device_info_t *out);

/* Name of an EQ preset value, or NULL if it is not one of the known ones. */
const char *spk_eq_preset_name(uint8_t preset);

/* Centre frequency of custom EQ band i (0..8) in Hz, 0 for other i. */
unsigned spk_eq_band_hz(unsigned i);

/* Gain in dB of a raw band value; false if the value is outside 0..12. */
bool spk_eq_band_db(uint8_t raw, int *db);

/*
 * Writes data as space-separated hex pairs into out (always terminated).
 * Returns the number of input octets written; fewer than len when out was
 * too small.
 */
size_t spk_hex(const uint8_t *data, size_t len, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* SPK_PROTO_H */
