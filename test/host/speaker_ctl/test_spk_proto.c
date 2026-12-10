/*
 * Host tests for components/speaker_ctl/spk_proto.c: request building (and
 * refusal of anything that is not a read request), frame parsing with and
 * without the trailing checksum, stream reassembly (split, joined, garbage,
 * truncated, oversized frames), the device-information decoder and the
 * helpers. Frames are built here from the layout in docs/SPEAKER_PROTOCOL.md,
 * with made-up field values. Usage: test_spk_proto <test name>.
 */

#include <stdio.h>
#include <string.h>

#include "check.h"
#include "spk_proto.h"

static uint8_t sum8(const uint8_t *p, size_t n)
{
    uint8_t s = 0;
    for (size_t i = 0; i < n; i++) {
        s = (uint8_t)(s + p[i]);
    }
    return s;
}

/* A reply frame from the speaker: header, payload, optional trailing sum. */
static size_t make_reply(uint8_t *out, uint16_t cmd, const uint8_t *payload, size_t plen, bool with_sum)
{
    size_t n = SPK_HDR_LEN + plen + (with_sum ? 1 : 0);
    out[0] = 0x09;
    out[1] = 0xFF;
    out[2] = 0x00;
    out[3] = 0x00;
    out[4] = 0x01;
    out[5] = (uint8_t)(cmd & 0xFF);
    out[6] = (uint8_t)(cmd >> 8);
    out[7] = (uint8_t)(n & 0xFF);
    out[8] = (uint8_t)(n >> 8);
    if (plen) {
        memcpy(&out[SPK_HDR_LEN], payload, plen);
    }
    if (with_sum) {
        out[n - 1] = sum8(out, n - 1);
    }
    return n;
}

/* Device-information payload in the documented layout, made-up values. */
static size_t make_devinfo(uint8_t *p, size_t extra)
{
    size_t n = 0;
    p[n++] = 0x00;            /* unknown */
    p[n++] = 0x03;            /* battery 3 of 5 */
    p[n++] = 0x0A;            /* volume step 10 */
    p[n++] = 0x01;            /* unknown */
    p[n++] = 0x02;            /* unknown */
    memcpy(&p[n], "12.34", 5);
    n += 5;
    memcpy(&p[n], "TESTSERIAL000001", 16);
    n += 16;
    p[n++] = 0xFF;            /* custom preset */
    static const uint8_t bands[SPK_EQ_BANDS] = { 0, 3, 6, 9, 12, 6, 7, 5, 6 };
    memcpy(&p[n], bands, sizeof(bands));
    n += sizeof(bands);
    for (size_t i = 0; i < extra; i++) {
        p[n++] = (uint8_t)(0xA0 + i);
    }
    return n;
}

static void test_build_requests(void)
{
    uint8_t buf[16];
    static const uint8_t devinfo[] = { 0x08, 0xEE, 0x00, 0x00, 0x00, 0x01, 0x01, 0x09, 0x00 };
    static const uint8_t extinfo[] = { 0x08, 0xEE, 0x00, 0x00, 0x00, 0x05, 0x01, 0x09, 0x00 };

    CHECK_EQ(spk_build_read_request(SPK_CMD_DEVICE_INFO, SPK_CSUM_NONE, buf, sizeof(buf)), 9);
    CHECK(memcmp(buf, devinfo, sizeof(devinfo)) == 0);
    CHECK_EQ(spk_build_read_request(SPK_CMD_EXTENDED_INFO, SPK_CSUM_NONE, buf, sizeof(buf)), 9);
    CHECK(memcmp(buf, extinfo, sizeof(extinfo)) == 0);

    /* Checksummed variant: one more octet, counted in the length. */
    CHECK_EQ(spk_build_read_request(SPK_CMD_DEVICE_INFO, SPK_CSUM_SUM8, buf, sizeof(buf)), 10);
    CHECK_EQ(buf[7], 10);
    CHECK_EQ(buf[8], 0);
    CHECK_EQ(buf[9], sum8(buf, 9));

    /* Too small an output buffer. */
    CHECK_EQ(spk_build_read_request(SPK_CMD_DEVICE_INFO, SPK_CSUM_NONE, buf, 8), 0);
    CHECK_EQ(spk_build_read_request(SPK_CMD_DEVICE_INFO, SPK_CSUM_SUM8, buf, 9), 0);
}

