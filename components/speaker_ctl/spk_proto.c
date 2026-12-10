/*
 * spk_proto: see include/spk_proto.h and docs/SPEAKER_PROTOCOL.md.
 */

#include "spk_proto.h"

#include <string.h>

static const uint8_t k_start_host[5] = { 0x08, 0xEE, 0x00, 0x00, 0x00 };
static const uint8_t k_start_device[5] = { 0x09, 0xFF, 0x00, 0x00, 0x01 };

static uint8_t sum8(const uint8_t *p, size_t n)
{
    uint8_t s = 0;
    for (size_t i = 0; i < n; i++) {
        s = (uint8_t)(s + p[i]);
    }
    return s;
}

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

bool spk_is_read_request(uint16_t cmd)
{
    /* Only the two requests the reference sends to read this model's state
     * when it connects. Everything else is either a setting (writes) or has
     * an unknown effect on this model; neither may be sent. */
    return cmd == SPK_CMD_DEVICE_INFO || cmd == SPK_CMD_EXTENDED_INFO;
}

size_t spk_build_read_request(uint16_t cmd, spk_csum_t csum, uint8_t *out, size_t cap)
{
    if (!spk_is_read_request(cmd) || out == NULL) {
        return 0;
    }
    size_t n = SPK_HDR_LEN + (csum == SPK_CSUM_SUM8 ? 1u : 0u);
    if (cap < n) {
        return 0;
    }
    memcpy(out, k_start_host, sizeof(k_start_host));
    out[5] = (uint8_t)(cmd & 0xFF);
    out[6] = (uint8_t)(cmd >> 8);
    out[7] = (uint8_t)(n & 0xFF);
    out[8] = (uint8_t)(n >> 8);
    if (csum == SPK_CSUM_SUM8) {
        out[9] = sum8(out, SPK_HDR_LEN);
    }
    return n;
}

spk_parse_t spk_parse_frame(const uint8_t *buf, size_t len, spk_csum_t csum,
                            spk_frame_t *f, size_t *consumed)
{
    *consumed = 0;
    size_t check = len < sizeof(k_start_device) ? len : sizeof(k_start_device);
    if (memcmp(buf, k_start_device, check) != 0) {
        *consumed = 1;
        return SPK_PARSE_BAD_SYNC;
    }
    if (len < SPK_HDR_LEN) {
        return SPK_PARSE_NEED_MORE;
    }
    size_t flen = get_le16(&buf[7]);
    size_t min = SPK_HDR_LEN + (csum == SPK_CSUM_SUM8 ? 1u : 0u);
    if (flen < min || flen > SPK_FRAME_MAX) {
        *consumed = 1;
        return SPK_PARSE_BAD_LENGTH;
    }
    if (len < flen) {
        return SPK_PARSE_NEED_MORE;
    }
    f->cmd = get_le16(&buf[5]);
    f->frame_len = flen;
    f->payload = &buf[SPK_HDR_LEN];
    f->payload_len = flen - min;
    f->trailer_is_sum = flen > SPK_HDR_LEN && buf[flen - 1] == sum8(buf, flen - 1);
    *consumed = flen;
    if (csum == SPK_CSUM_SUM8 && !f->trailer_is_sum) {
        return SPK_PARSE_BAD_CSUM;
    }
    return SPK_PARSE_OK;
}

void spk_rx_reset(spk_rx_t *rx)
{
    rx->len = 0;
    rx->skipped = 0;
    rx->overflow = 0;
}

void spk_rx_push(spk_rx_t *rx, const uint8_t *data, size_t len)
{
    size_t room = sizeof(rx->buf) - rx->len;
    if (len > room) {
        rx->overflow += (uint32_t)(len - room);
        len = room;
    }
    memcpy(&rx->buf[rx->len], data, len);
    rx->len += len;
}

static void rx_drop(spk_rx_t *rx, size_t n)
{
    memmove(rx->buf, &rx->buf[n], rx->len - n);
    rx->len -= n;
}

