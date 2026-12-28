/* SPDX-License-Identifier: MIT */
/* Host unit test for libplay/src/hal_usb.c (HAL_USB_MIDI=1) with mocked MMIO.
 * Covers midi-8, race-20, midi-9, midi-10, and race-13 snapshot deferral. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "mk66_regs.h"

static USB0_Type mock_usb0;
static SIM_Type mock_sim;
static uint8_t *mock_dma;

#undef USB0
#define USB0 (&mock_usb0)
#undef SIM
#define SIM (&mock_sim)
#define USB_DMA_BASE ((uintptr_t)mock_dma)
#define HAL_USB_MIDI 1

static uint64_t mock_us = 1000u;
static int mock_snap_calls;
static int mock_snap_state_calls;
static int mock_snap_rc;
static int mock_snap_state;
static int mock_snap_state_next = -1;
static uint8_t mock_snap_rot;
static int mock_sink_count;
static uint8_t mock_sink_bytes[128];
static uint32_t mock_sink_desc_during_read;
static int mock_sink_idx;
const volatile uint32_t hal_app_id = 0x12345678u;

volatile uint32_t hal_debug_sd[16];
volatile uint32_t hal_debug_video[16];
volatile uint32_t hal_debug_i2c[4];
volatile uint32_t hal_pin_fault_count;
volatile uint32_t hal_pin_fault;
volatile uint32_t hal_spi2_timeouts;
volatile uint32_t hal_eve_cmd_dl_max;
volatile uint32_t hal_display_upload_retries;
volatile uint32_t hal_display_upload_failures;
volatile uint32_t hal_sd_dbg[16];

/* Include real hal_usb.c in-process so we can inspect internal state cleanly. */
#include "play_hal.h"
#include "hal_timer.h"

#undef HAL_DWT_CYCCNT
#define HAL_DWT_CYCCNT 0u

volatile hal_sd_fail_t hal_sd_last_fail;

uint64_t hal_micros(void) { return mock_us; }
void hal_irq_cost_add(uint32_t id, uint32_t cycles) { (void)id; (void)cycles; }
void hal_irq_cost_get(uint32_t id, hal_irq_cost_t *out)
{
    (void)id;
    memset(out, 0, sizeof(*out));
}
int hal_display_snapshot(void) { mock_snap_calls++; return mock_snap_rc; }
int hal_display_snapshot_state(void)
{
    mock_snap_state_calls++;
    if (mock_snap_state_next >= 0) {
        int s = mock_snap_state;
        mock_snap_state = mock_snap_state_next;
        mock_snap_state_next = -1;
        return s;
    }
    return mock_snap_state;
}
uint8_t hal_display_snapshot_rotate(void) { return mock_snap_rot; }
int hal_display_snapshot_read(uint32_t off, void *buf, uint32_t len)
{
    (void)off; (void)buf; (void)len;
    return -1;
}
int hal_eve_dump_read(uint32_t addr, void *buf, uint32_t len)
{
    (void)addr; (void)buf; (void)len;
    return -1;
}

#include "../../libplay/src/hal_usb.c"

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
    memset(&mock_usb0, 0, sizeof(mock_usb0));
    memset(&mock_sim, 0, sizeof(mock_sim));
    memset(mock_dma, 0, 4096u);
    mock_us = 1000u;
    mock_snap_calls = 0;
    mock_snap_state_calls = 0;
    mock_snap_rc = 0;
    mock_snap_state = HAL_DISPLAY_SNAP_IDLE;
    mock_snap_state_next = -1;
    mock_snap_rot = 6u;
    mock_sink_count = 0;
    mock_sink_desc_during_read = 0u;
    mock_sink_idx = -1;
    configured = false;
    set_address_pending = false;
    set_address_value = 0;
    ep0_tx_ptr = NULL;
    ep0_tx_len = 0;
    ep0_tx_bank = 0;
    ep0_tx_toggle = 0;
    snap_req_pending = 0;
    snap_req_err = 0;
    dbg_set_if = 0;
    hal_usb_midi_init();
}

