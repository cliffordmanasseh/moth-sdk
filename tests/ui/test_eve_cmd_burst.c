/* SPDX-License-Identifier: MIT */
/* Host unit test for libplay/src/hal_eve_cmd.c burst framing and busy balance.
 * Covers ui-4, race-13, ui-9, input-16, and 65691ff CMDB status preservation. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mk66_regs.h"

static GPIOD_Type mock_gpiod;
static uint32_t mock_dwt_demcr;
static uint32_t mock_dwt_ctrl = 1u;
static uint32_t mock_dwt_cyccnt;

#undef GPIOD
#define GPIOD (&mock_gpiod)
#define DWT_DEMCR  mock_dwt_demcr
#define DWT_CTRL   mock_dwt_ctrl
#define DWT_CYCCNT (mock_dwt_cyccnt += 18000u)

#include "play_hal.h"
#include "hal_eve_cmd.h"

volatile uint32_t hal_debug_video[16];
volatile uint32_t hal_debug_sd[16];
volatile uint32_t hal_spi2_timeouts;
volatile uint32_t hal_eve_busy;

static uint32_t mock_busy_at_write_min = 0xFFFFFFFFu;
static uint32_t mock_cmdb_space = 4096u;
static uint32_t mock_cmdb_space_step;
static uint32_t mock_cmd_read;
static uint32_t mock_cmd_write;
static uint32_t mock_reg_id = 0x7Cu;
static int mock_recover_calls;
static int mock_ui_reset_calls;
static uint32_t mock_wire_bytes;
static uint32_t mock_cs_frames;
static uint32_t mock_words_rx[2048];
static uint32_t mock_words_n;
static uint32_t mock_cmdb_space_after_recover = 4096u;
static int mock_recovered_once;
static int mock_bump_timeout_on_space;

void hal_eve_busy_enter(void) { hal_eve_busy++; }
void hal_eve_busy_leave(void) { if (hal_eve_busy) hal_eve_busy--; }
#define HAL_UI_ON_CMD_RESET_OVERRIDE
void hal_ui_on_cmd_reset(void) { mock_ui_reset_calls++; }

uint8_t hal_spi2_xfer(uint8_t b)
{
    (void)b;
    if (hal_eve_busy < mock_busy_at_write_min)
        mock_busy_at_write_min = hal_eve_busy;
    mock_wire_bytes++;
    return 0u;
}

int hal_spi2_write_buf(const uint8_t *buf, uint32_t n)
{
    if (hal_eve_busy < mock_busy_at_write_min)
        mock_busy_at_write_min = hal_eve_busy;
    mock_cs_frames++;
    mock_wire_bytes += n;
    if (n >= 7u && buf[0] == 0xB0u && buf[1] == 0x25u && buf[2] == 0x78u &&
        ((n - 3u) & 3u) == 0u) {
        for (uint32_t i = 3u; i < n; i += 4u) {
            uint32_t w = (uint32_t)buf[i] |
                         ((uint32_t)buf[i + 1u] << 8) |
                         ((uint32_t)buf[i + 2u] << 16) |
                         ((uint32_t)buf[i + 3u] << 24);
            if (mock_words_n < 2048u)
                mock_words_rx[mock_words_n++] = w;
        }
    }
    return 0;
}

uint32_t hal_eve_read_reg(uint32_t addr)
{
    if (addr == 0x302000u) return mock_reg_id;
    if (addr == 0x3020F8u) return mock_cmd_read;
    if (addr == 0x3020FCu) return mock_cmd_write;
    if (addr == 0x302100u) return 100u;
    if (addr == 0x302574u) {
        if (mock_bump_timeout_on_space) {
            mock_bump_timeout_on_space = 0;
            hal_spi2_timeouts++;
            return 64u; /* plausible <= 4096 value, but SPI2 timed out */
        }
        if (mock_recovered_once) return mock_cmdb_space_after_recover;
        if (mock_cmdb_space_step > 0u) {
            uint32_t s = mock_cmdb_space_step;
            mock_cmdb_space_step = 4096u;
            return s;
        }
        return mock_cmdb_space;
    }
    return 0u;
}

int hal_display_recover(void)
{
    mock_recover_calls++;
    mock_recovered_once = 1;
    mock_cmd_read = 0u;
    return 0;
}

#include "../../libplay/src/hal_eve_cmd.c"

static int checks;
static int failures;

static void check(int cond, const char *what)
{
    checks++;
    if (!cond) {
        failures++;
        printf("FAIL: %s\n", what);
    }
}

static void reset_mock(void)
{
    memset(&mock_gpiod, 0, sizeof(mock_gpiod));
    hal_eve_busy = 0u;
    hal_spi2_timeouts = 0u;
    mock_busy_at_write_min = 0xFFFFFFFFu;
    mock_cmdb_space = 4096u;
    mock_cmdb_space_step = 0u;
    mock_cmd_read = 0u;
    mock_cmd_write = 0u;
    mock_reg_id = 0x7Cu;
    mock_recover_calls = 0;
    mock_ui_reset_calls = 0;
    mock_wire_bytes = 0u;
    mock_cs_frames = 0u;
    mock_words_n = 0u;
    mock_cmdb_space_after_recover = 4096u;
    mock_recovered_once = 0;
    mock_bump_timeout_on_space = 0;
    eve_cmd_reset();
    hal_eve_cmd_clear_status();
    mock_wire_bytes = 0u;
    mock_cs_frames = 0u;
    mock_ui_reset_calls = 0;
    mock_busy_at_write_min = 0xFFFFFFFFu;
}

