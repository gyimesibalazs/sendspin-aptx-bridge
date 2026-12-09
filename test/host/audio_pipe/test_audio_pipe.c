/*
 * audio_pipe host tests. One executable, one test per argument:
 *
 *   wrap, partial, blocking, flush, underrun, stress, stress_flush, gain, unity
 */

#define _POSIX_C_SOURCE 200809L

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "audio_pipe.h"
#include "check.h"

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { ms / 1000u, (long)(ms % 1000u) * 1000000L };
    nanosleep(&ts, NULL);
}

/* Frame k of a test sequence: L = low 16 bits of k, R = high 16 bits. */
static void seq_fill(int16_t *pcm, uint32_t first, size_t frames)
{
    for (size_t i = 0; i < frames; i++) {
        uint32_t k = first + (uint32_t)i;
        pcm[2 * i] = (int16_t)(uint16_t)(k & 0xFFFF);
        pcm[2 * i + 1] = (int16_t)(uint16_t)(k >> 16);
    }
}

static uint32_t seq_at(const int16_t *pcm, size_t i)
{
    return (uint32_t)(uint16_t)pcm[2 * i] | ((uint32_t)(uint16_t)pcm[2 * i + 1] << 16);
}

static bool all_zero(const int16_t *pcm, size_t frames)
{
    for (size_t i = 0; i < 2 * frames; i++) {
        if (pcm[i] != 0) {
            return false;
        }
    }
    return true;
}

static uint32_t rng_state = 0xA5A5A5u;

static uint32_t rng_next(void)
{
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return rng_state = x;
}

/* --- wrap-around and partial writes ----------------------------------------- */

static void test_wrap(void)
{
    audio_pipe_t *p = audio_pipe_create(100);
    int16_t in[200 * 2], out[200 * 2];
    audio_pipe_stats_t st;

    CHECK(p != NULL);
    CHECK_EQ(audio_pipe_fill(p), 0);

    seq_fill(in, 1, 70);
    CHECK_EQ(audio_pipe_write(p, in, 70, 0), 70);
    CHECK_EQ(audio_pipe_read(p, out, 50), 50);
    for (int i = 0; i < 50; i++) {
        CHECK_EQ(seq_at(out, i), 1 + i);
    }

    /* 20 in the ring, room for 80: writing 90 non-blocking takes 80 and wraps. */
    seq_fill(in, 71, 90);
    CHECK_EQ(audio_pipe_write(p, in, 90, 0), 80);
    CHECK_EQ(audio_pipe_fill(p), 100);
    CHECK_EQ(audio_pipe_write(p, in, 1, 0), 0);

    CHECK_EQ(audio_pipe_read(p, out, 100), 100);
    for (int i = 0; i < 100; i++) {
        CHECK_EQ(seq_at(out, i), 51 + i);
    }

    /* Many odd-sized rounds across the wrap point. */
    uint32_t wseq = 1000, rseq = 1000;
    for (int round = 0; round < 1000; round++) {
        size_t n = 1 + rng_next() % 100;
        seq_fill(in, wseq, n);
        wseq += (uint32_t)audio_pipe_write(p, in, n, 0);
        size_t m = 1 + rng_next() % 100;
        size_t got = audio_pipe_read(p, out, m);
        for (size_t i = 0; i < got; i++) {
            if (seq_at(out, i) != rseq + i) {
                CHECK_EQ(seq_at(out, i), rseq + i);
                break;
            }
        }
        rseq += (uint32_t)got;
        CHECK_EQ(audio_pipe_fill(p), wseq - rseq);
    }

    audio_pipe_get_stats(p, &st, false);
    CHECK_EQ(st.capacity, 100);
    CHECK_EQ(st.peak_fill, 100);
    CHECK_EQ(st.frames_in, st.frames_out + st.fill);
    CHECK_EQ(st.write_timeouts > 0, 1);
    audio_pipe_destroy(p);

    CHECK(audio_pipe_create(0) == NULL);
    CHECK_EQ(AUDIO_PIPE_FRAMES_FROM_MS(200), 8820);
    CHECK_EQ(AUDIO_PIPE_FRAMES_FROM_MS(1), 45);
}