static void fire_setup(uint8_t bm, uint8_t req, uint16_t wValue,
                       uint16_t wIndex, uint16_t wLength)
{
    uint8_t *sbuf = ep0_rx[0];
    sbuf[0] = bm;
    sbuf[1] = req;
    sbuf[2] = (uint8_t)(wValue & 0xFFu);
    sbuf[3] = (uint8_t)(wValue >> 8);
    sbuf[4] = (uint8_t)(wIndex & 0xFFu);
    sbuf[5] = (uint8_t)(wIndex >> 8);
    sbuf[6] = (uint8_t)(wLength & 0xFFu);
    sbuf[7] = (uint8_t)(wLength >> 8);

    table[BDI(0, RX, 0)].addr = (uint32_t)(uintptr_t)sbuf;
    table[BDI(0, RX, 0)].desc = (0x0Du << 2) | (8u << 16); /* SETUP PID */
    mock_usb0.USB0_STAT = (uint8_t)(BDI(0, RX, 0) << 2);
    mock_usb0.USB0_ISTAT = 0x08u; /* TOKDNE */
    hal_usb_handler();
}

static void fire_in_done(int ep, int bank)
{
    int idx = BDI(ep, TX, bank);
    table[idx].desc = (0x09u << 2); /* IN PID, OWN cleared by SIE */
    mock_usb0.USB0_STAT = (uint8_t)(idx << 2);
    mock_usb0.USB0_ISTAT = 0x08u;
    hal_usb_handler();
}

static void fire_out_done(int ep, int bank, const uint8_t *data, uint16_t len)
{
    int idx = BDI(ep, RX, bank);
    uint8_t *dst = (ep == 2) ? bulk_rx[bank] : midi_rx[bank];
    if (data && len) memcpy(dst, data, len);
    table[idx].addr = (uint32_t)(uintptr_t)dst;
    table[idx].desc = (0x01u << 2) | ((uint32_t)len << 16); /* OUT PID */
    mock_usb0.USB0_STAT = (uint8_t)(idx << 2);
    mock_usb0.USB0_ISTAT = 0x08u;
    hal_usb_handler();
}

static void fire_bus_reset(void)
{
    mock_usb0.USB0_ISTAT = 0x01u; /* USBRST */
    hal_usb_handler();
}

static void sink_cb(uint8_t b)
{
    if (mock_sink_idx >= 0)
        mock_sink_desc_during_read = table[mock_sink_idx].desc;
    if (mock_sink_count < (int)sizeof(mock_sink_bytes))
        mock_sink_bytes[mock_sink_count++] = b;
}

static void test_rx_burst_and_sysex_lifetime(void)
{
    reset_mock();
    fire_setup(0x00, 0x09, 1, 0, 0); /* SET_CONFIGURATION(1) */
    check(configured, "configured after SET_CONFIGURATION(1)");

    /* 32 packets across two full 64-byte ping-pong banks -> 0 drops. */
    uint8_t b0[64], b1[64];
    for (int i = 0; i < 16; i++) {
        b0[i * 4 + 0] = 0x09u;
        b0[i * 4 + 1] = 0x90u;
        b0[i * 4 + 2] = (uint8_t)(30 + i);
        b0[i * 4 + 3] = 100u;

        b1[i * 4 + 0] = 0x09u;
        b1[i * 4 + 1] = 0x90u;
        b1[i * 4 + 2] = (uint8_t)(46 + i);
        b1[i * 4 + 3] = 101u;
    }
    fire_out_done(3, 0, b0, 64);
    fire_out_done(3, 1, b1, 64);

    hal_usb_midi_stats_t st;
    hal_usb_midi_get_stats(&st);
    check(st.rx_dropped == 0u, "midi-8: 32 packets (2x64B banks) drop 0");

    midi_msg_t m;
    int got = 0;
    while (hal_usb_midi_poll_msg(&m)) {
        check(m.type == MIDI_MSG_NOTE_ON && m.data1 == (uint8_t)(30 + got),
              "midi-8: FIFO order intact");
        got++;
    }
    check(got == 32, "midi-8: polled all 32 note-on messages");

    /* Overflow at 64 packets (capacity 63). */
    for (int k = 0; k < 4; k++)
        fire_out_done(3, k & 1, b0, 64);
    hal_usb_midi_get_stats(&st);
    check(st.rx_dropped == 1u, "midi-8: 64th packet dropped cleanly");
    while (hal_usb_midi_poll_msg(&m)) { }

    /* SysEx lifetime (race-20): poll SysEx, then flood 60 packets and fire
     * SET_CONFIGURATION reset BEFORE reading out->sysex. */
    uint8_t sx_pkts[12] = {
        0x04, 0xF0, 0x7D, 0x4D,
        0x04, 0x54, 0x48, 0x01,
        0x06, 0x02, 0xF7, 0x00,
    };
    fire_out_done(3, 0, sx_pkts, 12);
    check(hal_usb_midi_poll_msg(&m) == 1 && m.type == MIDI_MSG_SYSEX,
          "race-20: polled SysEx");
    for (int k = 0; k < 4; k++)
        fire_out_done(3, k & 1, b0, 64);
    fire_setup(0x00, 0x09, 1, 0, 0); /* ISR reset must defer parser wipe */
    static const uint8_t want_sx[] = { 0xF0, 0x7D, 0x4D, 0x54, 0x48, 0x01, 0x02, 0xF7 };
    check(m.sysex_len == sizeof(want_sx) &&
          memcmp(m.sysex, want_sx, sizeof(want_sx)) == 0,
          "race-20: SysEx buffer untouched by flood and ISR reset");

    /* Clock timestamping on cable 0 CIN 0xF. */
    mock_us = 4242u;
    uint8_t clk[4] = { 0x0F, 0xF8, 0, 0 };
    fire_out_done(3, 0, clk, 4);
    check(hal_usb_midi_clock_count() == 1u &&
          hal_usb_midi_last_clock_us() == 4242u,
          "midi-8: 0xF8 clock timestamped in ISR");

    /* midi_send_msg: 302-byte max SysEx encodes identically to midi_usb_encode. */
    uint8_t big_sx[MIDI_SYSEX_MAX];
    big_sx[0] = 0xF0u;
    for (int i = 1; i < MIDI_SYSEX_MAX - 1; i++) big_sx[i] = (uint8_t)(i & 0x7Fu);
    big_sx[MIDI_SYSEX_MAX - 1] = 0xF7u;
    midi_msg_t sxm = { .type = MIDI_MSG_SYSEX, .sysex = big_sx,
                       .sysex_len = MIDI_SYSEX_MAX };
    uint8_t ref_pkts[MIDI_SYSEX_MAX * 2u];
    int ref_n = midi_usb_encode(0, &sxm, ref_pkts, sizeof(ref_pkts));
    check(hal_usb_midi_send_msg(&sxm) == 0, "midi-8: max 302B SysEx TX accepted");
    check(ref_n == 101 && midi_tx_head == 101u, "midi-8: 101 packets queued");
    check(memcmp(midi_tx_ring, ref_pkts, (size_t)ref_n * 4u) == 0,
          "midi-8: direct ring SysEx encoding matches midi_usb_encode");
    /* Atomic reject when ring lacks space for another 101 packets. */
    check(hal_usb_midi_send_msg(&sxm) == -1 && midi_tx_head == 101u,
          "midi-8: full TX ring rejects SysEx atomically");
}

