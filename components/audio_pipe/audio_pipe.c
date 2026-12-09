/*
 * audio_pipe: single-writer / single-reader PCM ring with read-side gain.
 *
 * The write and read positions are free-running frame counters (modulo
 * 2^32); fill = w - r. Only the writer advances w, only the reader and
 * flush advance r, always under the lock. The writer copies into the free
 * region [w, r + cap) without holding the lock: neither the reader nor
 * flush touch that region, and flush only moves r up to w.
 *
 * The reader copies out without holding the lock too, so the lock is only
 * ever held for a few index updates; the reader (a real-time task) then
 * never waits for a lower-priority task that was preempted while holding it.
 * A flush during the copy is detected by a flush counter: the frames it
 * discarded are not taken from the ring a second time (they would be counted
 * twice and played anyway), and the reader returns silence for them.
 */

#include <stdlib.h>
#include <string.h>

#include "audio_pipe.h"
#include "audio_pipe_port.h"

/* Gain ramp state is Q15 gain with 15 more fractional bits. */
#define GAIN_FRAC_BITS 15

struct audio_pipe {
    ap_port_t *port;
    uint8_t *ring;
    uint32_t cap;
    bool ring_words;       /* ring takes 32-bit accesses only (see ring_put) */
    uint32_t rate;
    uint8_t bits;          /* 16: int16_t samples; 24: int32_t samples holding 24-bit values */
    uint8_t frame_bytes;   /* 4 or 8 */

    /* protected by the lock */
    uint32_t w;
    uint32_t r;
    bool flowing;          /* the writer is delivering a stream: short reads are underruns */
    bool in_gap;           /* inside a run of short reads */
    uint32_t gain;         /* requested gain, Q15 */
    bool mute;
    uint32_t flushes;      /* incremented by every flush */
    audio_pipe_stats_t st;

    /* reader only */
    uint32_t ramp_target;  /* Q15 */
    int32_t gain_fx;       /* current gain, Q15 << GAIN_FRAC_BITS */
    int32_t step_fx;
    uint32_t ramp_left;
};

audio_pipe_t *audio_pipe_create(uint32_t capacity_frames)
{
    return audio_pipe_create_fmt(capacity_frames, AUDIO_PIPE_RATE, 16);
}

audio_pipe_t *audio_pipe_create_fmt(uint32_t capacity_frames, uint32_t rate, unsigned bits)
{
    if (capacity_frames == 0 || capacity_frames > (UINT32_MAX >> 4) || rate == 0 || (bits != 16 && bits != 24)) {
        return NULL;
    }
    audio_pipe_t *p = calloc(1, sizeof(*p));
    if (p == NULL) {
        return NULL;
    }
    p->rate = rate;
    p->bits = (uint8_t)bits;
    p->frame_bytes = (uint8_t)audio_pipe_frame_bytes_for(bits);
    p->port = ap_port_create();
    p->ring = ap_port_ring_alloc((size_t)capacity_frames * p->frame_bytes, &p->ring_words);
    if (p->port == NULL || p->ring == NULL) {
        audio_pipe_destroy(p);
        return NULL;
    }
    p->cap = capacity_frames;
    p->gain = AUDIO_PIPE_GAIN_UNITY;
    p->ramp_target = AUDIO_PIPE_GAIN_UNITY;
    p->gain_fx = (int32_t)(AUDIO_PIPE_GAIN_UNITY << GAIN_FRAC_BITS);
    p->st.capacity = capacity_frames;
    return p;
}

void audio_pipe_destroy(audio_pipe_t *p)
{
    if (p == NULL) {
        return;
    }
    if (p->ring != NULL) {
        ap_port_ring_free(p->ring);
    }
    ap_port_destroy(p->port);
    free(p);
}

/* Ring copies in 32-bit words: a frame is one word (16-bit) or two (24-bit). */
typedef uint32_t __attribute__((may_alias)) ring_word_t;

/* Word copies for a ring that takes 32-bit accesses only. The ring side is
 * volatile so the compiler cannot turn the loop into a memcpy call, which may
 * access single bytes. The caller's buffer may be unaligned. */
static void words_in(void *ring, const void *src, uint32_t n)
{
    volatile ring_word_t *d = (volatile ring_word_t *)ring;
    if (((uintptr_t)src & 3u) == 0) {
        const ring_word_t *s = (const ring_word_t *)src;
        for (uint32_t i = 0; i < n; i++) {
            d[i] = s[i];
        }
    } else {
        const uint8_t *s = (const uint8_t *)src;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t v;
            memcpy(&v, s + 4u * i, 4);
            d[i] = v;
        }
    }
}