/* --- partial reads ----------------------------------------------------------- */

static void test_partial(void)
{
    audio_pipe_t *p = audio_pipe_create(64);
    int16_t in[64 * 2], out[64 * 2];

    seq_fill(in, 5, 10);
    CHECK_EQ(audio_pipe_write(p, in, 10, 0), 10);
    memset(out, 0x55, sizeof(out));
    CHECK_EQ(audio_pipe_read(p, out, 32), 10);
    for (int i = 0; i < 10; i++) {
        CHECK_EQ(seq_at(out, i), 5 + i);
    }
    CHECK(all_zero(out + 2 * 10, 22));
    CHECK_EQ(audio_pipe_read(p, out, 0), 0);
    memset(out, 0x55, sizeof(out));
    CHECK_EQ(audio_pipe_read(p, out, 16), 0);
    CHECK(all_zero(out, 16));
    audio_pipe_destroy(p);
}

/* --- blocking writer ------------------------------------------------------------ */

struct writer_arg {
    audio_pipe_t *p;
    const int16_t *pcm;
    size_t frames;
    uint32_t timeout_ms;
    size_t result;
    uint64_t elapsed_ms;
};

static void *writer_thread(void *a)
{
    struct writer_arg *w = a;
    uint64_t t0 = now_ms();
    w->result = audio_pipe_write(w->p, w->pcm, w->frames, w->timeout_ms);
    w->elapsed_ms = now_ms() - t0;
    return NULL;
}

static void test_blocking(void)
{
    audio_pipe_t *p = audio_pipe_create(64);
    int16_t in[64 * 2], out[64 * 2];
    audio_pipe_stats_t st;

    seq_fill(in, 0, 64);
    CHECK_EQ(audio_pipe_write(p, in, 64, 0), 64);

    /* Full ring: a timed write gives up after its timeout. */
    uint64_t t0 = now_ms();
    CHECK_EQ(audio_pipe_write(p, in, 10, 50), 0);
    uint64_t el = now_ms() - t0;
    CHECK(el >= 49 && el < 1000);
    audio_pipe_get_stats(p, &st, false);
    CHECK_EQ(st.write_timeouts, 1);

    /* A writer waiting forever is released by reads, chunk by chunk. */
    struct writer_arg w = { p, in, 40, AUDIO_PIPE_WAIT_FOREVER, 0, 0 };
    pthread_t th;
    pthread_create(&th, NULL, writer_thread, &w);
    sleep_ms(30);
    CHECK_EQ(audio_pipe_read(p, out, 25), 25);
    sleep_ms(10);
    CHECK_EQ(audio_pipe_read(p, out, 25), 25);
    pthread_join(th, NULL);
    CHECK_EQ(w.result, 40);
    CHECK(w.elapsed_ms >= 25);
    CHECK_EQ(audio_pipe_fill(p), 64 - 50 + 40);

    /* A timed writer gets what fits before the timeout: the 10 free frames
     * at once, 10 more after the read, then it gives up. */
    struct writer_arg w2 = { p, in, 30, 80, 0, 0 };
    pthread_create(&th, NULL, writer_thread, &w2);
    sleep_ms(20);
    CHECK_EQ(audio_pipe_read(p, out, 10), 10);
    pthread_join(th, NULL);
    CHECK_EQ(w2.result, 20);
    CHECK(w2.elapsed_ms >= 79);
    audio_pipe_destroy(p);
}

/* --- flush ---------------------------------------------------------------------- */

