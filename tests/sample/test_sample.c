/* SPDX-License-Identifier: MIT */
/* Host tests for sample_wav.c: WAV header, 16/24-bit, mono/stereo, 48k flag,
 * int16 conversion and the 288-point overview. */
#include "sample_wav.h"

#include <stdio.h>
#include <string.h>

static int checks, failures;

static void check(int cond, const char *what)
{
    checks++;
    if (!cond) {
        failures++;
        printf("FAIL: %s\n", what);
    }
}

typedef struct {
    const uint8_t *data;
    uint32_t len;
    uint32_t pos;
} mem_rd_t;

static int mem_read(void *ctx, void *buf, uint32_t n, uint32_t *got)
{
    mem_rd_t *m = (mem_rd_t *)ctx;
    uint32_t left = m->len - m->pos;
    if (n > left) n = left;
    memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    *got = n;
    return 0;
}

static uint32_t put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    return 2;
}

static uint32_t put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
    return 4;
}

static uint32_t make_wav(uint8_t *out, uint16_t channels, uint16_t bits,
                         uint32_t rate, const uint8_t *samples,
                         uint32_t sample_bytes)
{
    uint32_t block = channels * (bits / 8u);
    uint8_t *p = out;
    memcpy(p, "RIFF", 4); p += 4;
    p += put32(p, 36u + sample_bytes);
    memcpy(p, "WAVE", 4); p += 4;
    memcpy(p, "fmt ", 4); p += 4;
    p += put32(p, 16);
    p += put16(p, 1);
    p += put16(p, channels);
    p += put32(p, rate);
    p += put32(p, rate * block);
    p += put16(p, (uint16_t)block);
    p += put16(p, bits);
    memcpy(p, "data", 4); p += 4;
    p += put32(p, sample_bytes);
    memcpy(p, samples, sample_bytes);
    p += sample_bytes;
    return (uint32_t)(p - out);
}

int main(void)
{
    uint8_t wav[1024];
    uint8_t samples[64];
    int16_t pool[64];
    sample_wav_t w;
    sample_wav_info_t info;

    /* 16-bit stereo 44.1 kHz, 4 frames. */
    uint32_t n = 0;
    n += put16(samples + n, 1000);
    n += put16(samples + n, -1000);
    n += put16(samples + n, 2000);
    n += put16(samples + n, -2000);
    n += put16(samples + n, 3000);
    n += put16(samples + n, -3000);
    n += put16(samples + n, 4000);
    n += put16(samples + n, -4000);
    uint32_t wav_len = make_wav(wav, 2, 16, 44100, samples, n);
    mem_rd_t rd = { wav, wav_len, 0 };
    sample_reader_t r = { mem_read, &rd };
    check(sample_wav_open(&w, r, pool, 64) == 0, "open 16 stereo");
    while (sample_wav_step(&w) > 0) { }
    sample_wav_info(&w, &info);
    check(info.rate == 44100u && info.channels == 2u && info.bits == 16u,
          "16 stereo info");
    check(info.frames == 4u, "16 stereo 4 frames");
    check(pool[0] == 1000 && pool[1] == -1000 && pool[6] == 4000 &&
          pool[7] == -4000, "16 stereo conversion");
    check(info.overview[0][0] == 0 && info.overview[0][1] == 0,
          "overview segment 0 mono mix");
    check(info.flags == 0, "16 stereo no flags");

    /* 24-bit mono 48 kHz, 3 frames: 0x123456, -0x010000, 0x000100. */
    n = 0;
    samples[n++] = 0x56; samples[n++] = 0x34; samples[n++] = 0x12;
    samples[n++] = 0x00; samples[n++] = 0x00; samples[n++] = 0xFF;
    samples[n++] = 0x00; samples[n++] = 0x01; samples[n++] = 0x00;
    wav_len = make_wav(wav, 1, 24, 48000, samples, n);
    rd.data = wav; rd.len = wav_len; rd.pos = 0;
    check(sample_wav_open(&w, r, pool, 64) == 0, "open 24 mono 48k");
    while (sample_wav_step(&w) > 0) { }
    sample_wav_info(&w, &info);
    check(info.channels == 1u && info.bits == 24u && info.rate == 48000u,
          "24 mono 48k info");
    check(info.flags == (SAMPLE_WAV_FLAG_48K | SAMPLE_WAV_FLAG_MONO |
                         SAMPLE_WAV_FLAG_24BIT), "24 mono 48k flags");
    check(pool[0] == 0x1234 && pool[1] == 0x1234, "24-bit mono duplicate");
    check(pool[2] == (int16_t)0xFF00 && pool[4] == 0x0001,
          "24-bit sign extension");

    /* 16-bit mono 44.1: duplicate to both channels. */
    n = 0;
    n += put16(samples + n, 123);
    n += put16(samples + n, -456);
    wav_len = make_wav(wav, 1, 16, 44100, samples, n);
    rd.data = wav; rd.len = wav_len; rd.pos = 0;
    check(sample_wav_open(&w, r, pool, 64) == 0, "open 16 mono");
    while (sample_wav_step(&w) > 0) { }
    sample_wav_info(&w, &info);
    check(info.flags == SAMPLE_WAV_FLAG_MONO, "16 mono flag");
    check(pool[0] == 123 && pool[1] == 123 && pool[2] == -456 &&
          pool[3] == -456, "16 mono duplicate");

    /* 8-bit is unsupported. */
    wav_len = make_wav(wav, 1, 8, 44100, samples, 2);
    rd.data = wav; rd.len = wav_len; rd.pos = 0;
    check(sample_wav_open(&w, r, pool, 64) == -1, "8-bit rejected");

    /* Odd-sized fmt chunk (17 bytes + 1 RIFF pad byte) must still align data. */
    {
        uint8_t *p = wav;
        memcpy(p, "RIFF", 4); p += 4;
        p += put32(p, 42u);
        memcpy(p, "WAVE", 4); p += 4;
        memcpy(p, "fmt ", 4); p += 4;
        p += put32(p, 17u);
        p += put16(p, 1);
        p += put16(p, 1);
        p += put32(p, 44100);
        p += put32(p, 88200);
        p += put16(p, 2);
        p += put16(p, 16);
        *p++ = 0; /* 17th byte */
        *p++ = 0; /* RIFF pad byte */
        memcpy(p, "data", 4); p += 4;
        p += put32(p, 4u);
        p += put16(p, 555);
        p += put16(p, (uint16_t)-777);
        rd.data = wav; rd.len = (uint32_t)(p - wav); rd.pos = 0;
        check(sample_wav_open(&w, r, pool, 64) == 0, "odd fmt open");
        while (sample_wav_step(&w) > 0) { }
        sample_wav_info(&w, &info);
        check(info.frames == 2u && pool[0] == 555 && pool[2] == -777,
              "odd fmt data aligned");
    }

    /* Unknown chunk with size 0xFFFFFFFF must fail instead of wrapping to 0. */
    {
        uint8_t *p = wav;
        memcpy(p, "RIFF", 4); p += 4;
        p += put32(p, 36u);
        memcpy(p, "WAVE", 4); p += 4;
        memcpy(p, "JUNK", 4); p += 4;
        p += put32(p, 0xFFFFFFFFu);
        memcpy(p, "data", 4); p += 4;
        p += put32(p, 4u);
        rd.data = wav; rd.len = (uint32_t)(p - wav); rd.pos = 0;
        check(sample_wav_open(&w, r, pool, 64) == -1, "0xFFFFFFFF chunk rejected");
    }

    printf("sample-wav-test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