static void test_ep4_pingpong_and_halt(void)
{
    reset_mock();
    fire_setup(0x00, 0x09, 1, 0, 0);

    midi_msg_t note = { .type = MIDI_MSG_NOTE_ON, .channel = 0,
                        .data1 = 60, .data2 = 100 };
    check(hal_usb_midi_send_msg(&note) == 0, "midi-9: send note 1");
    check((table[BDI(4, TX, 0)].desc & BDT_OWN) != 0u,
          "midi-9: first EP4 IN armed even bank 0");
    check((table[BDI(4, TX, 0)].desc & BDT_DATA1) == 0u,
          "midi-9: first EP4 IN uses DATA0");
    fire_in_done(4, 0);
    /* SIE pointer is now on ODD bank 1; midi_tx_bank == 1. */
    check(midi_tx_bank == 1u && !midi_tx_busy, "midi-9: bank flipped to 1");

    /* SET_CONFIGURATION(1) without USBRST must preserve bank 1 and reset toggle 0. */
    fire_setup(0x00, 0x09, 1, 0, 0);
    check(midi_tx_bank == 1u, "midi-9: SET_CONFIGURATION preserves odd bank 1");
    check(hal_usb_midi_send_msg(&note) == 0, "midi-9: send note after reconfig");
    check((table[BDI(4, TX, 1)].desc & BDT_OWN) != 0u,
          "midi-9: armed ODD bank 1 matching SIE");
    check((table[BDI(4, TX, 1)].desc & BDT_DATA1) == 0u,
          "midi-9: toggle reset to DATA0 after reconfig");

    /* Pending in-flight bank 1 when SET_CONFIGURATION(1) arrives: resync to 1. */
    fire_setup(0x00, 0x09, 1, 0, 0);
    check(midi_tx_bank == 1u && !midi_tx_busy,
          "midi-9: SET_CONFIGURATION resyncs to pending bank 1");

    /* Arm bank 1 (DATA0), complete it -> bank 0; send -> arms bank 0 (DATA1);
     * complete -> bank 1; send -> arms bank 1 (DATA0). */
    check(hal_usb_midi_send_msg(&note) == 0, "midi-9: send after pending resync (DATA0)");
    fire_in_done(4, 1);
    check(hal_usb_midi_send_msg(&note) == 0, "midi-9: send DATA1 on bank 0");
    check((table[BDI(4, TX, 0)].desc & BDT_DATA1) != 0u, "midi-9: bank 0 DATA1");
    fire_in_done(4, 0);
    check(hal_usb_midi_send_msg(&note) == 0, "midi-9: send DATA0 on bank 1");
    check((table[BDI(4, TX, 1)].desc & BDT_DATA1) == 0u, "midi-9: bank 1 DATA0");
    fire_in_done(4, 1);

    /* Now queue a note and issue CLEAR_FEATURE(HALT) on EP4 IN (0x84). */
    check(hal_usb_midi_send_msg(&note) == 0, "midi-9: arm bank 0 before halt");
    check(midi_tx_busy && (table[BDI(4, TX, 0)].desc & BDT_OWN) != 0u,
          "midi-9: bank 0 pending");
    /* Queue one more note so ring is non-empty when CLEAR_FEATURE kicks pump. */
    check(hal_usb_midi_send_msg(&note) == 0, "midi-9: queue second note");
    mock_usb0.USB0_ENDPT4 |= 0x02u; /* STALL */
    fire_setup(0x02, 0x01, 0, 0x84, 0); /* CLEAR_FEATURE(HALT, EP4 IN) */
    check((mock_usb0.USB0_ENDPT4 & 0x02u) == 0u, "midi-9: EP4 STALL cleared");
    check((table[BDI(4, TX, 0)].desc & BDT_OWN) != 0u,
          "midi-9: CLEAR_FEATURE resynced pending bank 0 and kicked pump");
    check((table[BDI(4, TX, 0)].desc & BDT_DATA1) == 0u,
          "midi-9: CLEAR_FEATURE reset EP4 toggle to DATA0");

    /* SET_CONFIGURATION(0) disables endpoints, clears BDTs, blocks pump. */
    fire_setup(0x00, 0x09, 0, 0, 0);
    check(!configured && mock_usb0.USB0_ENDPT3 == 0 && mock_usb0.USB0_ENDPT4 == 0,
          "midi-9: unconfigure disables EP3/EP4");
    midi_tx_head = 1u; /* force non-empty ring */
    hal_usb_midi_pump();
    check((table[BDI(4, TX, 0)].desc & BDT_OWN) == 0u &&
          (table[BDI(4, TX, 1)].desc & BDT_OWN) == 0u,
          "midi-9: pump refuses to arm EP4 while unconfigured");

    /* USBRST resets bank to 0 (ODDRST) and clears endpoints + rings. */
    fire_setup(0x00, 0x09, 1, 0, 0);
    midi_tx_bank = 1u;
    midi_tx_head = 5u;
    fire_bus_reset();
    check(midi_tx_bank == 0u && midi_tx_head == 0u && midi_tx_tail == 0u &&
          mock_usb0.USB0_ENDPT1 == 0 && mock_usb0.USB0_ENDPT4 == 0,
          "midi-9: USBRST calls reset (bank=0) and disables endpoints");
}