static void test_flush(void)
{
    audio_pipe_t *p = audio_pipe_create(100);
    int16_t in[100 * 2], out[100 * 2];
    audio_pipe_stats_t st;

    seq_fill(in, 0, 80);
    CHECK_EQ(audio_pipe_write(p, in, 80, 0), 80);
    CHECK_EQ(audio_pipe_read(p, out, 30), 30);
    CHECK_EQ(audio_pipe_flush(p), 50);
    CHECK_EQ(audio_pipe_fill(p), 0);
    CHECK_EQ(audio_pipe_flush(p), 0);

    /* After a flush the ring continues with the next written frames. */
    seq_fill(in, 500, 60);
    CHECK_EQ(audio_pipe_write(p, in, 60, 0), 60);
    CHECK_EQ(audio_pipe_read(p, out, 60), 60);
    CHECK_EQ(seq_at(out, 0), 500);
    CHECK_EQ(seq_at(out, 59), 559);

    /* A flush wakes a writer blocked on a full ring. */
    CHECK_EQ(audio_pipe_write(p, in, 100, 0), 100);
    struct writer_arg w = { p, in, 20, 2000, 0, 0 };
    pthread_t th;
    pthread_create(&th, NULL, writer_thread, &w);
    sleep_ms(30);
    CHECK_EQ(audio_pipe_flush(p), 100);
    pthread_join(th, NULL);
    CHECK_EQ(w.result, 20);
    CHECK(w.elapsed_ms < 1000);

    audio_pipe_get_stats(p, &st, false);
    CHECK_EQ(st.frames_in, 80 + 60 + 100 + 20);
    CHECK_EQ(st.frames_flushed, 150);
    CHECK_EQ(st.frames_in, st.frames_out + st.frames_flushed + st.fill);
    audio_pipe_destroy(p);
}

/* --- underrun counting ------------------------------------------------------------ */

static void test_underrun(void)
{
    audio_pipe_t *p = audio_pipe_create(1000);
    int16_t in[1000 * 2], out[1000 * 2];
    audio_pipe_stats_t st;

    /* Before any audio: silence, but no underrun. */
    CHECK_EQ(audio_pipe_read(p, out, 32), 0);
    audio_pipe_get_stats(p, &st, false);
    CHECK_EQ(st.underruns, 0);
    CHECK_EQ(st.underrun_frames, 0);

    seq_fill(in, 0, 1000);
    CHECK_EQ(audio_pipe_write(p, in, 10, 0), 10);
    CHECK_EQ(audio_pipe_read(p, out, 32), 10);       /* gap starts */
    CHECK_EQ(audio_pipe_read(p, out, 32), 0);        /* same gap */
    audio_pipe_get_stats(p, &st, false);
    CHECK_EQ(st.underruns, 1);
    CHECK_EQ(st.underrun_frames, 22 + 32);

    CHECK_EQ(audio_pipe_write(p, in, 100, 0), 100);
    CHECK_EQ(audio_pipe_read(p, out, 64), 64);       /* gap over */
    CHECK_EQ(audio_pipe_read(p, out, 64), 36);       /* new gap */
    audio_pipe_get_stats(p, &st, false);
    CHECK_EQ(st.underruns, 2);
    CHECK_EQ(st.underrun_frames, 22 + 32 + 28);

    /* End of stream: draining to empty is not an underrun. */
    CHECK_EQ(audio_pipe_write(p, in, 50, 0), 50);
    audio_pipe_end_of_stream(p);
    CHECK_EQ(audio_pipe_read(p, out, 64), 50);
    CHECK_EQ(audio_pipe_read(p, out, 64), 0);
    audio_pipe_get_stats(p, &st, false);
    CHECK_EQ(st.underruns, 2);
    CHECK_EQ(st.underrun_frames, 22 + 32 + 28);

    /* Nor after a flush. */
    CHECK_EQ(audio_pipe_write(p, in, 50, 0), 50);
    audio_pipe_flush(p);
    CHECK_EQ(audio_pipe_read(p, out, 64), 0);
    audio_pipe_get_stats(p, &st, false);
    CHECK_EQ(st.underruns, 2);

    /* Peak fill and its reset. */
    CHECK_EQ(audio_pipe_write(p, in, 700, 0), 700);
    CHECK_EQ(audio_pipe_read(p, out, 600), 600);
    audio_pipe_get_stats(p, &st, true);
    CHECK_EQ(st.peak_fill, 700);
    CHECK_EQ(st.fill, 100);
    audio_pipe_get_stats(p, &st, false);
    CHECK_EQ(st.peak_fill, 100);
    audio_pipe_destroy(p);
}