static void test_refuses_writes(void)
{
    /* Commands that change state on Soundcore devices (volume, EQ, custom
     * EQ, auto power-off, voice prompts, power off, pairing mode) and a few
     * arbitrary values: none may be built. */
    static const uint16_t refused[] = { 0x8101, 0x8102, 0x8302, 0x8601, 0x9001, 0x8901,
                                        0x850B, 0x8105, 0x0000, 0xFFFF, 0x0102, 0x0301 };
    uint8_t buf[16];
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        CHECK(!spk_is_read_request(refused[i]));
        CHECK_EQ(spk_build_read_request(refused[i], SPK_CSUM_NONE, buf, sizeof(buf)), 0);
        CHECK_EQ(spk_build_read_request(refused[i], SPK_CSUM_SUM8, buf, sizeof(buf)), 0);
    }
    CHECK(spk_is_read_request(SPK_CMD_DEVICE_INFO));
    CHECK(spk_is_read_request(SPK_CMD_EXTENDED_INFO));
}

static void test_parse_device_info(void)
{
    uint8_t payload[64], frame[128];
    size_t plen = make_devinfo(payload, 0);
    CHECK_EQ(plen, SPK_DEVINFO_MIN_LEN);
    size_t n = make_reply(frame, SPK_CMD_DEVICE_INFO, payload, plen, false);

    spk_frame_t f;
    size_t used;
    CHECK_EQ(spk_parse_frame(frame, n, SPK_CSUM_NONE, &f, &used), SPK_PARSE_OK);
    CHECK_EQ(used, n);
    CHECK_EQ(f.cmd, SPK_CMD_DEVICE_INFO);
    CHECK_EQ(f.frame_len, n);
    CHECK_EQ(f.payload_len, plen);
    CHECK(f.payload == &frame[SPK_HDR_LEN]);

    spk_device_info_t di;
    CHECK(spk_decode_device_info(f.payload, f.payload_len, &di));
    CHECK_EQ(di.unknown0, 0x00);
    CHECK_EQ(di.battery_raw, 3);
    CHECK_EQ(di.volume_raw, 10);
    CHECK_EQ(di.unknown3, 1);
    CHECK_EQ(di.unknown4, 2);
    CHECK(strcmp(di.firmware, "12.34") == 0);
    CHECK(strcmp(di.serial, "TESTSERIAL000001") == 0);
    CHECK_EQ(di.eq_preset, 0xFF);
    CHECK_EQ(di.eq_band_raw[0], 0);
    CHECK_EQ(di.eq_band_raw[4], 12);
    CHECK_EQ(di.eq_band_raw[8], 6);
    CHECK_EQ(di.extra_len, 0);

    /* A longer payload (another hardware revision may append fields). */
    plen = make_devinfo(payload, 5);
    CHECK(spk_decode_device_info(payload, plen, &di));
    CHECK_EQ(di.extra_len, 5);

    /* Text fields: NUL padding ends the text, non-printables become '?'. */
    plen = make_devinfo(payload, 0);
    payload[10 + 4] = 0x00;
    payload[5 + 1] = 0x07;
    CHECK(spk_decode_device_info(payload, plen, &di));
    CHECK(strcmp(di.serial, "TEST") == 0);
    CHECK(strcmp(di.firmware, "1?.34") == 0);
}

static void test_short_payload(void)
{
    uint8_t payload[64];
    size_t plen = make_devinfo(payload, 0);
    spk_device_info_t di;
    CHECK(!spk_decode_device_info(payload, plen - 1, &di));
    CHECK(!spk_decode_device_info(payload, 0, &di));
    CHECK(!spk_decode_device_info(NULL, plen, &di));
}

