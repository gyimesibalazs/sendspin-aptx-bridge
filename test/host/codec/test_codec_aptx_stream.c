/*
 * The aptX (or, with --hd, aptX HD) back end, fed the way the stream task
 * feeds it (PCM through an audio_pipe at unity gain, packets sized by the
 * packet plan for a given payload limit), must produce exactly the
 * bitstream of the stock freeaptxenc reference for the same audio. This
 * checks the codec wrapper, the plan's whole-codeword packets and the pipe's
 * unity transparency together, and that the RTP timestamp the stream task
 * derives from frames_consumed counts PCM frames.
 *
 *   test_codec_aptx_stream [--hd] <in.s16le> <reference> <payload_max>...
 */

#include <stdlib.h>
#include <string.h>

#include "audio_pipe.h"
#include "check.h"
#include "codec.h"

static unsigned char *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *buf = malloc(len > 0 ? (size_t)len : 1);
    if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len) {
        fclose(f);
        free(buf);
        return NULL;
    }
    fclose(f);
    *size = (size_t)len;
    return buf;
}

static uint32_t rng_state = 0x1234567u;

static uint32_t rng_next(void)
{
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return rng_state = x;
}

static int hd;

static int run(const int16_t *pcm, size_t frames, const unsigned char *ref, size_t ref_size, uint16_t payload_max)
{
#if CODEC_APTX_HD_ENABLED
    const codec_ops_t *want = hd ? &codec_aptx_hd_ops : &codec_aptx_ops;
#else
    const codec_ops_t *want = &codec_aptx_ops;
#endif
    const codec_ops_t *ops = codec_for_mcc(want->local_caps);
    const size_t cw = hd ? 6 : 4;
    codec_enc_t *enc = NULL;
    codec_plan_t plan;
    audio_pipe_t *pipe = audio_pipe_create(AUDIO_PIPE_FRAMES_FROM_MS(100));
    int fails = check_failures;

    CHECK(ops == want);
    CHECK(pipe != NULL);
    CHECK_EQ(ops->open(ops->local_caps, &enc), ESP_OK);
    CHECK_EQ(ops->packet_plan(enc, payload_max, &plan), ESP_OK);
    if (check_failures != fails) {
        return 1;
    }

    int16_t *pkt_pcm = malloc((size_t)plan.max_frames * AUDIO_PIPE_FRAME_BYTES);
    unsigned char *out = malloc(frames / 4 * cw + 4096);
    size_t in_pos = 0, out_pos = 0, packets = 0;
    uint64_t us = 0, sent_frames = 0;
    uint32_t rtp_ts = 0x89ABCDEFu; /* any start value; wraps modulo 2^32 */
    const uint32_t rtp_ts0 = rtp_ts;
    const size_t total_out = frames / 4 * cw;

    /* Until the whole input has been encoded (the last packet is padded with silence). */
    while (out_pos < total_out) {
        /* Writer side: irregular chunks, never blocking. */
        while (in_pos < frames) {
            size_t chunk = 1 + rng_next() % 1500;
            if (chunk > frames - in_pos) {
                chunk = frames - in_pos;
            }
            size_t got = audio_pipe_write(pipe, pcm + 2 * in_pos, chunk, 0);
            in_pos += got;
            if (got < chunk) {
                break;
            }
        }

        uint32_t inc, consumed;
        uint16_t nf;
        uint32_t f = codec_plan_next(&plan, &inc);
        audio_pipe_read(pipe, pkt_pcm, f);
        int n = ops->encode(enc, pkt_pcm, f, out + out_pos, plan.max_payload, &consumed, &nf);
        if (n < 0 || (size_t)n != f / 4 * cw || f % 4 != 0 || consumed != f || nf != f / 4 ||
            n > payload_max || n > plan.max_payload || f > plan.max_frames) {
            fprintf(stderr, "payload_max %u: packet %zu: n=%d f=%u consumed=%u nf=%u\n",
                    payload_max, packets, n, f, consumed, nf);
            check_failures++;
            break;
        }
        out_pos += (size_t)n;
        rtp_ts += consumed; /* the stream task's timestamp rule */
        us += inc;
        sent_frames += f;
        packets++;
    }

    /* Compare every codeword that encodes input audio. */
    size_t cmp = total_out;
    CHECK(ref_size >= cmp);
    if (ref_size >= cmp && out_pos >= cmp) {
        for (size_t i = 0; i < cmp; i++) {
            if (out[i] != ref[i]) {
                fprintf(stderr, "payload_max %u: first difference at octet %zu: %02x vs %02x\n",
                        payload_max, i, out[i], ref[i]);
                check_failures++;
                break;
            }
        }
    }
    CHECK(us == sent_frames * 1000000u / 44100u);
    CHECK_EQ((uint32_t)(rtp_ts - rtp_ts0), (uint32_t)sent_frames);
    printf("  payload_max %4u: %zu packets of up to %u octets, %zu octets compared\n",
           payload_max, packets, plan.max_payload, cmp);

    ops->close(enc);
    audio_pipe_destroy(pipe);
    free(pkt_pcm);
    free(out);
    return 0;
}

int main(int argc, char *argv[])
{
    if (argc > 1 && strcmp(argv[1], "--hd") == 0) {
        hd = 1;
        argv++;
        argc--;
    }
    if (argc < 4) {
        fprintf(stderr, "usage: %s [--hd] <in.s16le> <reference> <payload_max>...\n", argv[0]);
        return 2;
    }
#if !CODEC_APTX_HD_ENABLED
    if (hd) {
        fprintf(stderr, "aptX HD is not built in\n");
        return 2;
    }
#endif
    size_t raw_size, ref_size;
    unsigned char *raw = read_file(argv[1], &raw_size);
    unsigned char *ref = read_file(argv[2], &ref_size);
    if (!raw || !ref) {
        return 1;
    }
    size_t frames = raw_size / 4;
    int16_t *pcm = malloc(frames * 2 * sizeof(int16_t));
    for (size_t i = 0; i < frames * 2; i++) {
        pcm[i] = (int16_t)(uint16_t)(raw[2 * i] | (raw[2 * i + 1] << 8));
    }

    for (int a = 3; a < argc; a++) {
        run(pcm, frames, ref, ref_size, (uint16_t)atoi(argv[a]));
    }

    free(pcm);
    free(raw);
    free(ref);
    return check_result(hd ? "codec.aptx_hd_matches_stock" : "codec.aptx_matches_stock");
}