/* --- two-thread stress ------------------------------------------------------------- */

#define STRESS_FRAMES 20000000u

struct stress {
    audio_pipe_t *p;
    atomic_int writer_done;
    int with_flush;
    uint64_t writer_sum;
};

static void *stress_writer(void *a)
{
    struct stress *s = a;
    static int16_t buf[2000 * 2];
    uint32_t seq = 1, state = 0x13579u;

    while (seq <= STRESS_FRAMES) {
        state ^= state << 13; state ^= state >> 17; state ^= state << 5;
        size_t n = 1 + state % 2000;
        if (n > STRESS_FRAMES + 1 - seq) {
            n = STRESS_FRAMES + 1 - seq;
        }
        seq_fill(buf, seq, n);
        size_t done = 0;
        while (done < n) {
            done += audio_pipe_write(s->p, buf + 2 * done, n - done, 20);
        }
        for (size_t i = 0; i < n; i++) {
            s->writer_sum += seq + i;
        }
        seq += (uint32_t)n;
    }
    s->writer_done = 1;
    return NULL;
}

static void *stress_flusher(void *a)
{
    struct stress *s = a;
    uint64_t total = 0;
    while (!s->writer_done) {
        sleep_ms(1);
        total += audio_pipe_flush(s->p);
    }
    return (void *)(uintptr_t)total;
}

static void test_stress(int with_flush)
{
    struct stress s = { audio_pipe_create(4096), 0, with_flush, 0 };
    pthread_t wt, ft;
    static int16_t out[1500 * 2];
    uint64_t reader_sum = 0, got_total = 0;
    uint32_t last = 0;
    int order_errors = 0;

    pthread_create(&wt, NULL, stress_writer, &s);
    if (with_flush) {
        pthread_create(&ft, NULL, stress_flusher, &s);
    }
    for (;;) {
        int done = s.writer_done;
        size_t m = 1 + rng_next() % 1500;
        size_t got = audio_pipe_read(s.p, out, m);
        for (size_t i = 0; i < got; i++) {
            uint32_t k = seq_at(out, i);
            /* strictly increasing; consecutive unless a flush cut frames out */
            if (k <= last || (!with_flush && k != last + 1)) {
                order_errors++;
            }
            last = k;
            reader_sum += k;
        }
        if (!all_zero(out + 2 * got, m - got)) {
            order_errors++;
        }
        got_total += got;
        if (got == 0 && done && audio_pipe_fill(s.p) == 0) {
            break;
        }
        if (rng_next() % 8 == 0) {
            sched_yield();
        }
    }
    pthread_join(wt, NULL);
    uint64_t flushed_by_thread = 0;
    if (with_flush) {
        void *r;
        pthread_join(ft, &r);
        flushed_by_thread = (uint64_t)(uintptr_t)r;
    }

    audio_pipe_stats_t st;
    audio_pipe_get_stats(s.p, &st, false);
    CHECK_EQ(order_errors, 0);
    CHECK_EQ(st.frames_in, STRESS_FRAMES);
    CHECK_EQ(st.frames_out, got_total);
    CHECK_EQ(st.frames_in, st.frames_out + st.frames_flushed);
    CHECK_EQ(st.frames_flushed, flushed_by_thread);
    if (!with_flush) {
        CHECK_EQ(reader_sum, s.writer_sum);
        CHECK_EQ(last, STRESS_FRAMES);
    }
    printf("  %s: %llu frames in, %llu out, %llu flushed, %u underruns, peak %u\n",
           with_flush ? "stress_flush" : "stress",
           (unsigned long long)st.frames_in, (unsigned long long)st.frames_out,
           (unsigned long long)st.frames_flushed, st.underruns, st.peak_fill);
    audio_pipe_destroy(s.p);
}

