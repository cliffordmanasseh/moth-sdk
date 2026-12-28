/* SPDX-License-Identifier: MIT */
/* libplay: sample_wav -- RIFF/WAVE PCM -> interleaved int16 stereo.
 * Rules: pure parser; 48 kHz flagged, not resampled
 * Public API: sample_wav_open/step/info
 *
 * Supported: PCM 16/24-bit, mono/stereo, 44.1/48 kHz.  48 kHz is loaded at
 * its native rate and flagged (SAMPLE_WAV_FLAG_48K); the caller must
 * resample or pitch-shift it.  The overview is 288 int8 (min,max) pairs of
 * the mono mix, one pair per segment.
 */
#include "sample_wav.h"

#include <string.h>

#define WAVE_FORMAT_PCM 1u

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int read_exact(sample_wav_t *w, void *buf, uint32_t n)
{
    uint8_t *p = (uint8_t *)buf;
    while (n != 0) {
        uint32_t got = 0;
        if (w->rd.read == 0)
            return -1;
        if (w->rd.read(w->rd.ctx, p, n, &got) != 0 || got == 0 || got > n)
            return -1;
        p += got;
        n -= got;
    }
    return 0;
}

static int skip_bytes(sample_wav_t *w, uint32_t n)
{
    uint8_t tmp[64];
    while (n != 0) {
        uint32_t k = n < sizeof tmp ? n : (uint32_t)sizeof tmp;
        if (read_exact(w, tmp, k) != 0)
            return -1;
        n -= k;
    }
    return 0;
}

int sample_wav_open(sample_wav_t *w, sample_reader_t rd,
                    int16_t *pool, uint32_t pool_cap_frames)
{
    if (w == 0 || rd.read == 0 || pool == 0 || pool_cap_frames == 0)
        return -1;

    memset(w, 0, sizeof *w);
    w->rd = rd;
    w->pool = pool;
    w->pool_cap_frames = pool_cap_frames;

    uint8_t riff[12];
    if (read_exact(w, riff, sizeof riff) != 0)
        return -1;
    if (memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0)
        return -1;

    uint8_t fmt[40];
    uint32_t fmt_len = 0;
    uint32_t have_fmt = 0;

    for (;;) {
        uint8_t ch[8];
        if (read_exact(w, ch, sizeof ch) != 0)
            return -1;
        uint32_t size = rd32(ch + 4);

        if (memcmp(ch, "fmt ", 4) == 0) {
            uint32_t n = size < sizeof fmt ? size : (uint32_t)sizeof fmt;
            if (read_exact(w, fmt, n) != 0)
                return -1;
            fmt_len = n;
            if (size > n && skip_bytes(w, size - n) != 0)
                return -1;
            if ((size & 1u) && skip_bytes(w, 1u) != 0)
                return -1;
            have_fmt = 1;
        } else if (memcmp(ch, "data", 4) == 0) {
            if (!have_fmt || fmt_len < 16)
                return -1;
            w->data_left = size;
            break;
        } else {
            if (skip_bytes(w, size) != 0)
                return -1;
            if ((size & 1u) && skip_bytes(w, 1u) != 0)
                return -1;
        }
    }

    uint16_t format = rd16(fmt + 0);
    w->channels = rd16(fmt + 2);
    w->rate = rd32(fmt + 4);
    w->block_align = rd16(fmt + 12);
    w->bits = rd16(fmt + 14);

    if (format != WAVE_FORMAT_PCM)
        return -1;
    if (w->channels != 1 && w->channels != 2)
        return -1;
    if (w->bits != 16 && w->bits != 24)
        return -1;
    if (w->rate != 44100u && w->rate != 48000u)
        return -1;

    w->bytes_per_sample = w->bits / 8u;
    if (w->block_align == 0)
        w->block_align = (uint16_t)(w->channels * w->bytes_per_sample);
    if (w->block_align != w->channels * w->bytes_per_sample)
        return -1;

    w->total_frames = w->block_align ? w->data_left / w->block_align : 0;
    w->segment_frames = (w->total_frames + SAMPLE_WAV_POINTS - 1u) /
                        SAMPLE_WAV_POINTS;
    if (w->segment_frames == 0)
        w->segment_frames = 1;
    w->segment = 0;
    w->ov_min = 0x7FFFFFFF;
    w->ov_max = (int32_t)0x80000000u;

    w->flags = 0;
    if (w->rate == 48000u) w->flags |= SAMPLE_WAV_FLAG_48K;
    if (w->channels == 1) w->flags |= SAMPLE_WAV_FLAG_MONO;
    if (w->bits == 24) w->flags |= SAMPLE_WAV_FLAG_24BIT;

    w->open = 1;
    return 0;
}

