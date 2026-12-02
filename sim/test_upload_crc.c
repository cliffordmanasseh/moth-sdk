/* SPDX-License-Identifier: MIT */
/* test_upload_crc.c -- host test for the self-checking RAM_G upload.
 *
 * Build/run with the bt8xxemu backend:
 *
 *   make SIM_EVE=bt8xxemu EVE_EMU_ROOT=<dir> sim-upload-test
 *
 * The backend flips one byte after the fast upload (and optionally after the
 * slow retry).  hal_display_upload_ramg() must notice the RAM_G readback CRC
 * mismatch, retry once through the slow path, and leave the correct bytes in
 * RAM_G.  The second case proves a double corruption is reported as -2.
 * main() returns the result; play-sim waits for it (sim_app_finite) and
 * exits non-zero on a failure.
 */
#include "hal_ui.h"
#include "play_hal.h"
#include "sim.h"

#include <stdio.h>
#include <string.h>

#define BASE_OK   0x00010000u
#define BASE_FAIL 0x00020000u
#define BASE_ODD  0x00030000u
#define LEN       4096u
#define ODD_LEN   4095u

const int sim_app_finite = 1;

static uint8_t src[LEN];
static uint8_t rd[LEN];

static uint32_t crc_ref(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(c & 1u));
    }
    return ~c;
}

static int check(int cond, const char *what)
{
    if (!cond)
        printf("upload-crc: FAIL %s\n", what);
    return cond ? 0 : 1;
}

int main(void)
{
    for (uint32_t i = 0; i < LEN; i++)
        src[i] = (uint8_t)(i * 37u + (i >> 7) + 0x5Au);

    uint32_t want = crc_ref(src, LEN);
    uint32_t ok_retries, fail_retries, fail_failures;
    int bad = 0;

    /* 1: corrupt the fast upload only; the slow retry must repair it. */
    hal_display_upload_retries = 0;
    hal_display_upload_failures = 0;
    sim_eve_bt8xx_corrupt_uploads(1, 0);
    int rc = hal_display_upload_ramg(BASE_OK, src, LEN);
    sim_eve_bt8xx_corrupt_uploads(0, 0);
    bad += check(rc == 0, "fast corruption repaired");
    bad += check(hal_display_upload_retries == 1, "one retry counted");
    bad += check(hal_display_upload_failures == 0, "no failure counted");
    bad += check(hal_display_crc_ramg(BASE_OK, LEN) == want,
                 "readback CRC matches source after retry");
    bad += check(hal_display_read_ramg(BASE_OK, rd, LEN) == 0 &&
                 memcmp(rd, src, LEN) == 0, "readback matches source");
    ok_retries = hal_display_upload_retries;

    /* 2: corrupt both the fast and the slow upload; must report -2. */
    hal_display_upload_retries = 0;
    hal_display_upload_failures = 0;
    sim_eve_bt8xx_corrupt_uploads(1, 1);
    rc = hal_display_upload_ramg(BASE_FAIL, src, LEN);
    sim_eve_bt8xx_corrupt_uploads(0, 0);
    bad += check(rc == -2, "double corruption reported");
    bad += check(hal_display_upload_retries == 1, "double: one retry");
    bad += check(hal_display_upload_failures == 1, "double: one failure");
    fail_retries = hal_display_upload_retries;
    fail_failures = hal_display_upload_failures;

    /* 3: a clean upload after the failure still verifies. */
    hal_display_upload_retries = 0;
    hal_display_upload_failures = 0;
    rc = hal_display_upload_ramg(BASE_FAIL, src, LEN);
    bad += check(rc == 0, "clean upload after failure");
    bad += check(hal_display_crc_ramg(BASE_FAIL, LEN) == want,
                 "clean upload CRC");

    /* 4: an odd length uses the exact CRC of `len` bytes, not of a
     * zero-padded 4-byte length.  Force the fast failure so
     * the odd tail also goes through the chunked slow path. */
    sim_eve_bt8xx_corrupt_uploads(1, 0);
    rc = hal_display_upload_ramg(BASE_ODD, src, ODD_LEN);
    sim_eve_bt8xx_corrupt_uploads(0, 0);
    bad += check(rc == 0, "odd-length upload retried");
    bad += check(hal_display_crc_ramg(BASE_ODD, ODD_LEN) ==
                 crc_ref(src, ODD_LEN), "odd-length CRC");
    bad += check(hal_display_read_ramg(BASE_ODD, rd, LEN) == 0 &&
                 memcmp(rd, src, ODD_LEN) == 0, "odd-length readback");
    bad += check(rd[ODD_LEN] == 0, "4-byte pad zero");

    /* 5: the real fixed UI fonts and kanji atlas, same path. */
    hal_display_upload_retries = 0;
    hal_display_upload_failures = 0;
    hal_ui_fonts_init();
    bad += check(hal_display_upload_retries == 0, "fixed fonts first pass");
    bad += check(hal_display_upload_failures == 0, "fixed fonts verified");

    printf("upload-crc: %s (repair retries=%u; expected failure retries=%u "
           "failures=%u; fixed-font failures=%u)\n",
           bad ? "FAIL" : "PASS",
           (unsigned)ok_retries, (unsigned)fail_retries,
           (unsigned)fail_failures,
           (unsigned)hal_display_upload_failures);
    fflush(stdout);
    return bad ? 1 : 0;
}