/* --- gain ---------------------------------------------------------------------------- */

static void constant(int16_t *pcm, size_t frames, int16_t v)
{
    for (size_t i = 0; i < frames; i++) {
        pcm[2 * i] = v;
        pcm[2 * i + 1] = (int16_t)-v;
    }
}

static void test_gain(void)
{
    audio_pipe_t *p = audio_pipe_create(8192);
    static int16_t in[2048 * 2], out[2048 * 2];
    const int16_t v = 20000;

    constant(in, 2048, v);

    /* Half gain: a ramp over AUDIO_PIPE_RAMP_FRAMES, monotonic, small steps, then exact. */
    audio_pipe_set_gain(p, 16384);
    audio_pipe_write(p, in, 1024, 0);
    audio_pipe_read(p, out, 1024);
    int prev = v, max_step = 0;
    for (unsigned i = 0; i < AUDIO_PIPE_RAMP_FRAMES; i++) {
        int s = out[2 * i];
        CHECK(s <= prev && s >= v / 2);
        /* gain rounds to nearest, ties up: the negative side may be one higher */
        CHECK(out[2 * i + 1] == -s || out[2 * i + 1] == -s + 1);
        if (prev - s > max_step) max_step = prev - s;
        prev = s;
    }
    CHECK_EQ(out[2 * (AUDIO_PIPE_RAMP_FRAMES - 1)], v / 2);
    for (unsigned i = AUDIO_PIPE_RAMP_FRAMES; i < 1024; i++) {
        if (out[2 * i] != v / 2) {
            CHECK_EQ(out[2 * i], v / 2);
            break;
        }
    }
    /* No click: per-frame change bounded by the full swing over the ramp. */
    CHECK(max_step <= v / 2 / (int)AUDIO_PIPE_RAMP_FRAMES + 2);

    /* Mute ramps to zero, then exact silence, across read calls of odd sizes. */
    audio_pipe_set_mute(p, true);
    audio_pipe_write(p, in, 1024, 0);
    size_t at = 0;
    int16_t all[1024 * 2];
    while (at < 1024) {
        size_t n = 1 + rng_next() % 37;
        if (n > 1024 - at) n = 1024 - at;
        audio_pipe_read(p, all + 2 * at, n);
        at += n;
    }
    prev = v / 2;
    for (unsigned i = 0; i < AUDIO_PIPE_RAMP_FRAMES; i++) {
        CHECK(all[2 * i] <= prev);
        prev = all[2 * i];
    }
    CHECK(all_zero(all + 2 * AUDIO_PIPE_RAMP_FRAMES, 1024 - AUDIO_PIPE_RAMP_FRAMES));

    /* Volume changes while muted take effect silently; unmute ramps up to unity. */
    audio_pipe_set_gain(p, 40000); /* clamped to unity */
    audio_pipe_write(p, in, 1024, 0);
    audio_pipe_read(p, out, 1024);
    CHECK(all_zero(out, 1024));
    audio_pipe_set_mute(p, false);
    audio_pipe_write(p, in, 1024, 0);
    audio_pipe_read(p, out, 1024);
    prev = 0;
    for (unsigned i = 0; i < AUDIO_PIPE_RAMP_FRAMES; i++) {
        CHECK(out[2 * i] >= prev);
        prev = out[2 * i];
    }
    CHECK_EQ(out[2 * (AUDIO_PIPE_RAMP_FRAMES - 1)], v);
    CHECK_EQ(out[2 * 1023], v);

    /* A change in the middle of a ramp continues smoothly from where it is. */
    audio_pipe_set_gain(p, 0);
    audio_pipe_write(p, in, 100, 0);
    audio_pipe_read(p, out, 100);
    int mid = out[2 * 99];
    CHECK(mid > 0 && mid < v);
    audio_pipe_set_gain(p, AUDIO_PIPE_GAIN_UNITY);
    audio_pipe_write(p, in, 1024, 0);
    audio_pipe_read(p, out, 1024);
    CHECK(out[0] >= mid && out[0] - mid < 200);
    CHECK_EQ(out[2 * 1023], v);
    audio_pipe_destroy(p);
}