static void test_setup_ep2_ep1_and_snapshot_defer(void)
{
    reset_mock();
    fire_setup(0x00, 0x09, 1, 0, 0);

    /* GET_INTERFACE (0x81, 0x0A) and SET_INTERFACE (0x01, 0x0B). */
    fire_setup(0x81, 0x0A, 0, 2, 1);
    check((mock_usb0.USB0_ENDPT0 & 0x02u) == 0u &&
          (table[BDI(0, TX, 0)].desc & BDT_OWN) != 0u,
          "midi-10: GET_INTERFACE 0x81 succeeds");
    fire_setup(0x01, 0x0B, 0, 2, 0);
    check((mock_usb0.USB0_ENDPT0 & 0x02u) == 0u && dbg_set_if == 1u,
          "midi-10: SET_INTERFACE 0x01 succeeds");
    /* Old bogus bmRequestType 0x80 must STALL. */
    fire_setup(0x80, 0x0A, 0, 0, 1);
    check((mock_usb0.USB0_ENDPT0 & 0x02u) != 0u,
          "midi-10: wrong bmRequestType 0x80 STALLs");
    mock_usb0.USB0_ENDPT0 = 0x0Du;

    /* EP2 OUT consumes BEFORE re-arming both ping-pong banks (c9fd9d4 intact). */
    hal_usb_set_midi_sink(sink_cb);
    uint8_t p0[4] = { 0x03, 0x90, 60, 100 };
    uint8_t p1[4] = { 0x03, 0x80, 60, 64 };
    mock_sink_idx = BDI(2, RX, 0);
    fire_out_done(2, 0, p0, 4);
    check((mock_sink_desc_during_read & BDT_OWN) == 0u,
          "midi-10: EP2 bank 0 OWN=0 while midi_sink reads");
    check((table[BDI(2, RX, 0)].desc & BDT_OWN) != 0u,
          "midi-10: EP2 bank 0 re-armed after read");
    mock_sink_idx = BDI(2, RX, 1);
    fire_out_done(2, 1, p1, 4);
    check((mock_sink_desc_during_read & BDT_OWN) == 0u,
          "midi-10: EP2 bank 1 OWN=0 while midi_sink reads");
    check((table[BDI(2, RX, 1)].desc & BDT_OWN) != 0u,
          "midi-10: EP2 bank 1 re-armed after read");
    check(mock_sink_count == 6 && mock_sink_bytes[1] == 60 &&
          mock_sink_bytes[4] == 60,
          "midi-10: both EP2 ping-pong banks delivered payload intact");

    /* EP1 IN completion must NOT disturb EP0 continuation or SET_ADDRESS. */
    static const uint8_t dummy[128] = { 1, 2, 3 };
    ep0_tx_ptr = dummy;
    ep0_tx_len = 64u;
    set_address_pending = true;
    set_address_value = 7u;
    fire_in_done(1, 0);
    check(ep0_tx_ptr == dummy && ep0_tx_len == 64u &&
          set_address_pending && mock_usb0.USB0_ADDR == 0u,
          "midi-10: EP1 IN completion leaves EP0 state untouched");

    /* 0x4AC0 wValue=0 defers hal_display_snapshot() to hal_usb_poll(). */
    mock_snap_calls = 0;
    mock_snap_rc = 0;
    fire_setup(0xC0, 0x4A, 0, 0, 8);
    check(mock_snap_calls == 0 && snap_req_pending == 1u,
          "race-13: 0x4AC0 start does not call hal_display_snapshot in ISR");
    fire_setup(0xC0, 0x4A, 1, 0, 8);
    check((dbg_reply[0] & 0xFu) == HAL_DISPLAY_SNAP_BUSY,
          "race-13: 0x4AC0 status reports BUSY while deferred start pending");
    hal_usb_poll();
    check(mock_snap_calls == 1 && snap_req_pending == 0u && snap_req_err == 0u,
          "race-13: hal_usb_poll executes deferred snapshot trigger");

    /* Deferred error propagates to 0x4AC0 status. */
    mock_snap_rc = -1;
    mock_snap_state = HAL_DISPLAY_SNAP_IDLE;
    fire_setup(0xC0, 0x4A, 0, 0, 8);
    hal_usb_poll();
    fire_setup(0xC0, 0x4A, 1, 0, 8);
    check((dbg_reply[0] & 0xFu) == HAL_DISPLAY_SNAP_ERROR,
          "race-13: failed deferred snapshot reports ERROR");

    /* Back-to-back 0x4AC0 wValue=0 while first snapshot is BUSY must advance
     * hal_display_snapshot_state() out of BUSY instead of deadlocking. */
    mock_snap_calls = 0;
    mock_snap_state_calls = 0;
    mock_snap_rc = 0;
    mock_snap_state = HAL_DISPLAY_SNAP_BUSY;
    mock_snap_state_next = HAL_DISPLAY_SNAP_READY;
    fire_setup(0xC0, 0x4A, 0, 0, 8);
    check(snap_req_pending == 1u, "race-13: 2nd snapshot start queued");
    hal_usb_poll();
    check(mock_snap_state_calls == 1 && mock_snap_calls == 0 &&
          snap_req_pending == 1u,
          "race-13: poll advances state while BUSY without re-triggering");
    hal_usb_poll();
    check(mock_snap_state_calls == 2 && mock_snap_calls == 1 &&
          snap_req_pending == 0u && snap_req_err == 0u,
          "race-13: poll launches 2nd snapshot once 1st reaches READY");
}

int main(void)
{
#ifdef MAP_32BIT
    mock_dma = mmap(NULL, 4096u, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
#else
    mock_dma = mmap(NULL, 4096u, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    if (mock_dma == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    test_rx_burst_and_sysex_lifetime();
    test_ep4_pingpong_and_halt();
    test_setup_ep2_ep1_and_snapshot_defer();
    printf("usb-midi-test: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