static void words_out(void *dst, const void *ring, uint32_t n)
{
    const volatile ring_word_t *s = (const volatile ring_word_t *)ring;
    if (((uintptr_t)dst & 3u) == 0) {
        ring_word_t *d = (ring_word_t *)dst;
        for (uint32_t i = 0; i < n; i++) {
            d[i] = s[i];
        }
    } else {
        uint8_t *d = (uint8_t *)dst;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t v = s[i];
            memcpy(d + 4u * i, &v, 4);
        }
    }
}

static void put_frames(const audio_pipe_t *p, uint8_t *ring, const void *src, uint32_t n)
{
    if (p->ring_words) {
        words_in(ring, src, n * (p->frame_bytes / 4u));
    } else {
        memcpy(ring, src, (size_t)n * p->frame_bytes);
    }
}

static void get_frames(const audio_pipe_t *p, void *dst, const uint8_t *ring, uint32_t n)
{
    if (p->ring_words) {
        words_out(dst, ring, n * (p->frame_bytes / 4u));
    } else {
        memcpy(dst, ring, (size_t)n * p->frame_bytes);
    }
}

/* Copy n frames in the pipe's format into the ring at frame counter pos, wrapping. */
static void ring_put_native(audio_pipe_t *p, uint32_t pos, const uint8_t *src, uint32_t n)
{
    uint32_t at = pos % p->cap;
    uint32_t first = p->cap - at < n ? p->cap - at : n;

    put_frames(p, p->ring + (size_t)at * p->frame_bytes, src, first);
    if (n > first) {
        put_frames(p, p->ring, src + (size_t)first * p->frame_bytes, n - first);
    }
}

static void ring_get(const audio_pipe_t *p, uint32_t pos, void *dst, uint32_t n)
{
    uint32_t at = pos % p->cap;
    uint32_t first = p->cap - at < n ? p->cap - at : n;

    get_frames(p, dst, p->ring + (size_t)at * p->frame_bytes, first);
    if (n > first) {
        get_frames(p, (uint8_t *)dst + (size_t)first * p->frame_bytes, p->ring, n - first);
    }
}

static size_t src_frame_bytes(audio_pipe_src_t src)
{
    switch (src) {
    case AUDIO_PIPE_SRC_S16:        return 4;
    case AUDIO_PIPE_SRC_S24_PACKED: return 6;
    case AUDIO_PIPE_SRC_S24_32:     return 8;
    }
    return 0;
}

static int32_t s24_packed(const uint8_t *b)
{
    return (int32_t)((uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)(int8_t)b[2] << 16));
}

/* 24 -> 16 bits: nearest value, saturated at the top (same rule as the codec's reduction). */
static int16_t s24_to_s16(int32_t v)
{
    v = (v + 128) >> 8;
    return (int16_t)(v > INT16_MAX ? INT16_MAX : v);
}

/* Frames converted per step into a stack buffer before they go into the ring. */
#define CONVERT_FRAMES 32u

/* Convert n frames (n <= CONVERT_FRAMES) of src into the pipe's format. */
static void convert(const audio_pipe_t *p, audio_pipe_src_t src, const uint8_t *in, uint32_t n, void *out)
{
    const uint32_t samples = n * AUDIO_PIPE_CHANNELS;
    if (p->bits == 24) {
        int32_t *o = (int32_t *)out;
        for (uint32_t i = 0; i < samples; i++) {
            if (src == AUDIO_PIPE_SRC_S16) {
                int16_t v;
                memcpy(&v, in + 2u * i, 2);
                o[i] = (int32_t)v * 256;
            } else {
                o[i] = s24_packed(in + 3u * i);
            }
        }
    } else {
        int16_t *o = (int16_t *)out;
        for (uint32_t i = 0; i < samples; i++) {
            int32_t v;
            if (src == AUDIO_PIPE_SRC_S24_32) {
                memcpy(&v, in + 4u * i, 4);
            } else {
                v = s24_packed(in + 3u * i);
            }
            o[i] = s24_to_s16(v);
        }
    }
}