static void test_unity(void)
{
    audio_pipe_t *p = audio_pipe_create(3000);
    static int16_t in[100000 * 2], out[100000 * 2];

    for (size_t i = 0; i < 2 * 100000; i++) {
        in[i] = (int16_t)(uint16_t)rng_next();
    }
    in[0] = INT16_MIN;
    in[1] = INT16_MAX;
    size_t w = 0, r = 0;
    while (r < 100000) {
        size_t n = 1 + rng_next() % 1000;
        if (n > 100000 - w) n = 100000 - w;
        w += audio_pipe_write(p, in + 2 * w, n, 0);
        size_t m = 1 + rng_next() % 1000;
        if (m > 100000 - r) m = 100000 - r;
        size_t got = audio_pipe_read(p, out + 2 * r, m);
        r += got;
    }
    CHECK(memcmp(in, out, sizeof(in)) == 0);

    /* Back at unity after a gain change: bit-exact again once the ramp is over. */
    audio_pipe_set_gain(p, 1000);
    audio_pipe_write(p, in, 1000, 0);
    audio_pipe_read(p, out, 1000);
    audio_pipe_set_gain(p, AUDIO_PIPE_GAIN_UNITY);
    audio_pipe_write(p, in, AUDIO_PIPE_RAMP_FRAMES, 0);
    audio_pipe_read(p, out, AUDIO_PIPE_RAMP_FRAMES);
    audio_pipe_write(p, in, 2000, 0);
    audio_pipe_read(p, out, 2000);
    CHECK(memcmp(in, out, 2000 * AUDIO_PIPE_FRAME_BYTES) == 0);
    audio_pipe_destroy(p);
}