static void test_checksum(void)
{
    uint8_t payload[] = { 0x11, 0x22, 0x33 };
    uint8_t frame[32];
    size_t n = make_reply(frame, 0x0301, payload, sizeof(payload), true);
    spk_frame_t f;
    size_t used;

    CHECK_EQ(spk_parse_frame(frame, n, SPK_CSUM_SUM8, &f, &used), SPK_PARSE_OK);
    CHECK_EQ(used, n);
    CHECK_EQ(f.payload_len, 3);
    CHECK(f.trailer_is_sum);

    /* Read as the unchecksummed layout, the sum is part of the payload but
     * still reported, so a variant shows up in the log. */
    CHECK_EQ(spk_parse_frame(frame, n, SPK_CSUM_NONE, &f, &used), SPK_PARSE_OK);
    CHECK_EQ(f.payload_len, 4);
    CHECK(f.trailer_is_sum);

    /* A wrong sum: the frame is complete and consumed, but flagged. */
    frame[n - 1] ^= 0x5A;
    CHECK_EQ(spk_parse_frame(frame, n, SPK_CSUM_SUM8, &f, &used), SPK_PARSE_BAD_CSUM);
    CHECK_EQ(used, n);
    CHECK(!f.trailer_is_sum);
    CHECK_EQ(spk_parse_frame(frame, n, SPK_CSUM_NONE, &f, &used), SPK_PARSE_OK);

    /* A header-only frame cannot carry a sum. */
    n = make_reply(frame, 0x0105, NULL, 0, false);
    CHECK_EQ(spk_parse_frame(frame, n, SPK_CSUM_NONE, &f, &used), SPK_PARSE_OK);
    CHECK_EQ(f.payload_len, 0);
    CHECK(!f.trailer_is_sum);
    CHECK_EQ(spk_parse_frame(frame, n, SPK_CSUM_SUM8, &f, &used), SPK_PARSE_BAD_LENGTH);
}

static void test_truncated(void)
{
    uint8_t payload[64], frame[128];
    size_t plen = make_devinfo(payload, 0);
    size_t n = make_reply(frame, SPK_CMD_DEVICE_INFO, payload, plen, false);
    spk_frame_t f;
    size_t used;
    for (size_t cut = 1; cut < n; cut++) {
        CHECK_EQ(spk_parse_frame(frame, cut, SPK_CSUM_NONE, &f, &used), SPK_PARSE_NEED_MORE);
        CHECK_EQ(used, 0);
    }
}

static void test_bad_header(void)
{
    uint8_t frame[32];
    spk_frame_t f;
    size_t used;

    /* Our own request (host marker) is not a reply. */
    size_t n = spk_build_read_request(SPK_CMD_DEVICE_INFO, SPK_CSUM_NONE, frame, sizeof(frame));
    CHECK_EQ(spk_parse_frame(frame, n, SPK_CSUM_NONE, &f, &used), SPK_PARSE_BAD_SYNC);
    CHECK_EQ(used, 1);

    /* Wrong direction octet. */
    n = make_reply(frame, 0x0101, NULL, 0, false);
    frame[4] = 0x00;
    CHECK_EQ(spk_parse_frame(frame, n, SPK_CSUM_NONE, &f, &used), SPK_PARSE_BAD_SYNC);

    /* Length shorter than a header, and longer than accepted. */
    n = make_reply(frame, 0x0101, NULL, 0, false);
    frame[7] = 5;
    CHECK_EQ(spk_parse_frame(frame, n, SPK_CSUM_NONE, &f, &used), SPK_PARSE_BAD_LENGTH);
    CHECK_EQ(used, 1);
    frame[7] = 0xFF;
    frame[8] = 0xFF;
    CHECK_EQ(spk_parse_frame(frame, n, SPK_CSUM_NONE, &f, &used), SPK_PARSE_BAD_LENGTH);

    /* A partial marker that is already wrong is rejected before more arrives. */
    static const uint8_t partial[] = { 0x09, 0x00 };
    CHECK_EQ(spk_parse_frame(partial, sizeof(partial), SPK_CSUM_NONE, &f, &used), SPK_PARSE_BAD_SYNC);
    static const uint8_t partial_ok[] = { 0x09, 0xFF, 0x00 };
    CHECK_EQ(spk_parse_frame(partial_ok, sizeof(partial_ok), SPK_CSUM_NONE, &f, &used), SPK_PARSE_NEED_MORE);
}