static void overview_put(sample_wav_t *w, uint32_t seg, int32_t mn, int32_t mx)
{
    if (seg >= SAMPLE_WAV_POINTS)
        return;
    if (mn > mx) {
        mn = 0;
        mx = 0;
    }
    w->overview[seg][0] = (int8_t)(mn >> 8);
    w->overview[seg][1] = (int8_t)(mx >> 8);
}

static void overview_point(sample_wav_t *w, uint32_t frame, int16_t l, int16_t r)
{
    uint32_t seg = frame / w->segment_frames;
    if (seg >= SAMPLE_WAV_POINTS)
        seg = SAMPLE_WAV_POINTS - 1;
    if (seg != w->segment) {
        overview_put(w, w->segment, w->ov_min, w->ov_max);
        w->segment = seg;
        w->ov_min = 0x7FFFFFFF;
        w->ov_max = (int32_t)0x80000000u;
    }
    int32_t m = ((int32_t)l + (int32_t)r) / 2;
    if (m < w->ov_min) w->ov_min = m;
    if (m > w->ov_max) w->ov_max = m;
}

static int16_t decode_sample(sample_wav_t *w, const uint8_t **pp)
{
    const uint8_t *p = *pp;
    int16_t v;
    if (w->bits == 16) {
        v = (int16_t)rd16(p);
        p += 2;
    } else {
        int32_t s = (int32_t)((uint32_t)p[0] |
                              ((uint32_t)p[1] << 8) |
                              ((uint32_t)p[2] << 16));
        if (s & 0x00800000) s |= (int32_t)0xFF000000u;
        v = (int16_t)(s >> 8);
        p += 3;
    }
    *pp = p;
    return v;
}

int sample_wav_step(sample_wav_t *w)
{
    if (w == 0 || !w->open || w->error)
        return -1;
    if (w->data_left == 0 || w->loaded_frames >= w->pool_cap_frames) {
        if (w->loaded_frames >= w->pool_cap_frames &&
            w->loaded_frames < w->total_frames)
            w->flags |= SAMPLE_WAV_FLAG_TRUNCATED;
        return 0;
    }

    uint32_t want = w->data_left < sizeof w->buf ? w->data_left
                                                 : (uint32_t)sizeof w->buf;
    want -= want % w->block_align;
    if (want == 0) {
        /* The tail is shorter than one frame; ignore it. */
        w->data_left = 0;
        return 0;
    }
    if (read_exact(w, w->buf, want) != 0) {
        w->error = 1;
        return -1;
    }
    w->data_left -= want;

    uint32_t frames = want / w->block_align;
    const uint8_t *p = w->buf;
    for (uint32_t f = 0; f < frames; f++) {
        int16_t l, r;
        if (w->channels == 1) {
            l = decode_sample(w, &p);
            r = l;
        } else {
            l = decode_sample(w, &p);
            r = decode_sample(w, &p);
        }
        if (w->loaded_frames >= w->pool_cap_frames) {
            w->flags |= SAMPLE_WAV_FLAG_TRUNCATED;
            return 0;
        }
        w->pool[w->loaded_frames * 2u + 0u] = l;
        w->pool[w->loaded_frames * 2u + 1u] = r;
        overview_point(w, w->loaded_frames, l, r);
        w->loaded_frames++;
    }
    return (w->data_left != 0 && w->loaded_frames < w->pool_cap_frames) ? 1 : 0;
}

void sample_wav_info(const sample_wav_t *w, sample_wav_info_t *out)
{
    if (out == 0)
        return;
    memset(out, 0, sizeof *out);
    if (w == 0)
        return;
    out->rate = w->rate;
    out->channels = w->channels;
    out->bits = w->bits;
    out->frames = w->loaded_frames;
    out->total_frames = w->total_frames;
    out->flags = w->flags;
    memcpy(out->overview, w->overview, sizeof out->overview);
    if (w->open && w->loaded_frames != 0) {
        uint32_t seg = w->segment;
        if (seg < SAMPLE_WAV_POINTS) {
            int32_t mn = w->ov_min;
            int32_t mx = w->ov_max;
            if (mn > mx) { mn = 0; mx = 0; }
            out->overview[seg][0] = (int8_t)(mn >> 8);
            out->overview[seg][1] = (int8_t)(mx >> 8);
        }
    }
}