/* 24-bit pipe: format, conversions on write, bit-exact unity, wrap. */
static void test_fmt24(void)
{
    CHECK(audio_pipe_create_fmt(100, 48000, 20) == NULL);
    CHECK_EQ(AUDIO_PIPE_FRAMES_FROM_MS_AT(200, 48000), 9600);
    CHECK_EQ(audio_pipe_frame_bytes_for(24), 8);
    CHECK_EQ(audio_pipe_frame_bytes_for(16), 4);

    audio_pipe_t *p = audio_pipe_create_fmt(1000, 48000, 24);
    CHECK(p != NULL);
    CHECK_EQ(audio_pipe_rate(p), 48000);
    CHECK_EQ(audio_pipe_bits(p), 24);
    CHECK_EQ(audio_pipe_frame_bytes(p), 8);

    /* 16-bit in: times 256, exact. */
    int16_t s16[4] = { 1, -1, INT16_MAX, INT16_MIN };
    int32_t o[8];
    CHECK_EQ(audio_pipe_write(p, s16, 2, 0), 2);
    CHECK_EQ(audio_pipe_read(p, o, 2), 2);
    CHECK_EQ(o[0], 256);
    CHECK_EQ(o[1], -256);
    CHECK_EQ(o[2], INT16_MAX * 256);
    CHECK_EQ(o[3], INT16_MIN * 256);

    /* Packed 24-bit in (little endian, sign-extended). */
    const uint8_t packed[12] = { 0x01, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F, 0x00, 0x00, 0x80 };
    CHECK_EQ(audio_pipe_write_fmt(p, packed, AUDIO_PIPE_SRC_S24_PACKED, 2, 0), 2);
    CHECK_EQ(audio_pipe_read(p, o, 2), 2);
    CHECK_EQ(o[0], 1);
    CHECK_EQ(o[1], -1);
    CHECK_EQ(o[2], 0x7FFFFF);
    CHECK_EQ(o[3], -0x800000);

    /* Unity: bit-exact through many wraps with odd write and read sizes. */
    enum { N = 50000 };
    static int32_t in[N * 2], out[N * 2];
    static uint8_t pk[N * 6];
    for (size_t i = 0; i < 2 * N; i++) {
        in[i] = (int32_t)(rng_next() << 8) >> 8;
        pk[3 * i] = (uint8_t)in[i];
        pk[3 * i + 1] = (uint8_t)(in[i] >> 8);
        pk[3 * i + 2] = (uint8_t)(in[i] >> 16);
    }
    in[0] = -0x800000;
    pk[0] = 0; pk[1] = 0; pk[2] = 0x80;
    in[1] = 0x7FFFFF;
    pk[3] = 0xFF; pk[4] = 0xFF; pk[5] = 0x7F;
    for (int pass = 0; pass < 2; pass++) {
        size_t w = 0, r = 0;
        memset(out, 0, sizeof(out));
        while (r < N) {
            size_t n = 1 + rng_next() % 333;
            if (n > N - w) n = N - w;
            if (pass == 0) {
                w += audio_pipe_write_fmt(p, in + 2 * w, AUDIO_PIPE_SRC_S24_32, n, 0);
            } else {
                w += audio_pipe_write_fmt(p, pk + 6 * w, AUDIO_PIPE_SRC_S24_PACKED, n, 0);
            }
            size_t m = 1 + rng_next() % 333;
            if (m > N - r) m = N - r;
            r += audio_pipe_read(p, out + 2 * r, m);
        }
        CHECK(memcmp(in, out, sizeof(in)) == 0);
    }

    /* Underrun: the rest is silence, in the 8-octet frame. */
    memset(o, 0x55, sizeof(o));
    CHECK_EQ(audio_pipe_write(p, s16, 1, 0), 1);
    CHECK_EQ(audio_pipe_read(p, o, 4), 1);
    for (int i = 2; i < 8; i++) {
        CHECK_EQ(o[i], 0);
    }
    audio_pipe_destroy(p);

    /* 16-bit pipe: 24-bit input rounded to 16 bits, saturated at the top. */
    p = audio_pipe_create_fmt(100, 48000, 16);
    CHECK_EQ(audio_pipe_frame_bytes(p), 4);
    int32_t w24[6] = { 127, 128, -129, 0x7FFFFF, -0x800000, 0x1234 };
    int16_t o16[6];
    CHECK_EQ(audio_pipe_write_fmt(p, w24, AUDIO_PIPE_SRC_S24_32, 3, 0), 3);
    CHECK_EQ(audio_pipe_read(p, o16, 3), 3);
    CHECK_EQ(o16[0], 0);
    CHECK_EQ(o16[1], 1);
    CHECK_EQ(o16[2], -1);
    CHECK_EQ(o16[3], INT16_MAX);
    CHECK_EQ(o16[4], INT16_MIN);
    CHECK_EQ(o16[5], 0x12);
    audio_pipe_destroy(p);
}