spk_parse_t spk_rx_next(spk_rx_t *rx, spk_csum_t csum, spk_frame_t *f, uint8_t *out, size_t cap)
{
    while (rx->len > 0) {
        size_t consumed;
        spk_frame_t tmp;
        spk_parse_t r = spk_parse_frame(rx->buf, rx->len, csum, &tmp, &consumed);
        if (r == SPK_PARSE_NEED_MORE) {
            /* A full buffer that still holds no complete frame cannot make
             * progress: drop one octet and look for the next marker. */
            if (rx->len < sizeof(rx->buf)) {
                return SPK_PARSE_NEED_MORE;
            }
            r = SPK_PARSE_BAD_LENGTH;
            consumed = 1;
        }
        if (r == SPK_PARSE_BAD_SYNC || r == SPK_PARSE_BAD_LENGTH) {
            rx->skipped += (uint32_t)consumed;
            rx_drop(rx, consumed);
            continue;
        }
        if (consumed > cap) {
            /* Caller's buffer too small for a frame within SPK_FRAME_MAX:
             * a programming error; drop the frame rather than overrun. */
            rx->skipped += (uint32_t)consumed;
            rx_drop(rx, consumed);
            continue;
        }
        memcpy(out, rx->buf, consumed);
        rx_drop(rx, consumed);
        size_t again;
        return spk_parse_frame(out, consumed, csum, f, &again);
    }
    return SPK_PARSE_NEED_MORE;
}

static void copy_text(char *dst, size_t dst_size, const uint8_t *src, size_t n)
{
    size_t i = 0;
    /* A NUL octet (padding) ends the text; other non-printable octets are
     * shown as '?' so a layout difference is visible instead of garbling
     * the console. */
    for (; i < n && i + 1 < dst_size && src[i] != 0; i++) {
        uint8_t c = src[i];
        dst[i] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    dst[i] = '\0';
}

bool spk_decode_device_info(const uint8_t *payload, size_t len, spk_device_info_t *out)
{
    if (payload == NULL || len < SPK_DEVINFO_MIN_LEN) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->unknown0 = payload[0];
    out->battery_raw = payload[1];
    out->volume_raw = payload[2];
    out->unknown3 = payload[3];
    out->unknown4 = payload[4];
    copy_text(out->firmware, sizeof(out->firmware), &payload[5], 5);
    copy_text(out->serial, sizeof(out->serial), &payload[10], 16);
    out->eq_preset = payload[26];
    memcpy(out->eq_band_raw, &payload[27], SPK_EQ_BANDS);
    out->extra_len = len - SPK_DEVINFO_MIN_LEN;
    return true;
}

const char *spk_eq_preset_name(uint8_t preset)
{
    switch (preset) {
    case 0: return "bass-off";
    case 1: return "voice";
    case 2: return "heavy";
    case 3: return "classic";
    case 4: return "original";
    case 0xFF: return "custom";
    default: return NULL;
    }
}

unsigned spk_eq_band_hz(unsigned i)
{
    static const unsigned hz[SPK_EQ_BANDS] = { 80, 150, 300, 500, 700, 1000, 5000, 8000, 12000 };
    return i < SPK_EQ_BANDS ? hz[i] : 0;
}

bool spk_eq_band_db(uint8_t raw, int *db)
{
    if (raw > 12) {
        return false;
    }
    *db = (int)raw - 6;
    return true;
}

size_t spk_hex(const uint8_t *data, size_t len, char *out, size_t cap)
{
    static const char digits[] = "0123456789abcdef";
    size_t pos = 0;
    size_t i = 0;
    if (cap == 0) {
        return 0;
    }
    for (; i < len; i++) {
        size_t need = (i == 0 ? 2u : 3u);
        if (pos + need + 1 > cap) {
            break;
        }
        if (i > 0) {
            out[pos++] = ' ';
        }
        out[pos++] = digits[data[i] >> 4];
        out[pos++] = digits[data[i] & 0x0F];
    }
    out[pos] = '\0';
    return i;
}