static void test_unknown_frame(void)
{
    /* A command the decoder does not know still comes out as a frame. */
    uint8_t payload[] = { 1, 2, 3, 4, 5, 6, 7 };
    uint8_t frame[32];
    size_t n = make_reply(frame, 0x0910, payload, sizeof(payload), false);
    spk_frame_t f;
    size_t used;
    CHECK_EQ(spk_parse_frame(frame, n, SPK_CSUM_NONE, &f, &used), SPK_PARSE_OK);
    CHECK_EQ(f.cmd, 0x0910);
    CHECK_EQ(f.payload_len, sizeof(payload));
    CHECK(memcmp(f.payload, payload, sizeof(payload)) == 0);
}

static void test_rx_split_and_joined(void)
{
    uint8_t payload[64], a[128], b[32], out[SPK_FRAME_MAX];
    size_t alen = make_reply(a, SPK_CMD_DEVICE_INFO, payload, make_devinfo(payload, 0), false);
    uint8_t small[] = { 0x04 };
    size_t blen = make_reply(b, 0x0301, small, sizeof(small), false);
    spk_rx_t rx;
    spk_frame_t f;

    /* One octet at a time. */
    spk_rx_reset(&rx);
    for (size_t i = 0; i < alen; i++) {
        CHECK_EQ(spk_rx_next(&rx, SPK_CSUM_NONE, &f, out, sizeof(out)), SPK_PARSE_NEED_MORE);
        spk_rx_push(&rx, &a[i], 1);
    }
    CHECK_EQ(spk_rx_next(&rx, SPK_CSUM_NONE, &f, out, sizeof(out)), SPK_PARSE_OK);
    CHECK_EQ(f.cmd, SPK_CMD_DEVICE_INFO);
    CHECK_EQ(f.frame_len, alen);
    CHECK(memcmp(out, a, alen) == 0);
    CHECK_EQ(rx.len, 0);
    CHECK_EQ(rx.skipped, 0);

    /* Two frames joined, with garbage before, between and after. */
    uint8_t joined[256];
    size_t n = 0;
    static const uint8_t junk[] = { 0x00, 0x09, 0x09, 0xFF, 0x00, 0x13 };
    memcpy(&joined[n], junk, sizeof(junk));
    n += sizeof(junk);
    memcpy(&joined[n], a, alen);
    n += alen;
    joined[n++] = 0x55;
    memcpy(&joined[n], b, blen);
    n += blen;
    joined[n++] = 0x09;   /* start of a frame that has not arrived yet */
    spk_rx_reset(&rx);
    spk_rx_push(&rx, joined, n);
    CHECK_EQ(spk_rx_next(&rx, SPK_CSUM_NONE, &f, out, sizeof(out)), SPK_PARSE_OK);
    CHECK_EQ(f.cmd, SPK_CMD_DEVICE_INFO);
    CHECK_EQ(spk_rx_next(&rx, SPK_CSUM_NONE, &f, out, sizeof(out)), SPK_PARSE_OK);
    CHECK_EQ(f.cmd, 0x0301);
    CHECK_EQ(f.payload_len, 1);
    CHECK_EQ(f.payload[0], 0x04);
    CHECK_EQ(spk_rx_next(&rx, SPK_CSUM_NONE, &f, out, sizeof(out)), SPK_PARSE_NEED_MORE);
    CHECK_EQ(rx.skipped, sizeof(junk) + 1);
    CHECK_EQ(rx.len, 1);
}