/* 24-bit gain: ramp, exact half, no overflow at full scale, mute. */
static void test_gain24(void)
{
    audio_pipe_t *p = audio_pipe_create_fmt(8192, 48000, 24);
    static int32_t in[2048 * 2], out[2048 * 2];
    const int32_t v = 0x7FFFFF;
    for (size_t i = 0; i < 2048; i++) {
        in[2 * i] = v;
        in[2 * i + 1] = -0x800000;
    }
    audio_pipe_set_gain(p, 16384);
    audio_pipe_write_fmt(p, in, AUDIO_PIPE_SRC_S24_32, 1024, 0);
    audio_pipe_read(p, out, 1024);
    int32_t prev = v;
    int64_t max_step = 0;
    for (unsigned i = 0; i < 1024; i++) {
        int32_t l = out[2 * i], r = out[2 * i + 1];
        CHECK(l <= prev && l >= v / 2);
        CHECK(l <= v && r >= -0x800000 && r <= 0);
        if ((int64_t)prev - l > max_step) max_step = (int64_t)prev - l;
        prev = l;
    }
    /* Q15 half of 0x7FFFFF rounded to nearest, and of -2^23 exact. */
    CHECK_EQ(out[2 * 1023], 0x400000);
    CHECK_EQ(out[2 * 1023 + 1], -0x400000);
    CHECK(max_step <= v / 2 / (int)AUDIO_PIPE_RAMP_FRAMES + 2);

    /* A small gain keeps sub-16-bit detail: 24-bit resolution after scaling. */
    audio_pipe_set_gain(p, 1000);
    for (size_t i = 0; i < 2048; i++) {
        in[2 * i] = 1000003;
        in[2 * i + 1] = -77;
    }
    audio_pipe_write_fmt(p, in, AUDIO_PIPE_SRC_S24_32, 1024, 0);
    audio_pipe_read(p, out, 1024);
    CHECK_EQ(out[2 * 1023], (int32_t)((1000003LL * 1000 + 16384) >> 15));
    CHECK_EQ(out[2 * 1023 + 1], (int32_t)((-77LL * 1000 + 16384) >> 15));

    audio_pipe_set_mute(p, true);
    audio_pipe_write_fmt(p, in, AUDIO_PIPE_SRC_S24_32, 1024, 0);
    audio_pipe_read(p, out, 1024);
    for (unsigned i = AUDIO_PIPE_RAMP_FRAMES; i < 1024; i++) {
        if (out[2 * i] != 0 || out[2 * i + 1] != 0) {
            CHECK(0);
            break;
        }
    }
    /* Unmute at unity: bit-exact after the ramp. */
    audio_pipe_set_mute(p, false);
    audio_pipe_set_gain(p, AUDIO_PIPE_GAIN_UNITY);
    audio_pipe_write_fmt(p, in, AUDIO_PIPE_SRC_S24_32, AUDIO_PIPE_RAMP_FRAMES, 0);
    audio_pipe_read(p, out, AUDIO_PIPE_RAMP_FRAMES);
    audio_pipe_write_fmt(p, in, AUDIO_PIPE_SRC_S24_32, 1024, 0);
    audio_pipe_read(p, out, 1024);
    CHECK(memcmp(in, out, 1024 * 8) == 0);
    audio_pipe_destroy(p);
}

int main(int argc, char *argv[])
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <test>\n", argv[0]);
        return 2;
    }
    const char *t = argv[1];
    if (!strcmp(t, "wrap")) test_wrap();
    else if (!strcmp(t, "partial")) test_partial();
    else if (!strcmp(t, "blocking")) test_blocking();
    else if (!strcmp(t, "flush")) test_flush();
    else if (!strcmp(t, "underrun")) test_underrun();
    else if (!strcmp(t, "stress")) test_stress(0);
    else if (!strcmp(t, "stress_flush")) test_stress(1);
    else if (!strcmp(t, "gain")) test_gain();
    else if (!strcmp(t, "unity")) test_unity();
    else if (!strcmp(t, "fmt24")) test_fmt24();
    else if (!strcmp(t, "gain24")) test_gain24();
    else {
        fprintf(stderr, "unknown test %s\n", t);
        return 2;
    }
    char name[64];
    snprintf(name, sizeof(name), "audio_pipe.%s", t);
    return check_result(name);
}
