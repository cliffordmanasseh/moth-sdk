/* SPDX-License-Identifier: MIT */
/* play-sim: ALSA audio shim for hal_audio_start().
 *
 * The board driver runs I2S0 + eDMA + the SGTL5000.  The simulator feeds the
 * app's callback from an ALSA PCM at the same 44.1 kHz / 128-frame block, so
 * the app's audio code sees the board contract without touching the codec.
 */
#include "sim.h"
#include "play_hal.h"
#include "hal_debug.h"
#include <alsa/asoundlib.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

volatile uint32_t hal_audio_irq_count;
volatile uint32_t hal_audio_cb_count;
volatile uint32_t hal_audio_underruns;
volatile uint32_t hal_audio_cb_cycles_last;
volatile uint32_t hal_audio_cb_cycles_max;
volatile uint32_t hal_audio_cb_cycles_min = 0xFFFFFFFFu;
volatile uint32_t hal_audio_cb_cycles_sum;
volatile uint32_t hal_audio_convert_cycles_last;
volatile uint32_t hal_audio_convert_cycles_max;
volatile uint32_t hal_audio_convert_cycles_min = 0xFFFFFFFFu;
volatile uint32_t hal_audio_convert_cycles_sum;
volatile uint32_t hal_audio_isr_cycles_last;
volatile uint32_t hal_audio_isr_cycles_max;
volatile uint32_t hal_audio_isr_cycles_min = 0xFFFFFFFFu;
volatile uint32_t hal_audio_isr_cycles_sum;
volatile uint32_t hal_audio_codec_id;
volatile uint32_t hal_audio_codec_rc;
volatile uint32_t hal_audio_buffer_addr;

static hal_audio_cb callback;
static snd_pcm_t *pcm;
static pthread_t thread;
static volatile int running;

static pthread_mutex_t wav_mu = PTHREAD_MUTEX_INITIALIZER;
static FILE *wav_fp;
static uint32_t wav_bytes;

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void wav_finalize_locked(void)
{
    if (!wav_fp) return;
    uint8_t sz[4];
    if (fseek(wav_fp, 4, SEEK_SET) == 0) {
        write_le32(sz, wav_bytes + 36u);
        (void)fwrite(sz, 1, 4, wav_fp);
    }
    if (fseek(wav_fp, 40, SEEK_SET) == 0) {
        write_le32(sz, wav_bytes);
        (void)fwrite(sz, 1, 4, wav_fp);
    }
    fclose(wav_fp);
    wav_fp = 0;
}

int sim_audio_record(const char *path)
{
    if (!path) return -1;
    pthread_mutex_lock(&wav_mu);
    wav_finalize_locked();
    FILE *f = fopen(path, "wb");
    if (!f) {
        pthread_mutex_unlock(&wav_mu);
        fprintf(stderr, "play-sim: cannot open WAV %s\n", path);
        return -1;
    }
    uint8_t hdr[44] = {
        'R','I','F','F', 0,0,0,0, 'W','A','V','E',
        'f','m','t',' ', 16,0,0,0, 1,0, 2,0,
        0,0,0,0, 0,0,0,0, 4,0, 16,0,
        'd','a','t','a', 0,0,0,0
    };
    write_le32(hdr + 24, HAL_SAMPLE_RATE);
    write_le32(hdr + 28, HAL_SAMPLE_RATE * 4u);
    if (fwrite(hdr, 1, sizeof hdr, f) != sizeof hdr) {
        fclose(f);
        pthread_mutex_unlock(&wav_mu);
        fprintf(stderr, "play-sim: failed writing WAV header to %s\n", path);
        return -1;
    }
    wav_fp = f;
    wav_bytes = 0;
    pthread_mutex_unlock(&wav_mu);
    return 0;
}

void sim_audio_stop_record(void)
{
    pthread_mutex_lock(&wav_mu);
    wav_finalize_locked();
    pthread_mutex_unlock(&wav_mu);
}

static void *audio_thread(void *arg)
{
    (void)arg;
    float l[HAL_BLOCK_FRAMES], r[HAL_BLOCK_FRAMES];
    int16_t buf[HAL_BLOCK_FRAMES * 2];

    while (running) {
        if (callback) callback(l, r, HAL_BLOCK_FRAMES);
        else memset(l, 0, sizeof l), memset(r, 0, sizeof r);

        for (size_t i = 0; i < HAL_BLOCK_FRAMES; i++) {
            float lf = l[i] * 32767.0f, rf = r[i] * 32767.0f;
            int a = (int)lf, b = (int)rf;
            if (a > 32767) a = 32767;
            if (a < -32768) a = -32768;
            if (b > 32767) b = 32767;
            if (b < -32768) b = -32768;
            buf[i * 2 + 0] = (int16_t)a;
            buf[i * 2 + 1] = (int16_t)b;
        }

        pthread_mutex_lock(&wav_mu);
        if (wav_fp) {
            size_t n = fwrite(buf, sizeof(int16_t), HAL_BLOCK_FRAMES * 2, wav_fp);
            wav_bytes += (uint32_t)(n * sizeof(int16_t));
            if (n != HAL_BLOCK_FRAMES * 2) wav_finalize_locked();
        }
        pthread_mutex_unlock(&wav_mu);

        if (pcm) {
            snd_pcm_sframes_t n = snd_pcm_writei(pcm, buf, HAL_BLOCK_FRAMES);
            if (n < 0) snd_pcm_recover(pcm, (int)n, 1);
        } else {
            /* No ALSA device: pace the callback to one block period
             * (128 frames at 44.1 kHz = 2902 us) instead of spinning. */
            sim_sleep_us((uint32_t)(HAL_BLOCK_FRAMES * 1000000u / HAL_SAMPLE_RATE));
        }
        hal_audio_cb_count++;
        hal_audio_irq_count++;
    }
    return 0;
}

void hal_audio_start(hal_audio_cb cb)
{
    callback = cb;
    hal_audio_cb_count = 0;
    hal_audio_irq_count = 0;
    hal_audio_underruns = 0;
    hal_audio_codec_id = 0xA011u;   /* SGTL5000 CHIP_ID */
    hal_audio_codec_rc = 0;

    if (snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0) < 0) {
        pcm = 0;
    } else if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE,
                                  SND_PCM_ACCESS_RW_INTERLEAVED, 2,
                                  HAL_SAMPLE_RATE, 1, 100000) < 0) {
        snd_pcm_close(pcm);
        pcm = 0;
    }

    running = 1;
    pthread_create(&thread, 0, audio_thread, 0);
}

void hal_audio_amp(int on) { (void)on; }
void hal_audio_path(uint16_t sss) { (void)sss; }
uint32_t hal_audio_load(void) { return 0; }
uint32_t hal_audio_load_avg(void) { return 0; }
uint32_t hal_audio_load_min(void) { return 0; }
void hal_audio_reset_stats(void) { }

/* Output-stage controls.  The simulator has no SGTL5000, so the
 * gain/mute/select calls are accepted and forgotten. */
void hal_audio_output_set_db(float db) { (void)db; }
void hal_audio_output_mute(int mute) { (void)mute; }
void hal_audio_output_select(uint32_t mask) { (void)mask; }
uint32_t hal_audio_output_gain_q15(void) { return 0; }
float hal_audio_output_db(void) { return 0.0f; }