static void test_rx_bad_csum_and_overflow(void)
{
    uint8_t frame[32], out[SPK_FRAME_MAX];
    uint8_t payload[] = { 0x01 };
    size_t n = make_reply(frame, 0x0401, payload, sizeof(payload), true);
    frame[n - 1] ^= 1;
    spk_rx_t rx;
    spk_frame_t f;
    spk_rx_reset(&rx);
    spk_rx_push(&rx, frame, n);
    CHECK_EQ(spk_rx_next(&rx, SPK_CSUM_SUM8, &f, out, sizeof(out)), SPK_PARSE_BAD_CSUM);
    CHECK_EQ(f.cmd, 0x0401);
    CHECK_EQ(rx.len, 0);

    /* More than the buffer holds: the excess is counted, nothing overruns,
     * and a buffer full of a frame that can never complete is resynced. */
    static uint8_t big[SPK_RX_BUF + 100];
    memset(big, 0x09, sizeof(big));
    spk_rx_reset(&rx);
    spk_rx_push(&rx, big, sizeof(big));
    CHECK_EQ(rx.len, SPK_RX_BUF);
    CHECK_EQ(rx.overflow, 100);
    CHECK_EQ(spk_rx_next(&rx, SPK_CSUM_NONE, &f, out, sizeof(out)), SPK_PARSE_NEED_MORE);
    CHECK(rx.len < SPK_RX_BUF);

    /* A header announcing the largest accepted frame, then the rest. */
    static uint8_t largest[SPK_FRAME_MAX], fill[SPK_FRAME_MAX];
    memset(fill, 0x77, sizeof(fill));
    n = make_reply(largest, 0x0105, fill, SPK_FRAME_MAX - SPK_HDR_LEN, false);
    CHECK_EQ(n, SPK_FRAME_MAX);
    spk_rx_reset(&rx);
    spk_rx_push(&rx, largest, 100);
    CHECK_EQ(spk_rx_next(&rx, SPK_CSUM_NONE, &f, out, sizeof(out)), SPK_PARSE_NEED_MORE);
    spk_rx_push(&rx, &largest[100], n - 100);
    CHECK_EQ(spk_rx_next(&rx, SPK_CSUM_NONE, &f, out, sizeof(out)), SPK_PARSE_OK);
    CHECK_EQ(f.payload_len, SPK_FRAME_MAX - SPK_HDR_LEN);
}

static void test_eq_helpers(void)
{
    CHECK(strcmp(spk_eq_preset_name(0), "bass-off") == 0);
    CHECK(strcmp(spk_eq_preset_name(4), "original") == 0);
    CHECK(strcmp(spk_eq_preset_name(0xFF), "custom") == 0);
    CHECK(spk_eq_preset_name(5) == NULL);
    CHECK(spk_eq_preset_name(0xFE) == NULL);

    CHECK_EQ(spk_eq_band_hz(0), 80);
    CHECK_EQ(spk_eq_band_hz(8), 12000);
    CHECK_EQ(spk_eq_band_hz(9), 0);

    int db = 99;
    CHECK(spk_eq_band_db(0, &db));
    CHECK_EQ(db, -6);
    CHECK(spk_eq_band_db(6, &db));
    CHECK_EQ(db, 0);
    CHECK(spk_eq_band_db(12, &db));
    CHECK_EQ(db, 6);
    CHECK(!spk_eq_band_db(13, &db));
    CHECK(!spk_eq_band_db(0xFF, &db));
}

static void test_hex(void)
{
    static const uint8_t d[] = { 0x09, 0xFF, 0x00, 0xA5 };
    char out[32];
    CHECK_EQ(spk_hex(d, sizeof(d), out, sizeof(out)), 4);
    CHECK(strcmp(out, "09 ff 00 a5") == 0);
    CHECK_EQ(spk_hex(d, sizeof(d), out, 8), 2);
    CHECK(strcmp(out, "09 ff") == 0);
    CHECK_EQ(spk_hex(d, 0, out, sizeof(out)), 0);
    CHECK(strcmp(out, "") == 0);
    CHECK_EQ(spk_hex(d, sizeof(d), out, 0), 0);
}

static const struct {
    const char *name;
    void (*fn)(void);
} s_tests[] = {
    { "build_requests", test_build_requests },
    { "refuses_writes", test_refuses_writes },
    { "parse_device_info", test_parse_device_info },
    { "short_payload", test_short_payload },
    { "checksum", test_checksum },
    { "truncated", test_truncated },
    { "bad_header", test_bad_header },
    { "unknown_frame", test_unknown_frame },
    { "rx_split_and_joined", test_rx_split_and_joined },
    { "rx_bad_csum_and_overflow", test_rx_bad_csum_and_overflow },
    { "eq_helpers", test_eq_helpers },
    { "hex", test_hex },
};

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <test>\n", argv[0]);
        return 2;
    }
    for (size_t i = 0; i < sizeof(s_tests) / sizeof(s_tests[0]); ++i) {
        if (strcmp(argv[1], s_tests[i].name) == 0) {
            s_tests[i].fn();
            return check_result(argv[1]);
        }
    }
    fprintf(stderr, "unknown test %s\n", argv[1]);
    return 2;
}