/* Copy n frames from src (any source format) into the ring at frame counter pos. */
static void ring_put(audio_pipe_t *p, uint32_t pos, audio_pipe_src_t src, const uint8_t *in, uint32_t n)
{
    if ((src == AUDIO_PIPE_SRC_S16 && p->bits == 16) || (src == AUDIO_PIPE_SRC_S24_32 && p->bits == 24)) {
        ring_put_native(p, pos, in, n);
        return;
    }
    int32_t buf[CONVERT_FRAMES * AUDIO_PIPE_CHANNELS];
    const size_t in_fb = src_frame_bytes(src);
    while (n > 0) {
        uint32_t k = n < CONVERT_FRAMES ? n : CONVERT_FRAMES;
        convert(p, src, in, k, buf);
        ring_put_native(p, pos, (const uint8_t *)buf, k);
        pos += k;
        in += (size_t)k * in_fb;
        n -= k;
    }
}

size_t audio_pipe_write(audio_pipe_t *p, const int16_t *pcm, size_t frames, uint32_t timeout_ms)
{
    return audio_pipe_write_fmt(p, pcm, AUDIO_PIPE_SRC_S16, frames, timeout_ms);
}

size_t audio_pipe_write_fmt(audio_pipe_t *p, const void *pcm, audio_pipe_src_t src, size_t frames,
                            uint32_t timeout_ms)
{
    const size_t in_fb = src_frame_bytes(src);
    if (in_fb == 0) {
        return 0;
    }
    size_t done = 0;
    uint64_t start = (timeout_ms != 0 && timeout_ms != AUDIO_PIPE_WAIT_FOREVER) ? ap_port_now_ms() : 0;

    while (done < frames) {
        ap_port_lock(p->port);
        uint32_t w = p->w;
        uint32_t space = p->cap - (w - p->r);
        ap_port_unlock(p->port);

        if (space == 0) {
            uint32_t wait_ms = AUDIO_PIPE_WAIT_FOREVER;
            if (timeout_ms == 0) {
                break;
            }
            if (timeout_ms != AUDIO_PIPE_WAIT_FOREVER) {
                uint64_t elapsed = ap_port_now_ms() - start;
                if (elapsed >= timeout_ms) {
                    break;
                }
                wait_ms = (uint32_t)(timeout_ms - elapsed);
            }
            ap_port_wait(p->port, wait_ms);
            continue;
        }

        uint32_t n = (frames - done) < space ? (uint32_t)(frames - done) : space;
        ring_put(p, w, src, (const uint8_t *)pcm + done * in_fb, n);

        ap_port_lock(p->port);
        p->w = w + n;
        uint32_t fill = p->w - p->r;
        if (fill > p->st.peak_fill) {
            p->st.peak_fill = fill;
        }
        p->st.frames_in += n;
        p->flowing = true;
        ap_port_unlock(p->port);
        done += n;
    }

    if (done < frames) {
        ap_port_lock(p->port);
        p->st.write_timeouts++;
        ap_port_unlock(p->port);
    }
    return done;
}

/* Q15 gain on one sample, rounded to nearest. 24-bit samples need 39 bits. */
static inline int16_t gain16(int16_t v, int32_t g)
{
    return (int16_t)(((int32_t)v * g + (1 << 14)) >> 15);
}

static inline int32_t gain24(int32_t v, int32_t g)
{
    return (int32_t)(((int64_t)v * g + (1 << 14)) >> 15);
}

static void apply_gain(audio_pipe_t *p, void *buf, size_t frames, uint32_t target)
{
    int16_t *s16 = (int16_t *)buf;
    int32_t *s24 = (int32_t *)buf;
    const bool wide = p->bits == 24;

    if (target != p->ramp_target) {
        int32_t to = (int32_t)(target << GAIN_FRAC_BITS);
        p->ramp_target = target;
        p->ramp_left = AUDIO_PIPE_RAMP_FRAMES;
        p->step_fx = (to - p->gain_fx) / (int32_t)AUDIO_PIPE_RAMP_FRAMES;
    }

    size_t i = 0;
    while (i < frames && p->ramp_left > 0) {
        p->gain_fx += p->step_fx;
        if (--p->ramp_left == 0) {
            p->gain_fx = (int32_t)(p->ramp_target << GAIN_FRAC_BITS);
        }
        int32_t g = p->gain_fx >> GAIN_FRAC_BITS;
        if (wide) {
            s24[2 * i] = gain24(s24[2 * i], g);
            s24[2 * i + 1] = gain24(s24[2 * i + 1], g);
        } else {
            s16[2 * i] = gain16(s16[2 * i], g);
            s16[2 * i + 1] = gain16(s16[2 * i + 1], g);
        }
        i++;
    }
    if (i == frames) {
        return;
    }

    /* Steady gain for the rest. Unity leaves the samples untouched. */
    uint32_t g = p->ramp_target;
    if (g == AUDIO_PIPE_GAIN_UNITY) {
        return;
    }
    if (g == 0) {
        memset((uint8_t *)buf + i * p->frame_bytes, 0, (frames - i) * p->frame_bytes);
        return;
    }
    if (wide) {
        for (size_t k = 2 * i; k < 2 * frames; k++) {
            s24[k] = gain24(s24[k], (int32_t)g);
        }
    } else {
        for (size_t k = 2 * i; k < 2 * frames; k++) {
            s16[k] = gain16(s16[k], (int32_t)g);
        }
    }
}

