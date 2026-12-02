/* SPDX-License-Identifier: MIT */
/* libplay: sample_wav
 *
 * Rules: pure C; caller provides the read callback and the SDRAM pool
 * Public API: sample_wav_open(), sample_wav_step(), sample_wav_info()
 */
#pragma once

#include <stdint.h>

#define SAMPLE_WAV_POINTS 288

#define SAMPLE_WAV_FLAG_48K       0x01u   /* native 48 kHz, not resampled */
#define SAMPLE_WAV_FLAG_MONO      0x02u
#define SAMPLE_WAV_FLAG_24BIT     0x04u
#define SAMPLE_WAV_FLAG_TRUNCATED 0x08u

typedef struct {
    int (*read)(void *ctx, void *buf, uint32_t n, uint32_t *got);
    void *ctx;
} sample_reader_t;

typedef struct {
    uint32_t rate;
    uint16_t channels;
    uint16_t bits;
    uint32_t frames;          /* frames actually loaded */
    uint32_t total_frames;    /* frames in the data chunk */
    uint32_t flags;
    int8_t   overview[SAMPLE_WAV_POINTS][2];  /* min,max per segment */
} sample_wav_info_t;

typedef struct {
    sample_reader_t rd;
    int16_t *pool;            /* interleaved stereo, caller-owned SDRAM */
    uint32_t pool_cap_frames;
    uint32_t rate;
    uint16_t channels;
    uint16_t bits;
    uint32_t bytes_per_sample;
    uint32_t block_align;
    uint32_t total_frames;
    uint32_t loaded_frames;
    uint32_t data_left;
    uint32_t flags;
    uint8_t  hdr[64];
    uint8_t  buf[512];
    uint32_t buf_len, buf_pos;
    uint8_t  sample[3];
    uint32_t sample_len;
    uint32_t segment_frames;
    uint32_t segment;
    int32_t  ov_min, ov_max;
    int8_t   overview[SAMPLE_WAV_POINTS][2];
    uint8_t  open;
    uint8_t  error;
} sample_wav_t;

/* 0 on success, -1 for an unsupported/malformed WAV. */
int  sample_wav_open(sample_wav_t *w, sample_reader_t rd,
                     int16_t *pool, uint32_t pool_cap_frames);

/* Decode the next chunk of the data section.  Returns 1 while more data
 * remains, 0 when the data chunk is exhausted, -1 on a read error. */
int  sample_wav_step(sample_wav_t *w);

/* Finish the overview and return the decoded metadata. */
void sample_wav_info(const sample_wav_t *w, sample_wav_info_t *out);