static void test_busy_balance_and_recover(void)
{
    /* ui-4 / race-13: reset while cmdb_active==1 balances hal_eve_busy to 0. */
    reset_mock();
    check(eve_cmdb_begin() == 0 && hal_eve_busy == 1u,
          "ui-4: cmdb_begin enters busy");
    hal_eve_cmd_status_t st;
    hal_eve_cmd_get_status(&st);
    check(st.active == 1u, "65691ff: status.active reflects cmdb_active");
    hal_eve_cmd_clear_status();
    hal_eve_cmd_get_status(&st);
    check(st.active == 1u, "65691ff: clear_status preserves cmdb_active");

    eve_cmd_engine_reset();
    check(hal_eve_busy == 0u, "ui-4: engine_reset leaves hal_eve_busy == 0");
    check(mock_busy_at_write_min >= 1u,
          "input-13: engine_reset holds hal_eve_busy > 0 during SPI2 writes");
    check(mock_ui_reset_calls == 1, "ui-4: engine_reset clears hal_ui dl_active");
    hal_eve_cmd_get_status(&st);
    check(st.active == 0u, "ui-4: status.active cleared after engine_reset");

    /* eve_cmd_reset() while cmdb_active==1 also balances hal_eve_busy to 0. */
    reset_mock();
    check(eve_cmdb_begin() == 0 && hal_eve_busy == 1u, "ui-4: second begin");
    eve_cmd_reset();
    check(hal_eve_busy == 0u && mock_ui_reset_calls == 1,
          "ui-4: eve_cmd_reset leaves hal_eve_busy == 0 and clears dl_active");

    /* eve_cmd_reset() while cmd_active==1 balances hal_eve_busy to 0. */
    reset_mock();
    check(eve_cmd_begin() == 0 && hal_eve_busy == 1u, "ui-4: cmd_begin");
    eve_cmd_reset();
    check(hal_eve_busy == 0u, "ui-4: eve_cmd_reset balances cmd_active");

    /* ui-4: eve_cmdb_begin() re-checks space > 4096 after eve_cmd_recover(). */
    reset_mock();
    mock_cmd_read = 0xFFFu;
    mock_reg_id = 0x00u; /* force hal_display_recover() */
    mock_cmdb_space_after_recover = 0xFFFFFFFFu;
    check(eve_cmdb_begin() == -1 && hal_eve_busy == 0u &&
          mock_recover_calls == 1,
          "ui-4: begin rejects invalid post-recover space and releases busy");
    hal_eve_cmd_get_status(&st);
    check(st.error == 1u, "65691ff: status.error reflects CMDB error");
}

static void check_burst_frame(const char *label, uint32_t words)
{
    reset_mock();
    check(eve_cmdb_begin() == 0, "burst begin");
    for (uint32_t i = 0u; i < words; i++)
        eve_cmdb_word(0xA5000000u ^ (i * 2654435761u));
    check(eve_cmdb_end() == 0 && hal_eve_busy == 0u, "burst end");
    check(mock_words_n == words, "all words received intact");
    int eq = 1;
    for (uint32_t i = 0u; i < words; i++) {
        if (mock_words_rx[i] != (0xA5000000u ^ (i * 2654435761u))) {
            eq = 0;
            break;
        }
    }
    check(eq, "every 32-bit word matches bit-for-bit");
    uint32_t old_bytes = words * 7u;
    uint32_t expect_frames = (words + 63u) / 64u;
    uint32_t expect_bytes = words * 4u + expect_frames * 3u;
    check(mock_cs_frames == expect_frames && mock_wire_bytes == expect_bytes,
          "exact burst CS frame count and wire bytes");
    printf("  wire %-14s %4u words: %u B (%u CS#) -> %u B (%u CS#), -%.1f%% bytes\n",
           label, words, old_bytes, words, mock_wire_bytes, mock_cs_frames,
           100.0 * (double)(old_bytes - mock_wire_bytes) / (double)old_bytes);
}

static void test_partial_space_split_and_write_burst(void)
{
    reset_mock();
    /* Force cmdb_space = 44 bytes (11 words) on first flush so a 64-word burst
     * splits across off=0 (44 B) and off=44 (212 B) using in-place header. */
    mock_cmdb_space_step = 44u;
    uint32_t src[100];
    for (uint32_t i = 0u; i < 100u; i++) src[i] = 0x10000000u + i;
    check(eve_cmdb_begin() == 0, "split begin");
    eve_cmdb_write_burst(src, 100u);
    check(eve_cmdb_end() == 0, "split end");
    check(mock_words_n == 100u, "split delivered all 100 words");
    int eq = 1;
    for (uint32_t i = 0u; i < 100u; i++)
        if (mock_words_rx[i] != src[i]) eq = 0;
    check(eq, "split payload matches bit-for-bit across off>0 header staging");
    check(mock_cs_frames == 3u, "split took 3 CS# frames (11+53+36 words)");

    /* Timeout during cmdb_ensure(4u) returning plausible space must abort
     * immediately without sending another burst. */
    reset_mock();
    check(eve_cmdb_begin() == 0, "timeout begin");
    cmdb_space = 0u; /* force cmdb_ensure(4u) to read REG_CMDB_SPACE */
    mock_bump_timeout_on_space = 1;
    eve_cmdb_word(0xDEADBEEFu);
    check(eve_cmdb_end() == -1 && mock_cs_frames == 0u && hal_eve_busy == 0u,
          "timeout during cmdb_ensure aborts with 0 bursts and releases busy");
}

int main(void)
{
    test_busy_balance_and_recover();
    check_burst_frame("SOUND 15-dial", 896u);
    check_burst_frame("STEP dense", 1242u);
    check_burst_frame("SESSION CLIPS", 1371u);
    test_partial_space_split_and_write_burst();
    printf("eve-cmd-burst-test: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