size_t audio_pipe_read(audio_pipe_t *p, void *pcm, size_t frames)
{
    ap_port_lock(p->port);
    uint32_t avail = p->w - p->r;
    uint32_t n = frames < avail ? (uint32_t)frames : avail;
    uint32_t r = p->r;
    uint32_t flushes = p->flushes;
    ap_port_unlock(p->port);

    /* [r, r + n) is filled and only this reader or a flush moves r past it. */
    if (n > 0) {
        ring_get(p, r, pcm, n);
    }

    ap_port_lock(p->port);
    if (p->flushes != flushes) {
        /* Flushed while copying: those frames are gone (and accounted as flushed). */
        n = 0;
    } else if (n > 0) {
        p->r += n;
        p->st.frames_out += n;
    }
    if (n < frames) {
        if (p->flowing) {
            p->st.underrun_frames += frames - n;
            if (!p->in_gap) {
                p->st.underruns++;
                p->in_gap = true;
            }
        }
    } else {
        p->in_gap = false;
    }
    uint32_t target = p->mute ? 0 : p->gain;
    ap_port_unlock(p->port);

    if (n > 0) {
        ap_port_signal(p->port);
    }
    if (n < frames) {
        memset((uint8_t *)pcm + (size_t)n * p->frame_bytes, 0, (frames - n) * p->frame_bytes);
    }
    apply_gain(p, pcm, frames, target);
    return n;
}

size_t audio_pipe_flush(audio_pipe_t *p)
{
    ap_port_lock(p->port);
    uint32_t n = p->w - p->r;
    p->r = p->w;
    p->flushes++;
    p->st.frames_flushed += n;
    p->flowing = false;
    p->in_gap = false;
    ap_port_unlock(p->port);
    ap_port_signal(p->port);
    return n;
}

void audio_pipe_end_of_stream(audio_pipe_t *p)
{
    ap_port_lock(p->port);
    p->flowing = false;
    p->in_gap = false;
    ap_port_unlock(p->port);
}

uint32_t audio_pipe_fill(audio_pipe_t *p)
{
    ap_port_lock(p->port);
    uint32_t fill = p->w - p->r;
    ap_port_unlock(p->port);
    return fill;
}

void audio_pipe_set_gain(audio_pipe_t *p, uint32_t gain_q15)
{
    if (gain_q15 > AUDIO_PIPE_GAIN_UNITY) {
        gain_q15 = AUDIO_PIPE_GAIN_UNITY;
    }
    ap_port_lock(p->port);
    p->gain = gain_q15;
    ap_port_unlock(p->port);
}

void audio_pipe_set_mute(audio_pipe_t *p, bool mute)
{
    ap_port_lock(p->port);
    p->mute = mute;
    ap_port_unlock(p->port);
}

void audio_pipe_get_stats(audio_pipe_t *p, audio_pipe_stats_t *st, bool reset_peak)
{
    ap_port_lock(p->port);
    *st = p->st;
    st->fill = p->w - p->r;
    if (reset_peak) {
        p->st.peak_fill = st->fill;
    }
    ap_port_unlock(p->port);
}

uint32_t audio_pipe_rate(const audio_pipe_t *p)
{
    return p->rate;
}

unsigned audio_pipe_bits(const audio_pipe_t *p)
{
    return p->bits;
}

size_t audio_pipe_frame_bytes(const audio_pipe_t *p)
{
    return p->frame_bytes;
}
