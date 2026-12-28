/* SPDX-License-Identifier: MIT */
/* libplay: hal_usb -- USB-FS device driver.
 * Rules: BDT and endpoint buffers stay in SRAM_L at 0x1FFF0000;
 *        HAL_USB_MIDI=1 adds the AudioControl + MIDIStreaming composite
 * Public API: hal_usb_init(), hal_usb_handler(), hal_usb_poll(),
 *             hal_usb_configured(), hal_usb_midi_send(); hal_usb_midi.h
 *
 * The control-endpoint engine (BDT layout, bus reset handling, setup
 * dispatch, EP0 transmit) is a port of the Teensy 3.x core library's
 * usb_dev.c (https://github.com/PaulStoffregen/cores, teensy3/), which is
 * distributed under the following licence:
 *
 *   Teensyduino Core Library
 *   http://www.pjrc.com/teensy/
 *   Copyright (c) 2017 PJRC.COM, LLC.
 *
 *   Permission is hereby granted, free of charge, to any person obtaining
 *   a copy of this software and associated documentation files (the
 *   "Software"), to deal in the Software without restriction, including
 *   without limitation the rights to use, copy, modify, merge, publish,
 *   distribute, sublicense, and/or sell copies of the Software, and to
 *   permit persons to whom the Software is furnished to do so, subject to
 *   the following conditions:
 *
 *   1. The above copyright notice and this permission notice shall be
 *   included in all copies or substantial portions of the Software.
 *
 *   2. If the Software is incorporated into a build system that allows
 *   selection among a list of target devices, then similar target
 *   devices manufactured by PJRC.COM must be included in the list of
 *   target devices and selectable in the same manner.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 *   EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 *   MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 *   NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 *   BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 *   ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 *   CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 *
 * This is deliberately not a "clever" driver.  The Kinetis USB-FS controller
 * has three details that a hand-written driver usually gets wrong, and each
 * one produces a device that attaches and then fails enumeration:
 *
 *   1. A BDT descriptor must set OWN | DTS (data-toggle sync) and DATA0/1.
 *      Writing OWN alone leaves the controller without a PID to send.
 *   2. The BDT has even and odd banks; the driver must alternate them and
 *      toggle DATA0/DATA1 for the data stage.  Arming only the even bank
 *      makes the second packet disappear.
 *   3. SET_ADDRESS takes effect only after the zero-length status stage has
 *      completed.  Writing USB0_ADDR in the setup handler makes the status
 *      stage address itself to the new address too early.
 *
 * The table layout and the sequence below follow usb_dev.c (usb_init, USB
 * reset handling, usb_control, usb_setup, endpoint0_transmit).
 *
 * The plain build is one vendor-specific interface (bulk EP1 IN / EP2 OUT)
 * plus the EP0 vendor requests documented in hal_debug.h.  HAL_USB_MIDI=1
 * keeps that interface first and adds a class-compliant USB-MIDI function.
 */
#include "play_hal.h"
#include "hal_debug.h"
#include "mk66_regs.h"
#include "hal_eve_cmd.h"
#include "hal_timer.h"
#include <string.h>

#ifndef HAL_USB_MIDI
#define HAL_USB_MIDI 0
#endif
#if HAL_USB_MIDI
#include "hal_usb_midi.h"
#endif

/* --------------------------------------------------------------- BDT ---- */

typedef struct {
    volatile uint32_t desc;   /* OWN | DTS | DATA1 | byte-count << 16 */
    volatile uint32_t addr;   /* buffer address                       */
} bdt_t;

#define BDT_OWN      0x80u
#define BDT_DATA1    0x40u
#define BDT_DTS      0x08u
#define BDT_DESC(count, data) \
    (BDT_OWN | BDT_DTS | ((data) ? BDT_DATA1 : 0u) | ((uint32_t)(count) << 16))

#define BDI(ep, tx, odd)  (((ep) << 2) | ((tx) << 1) | (odd))
#define TX 1
#define RX 0
#define DATA0 0
#define DATA1 1

#define EP0_SIZE 64
#if HAL_USB_MIDI
#define NUM_ENDPOINTS 4
#else
#define NUM_ENDPOINTS 2
#endif

/* Place the BDT and endpoint buffers at 0x1FFF0000 (SRAM_L), below the
 * vector table copy at 0x1FFF0600, so the USB DMA master can reach them
 * reliably on hardware. */
#ifndef USB_DMA_BASE
#define USB_DMA_BASE 0x1FFF0000u
#endif

typedef struct {
    bdt_t    table[(NUM_ENDPOINTS + 1) * 4];
    uint8_t  ep0_rx[2][EP0_SIZE];
    uint8_t  ep0_tx[2][EP0_SIZE];
    /* One buffer per ping-pong bank: both banks used to point at a single
     * 64-byte buffer, so a back-to-back host packet overwrote the one the
     * ISR had not consumed yet (every other EP2 packet was lost). */
    uint8_t  bulk_rx[2][64];
#if HAL_USB_MIDI
    uint8_t  midi_rx[2][64];
    uint8_t  midi_tx[64];
    uint8_t  vendor_tx[64];
#endif
} usb_dma_t;

#define dma      ((usb_dma_t *)(uintptr_t)USB_DMA_BASE)
#define table    dma->table
#define ep0_rx   dma->ep0_rx
#define ep0_tx   dma->ep0_tx
#define bulk_rx  dma->bulk_rx
#if HAL_USB_MIDI
#define midi_rx  dma->midi_rx
#define midi_tx  dma->midi_tx
#define vendor_tx dma->vendor_tx
#endif

static volatile uint32_t dbg_cfg_desc[2];
static volatile uint8_t dbg_cfg_count;
static volatile uint8_t dbg_heal;
static volatile uint8_t stat_resets;   /* ISR-proof counters, shown in bcdDevice */
static volatile uint8_t stat_setups;

/* Live firmware stage, readable over EP0 vendor request 0x42 (hal_debug.h). */
volatile uint8_t hal_debug_stage;
volatile uint8_t hal_debug_sub;
static volatile bool configured;

/* control-transfer state */
static const uint8_t *ep0_tx_ptr;
static uint16_t ep0_tx_len;
static uint8_t ep0_tx_bank;
static uint8_t ep0_tx_toggle;
static bool set_address_pending;
static uint8_t set_address_value;

static void (*midi_sink)(uint8_t byte);
static volatile uint8_t snap_req_pending;
static volatile uint8_t snap_req_err;

static volatile uint32_t dbg_out_tok[5], dbg_set_if;
/* Host command inject ring (vendor request 0x4E). */
#define INJ_CAP 32u
static volatile uint16_t inj_q[INJ_CAP][2];
static volatile uint8_t inj_head, inj_tail;

#if HAL_USB_MIDI
static volatile bool midi_tx_busy;
static volatile uint32_t midi_clock_count;
static volatile uint32_t midi_last_clock_us;
static void usb_midi_rx(const uint8_t *data, int n);
static void midi_reset_internal(bool reset_bank);
static void midi_ep4_clear_halt(void);
#endif

/* ---------------------------------------------------------- descriptors -- */

/* pid.codes TEST IDs (1209:0001/0002): not universally unique and meant for
 * testing only; do not ship devices with them.  To be replaced by a
 * dedicated pid.codes allocation. */
#define USB_VID 0x1209
#if HAL_USB_MIDI
#define USB_PID 0x0002
#else
#define USB_PID 0x0001
#endif

static uint8_t dev_desc_ram[18];
static const uint8_t dev_desc[] = {
    0x12, 0x01,             /* 18 bytes, DEVICE                    */
    0x00, 0x02,             /* USB 2.0                             */
#if HAL_USB_MIDI
    0x00, 0x00, 0x00,       /* composite: class defined by interfaces */
#else
    0xFF, 0x00, 0x00,       /* vendor-specific                     */
#endif
    0x40,                   /* EP0 max packet = 64                 */
    (USB_VID & 0xFF), (USB_VID >> 8),
    (USB_PID & 0xFF), (USB_PID >> 8),
    0x00, 0x01,             /* device release 1.00                 */
    0x01, 0x02, 0x03,       /* manufacturer, product, serial       */
    0x01                    /* one configuration                   */
};

#if HAL_USB_MIDI
/* Composite: interface 0 vendor (EP1 IN / EP2 OUT), interface 1
 * AudioControl, interface 2 MIDIStreaming (EP3 OUT / EP4 IN, 64-byte bulk).
 * wTotalLength = 0x6D.  The vendor interface stays first so the existing
 * pyusb debug tool keeps finding it by class. */
static const uint8_t cfg_desc[] = {
    0x09, 0x02, 0x6D, 0x00, 0x03, 0x01, 0x00, 0xC0, 0x32,
    /* interface 0: vendor */
    0x09, 0x04, 0x00, 0x00, 0x02, 0xFF, 0x00, 0x00, 0x00,
    0x07, 0x05, 0x81, 0x02, 0x40, 0x00, 0x00,
    0x07, 0x05, 0x02, 0x02, 0x40, 0x00, 0x00,
    /* interface 1: AudioControl */
    0x09, 0x04, 0x01, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00,
    0x09, 0x24, 0x01, 0x00, 0x01, 0x09, 0x00, 0x01, 0x02,
    /* interface 2: MIDIStreaming */
    0x09, 0x04, 0x02, 0x00, 0x02, 0x01, 0x03, 0x00, 0x00,
    0x07, 0x24, 0x01, 0x00, 0x01, 0x16, 0x00,
    0x06, 0x24, 0x02, 0x01, 0x01, 0x00,
    0x09, 0x24, 0x03, 0x01, 0x02, 0x01, 0x01, 0x01, 0x00,
    0x09, 0x05, 0x03, 0x02, 0x40, 0x00, 0x00, 0x00, 0x00,
    0x05, 0x25, 0x01, 0x01, 0x01,
    0x09, 0x05, 0x84, 0x02, 0x40, 0x00, 0x00, 0x00, 0x00,
    0x05, 0x25, 0x01, 0x01, 0x02
};
#else
/* One vendor interface, bulk IN (EP1) and bulk OUT (EP2). */
static const uint8_t cfg_desc[] = {
    0x09, 0x02, 0x20, 0x00, /* 12+7+7 = 32 bytes, 1 interface      */
    0x01, 0x01, 0x00, 0x80, 0x32,
    0x09, 0x04, 0x00, 0x00, 0x02, 0xFF, 0x00, 0x00, 0x00,
    0x07, 0x05, 0x81, 0x02, 0x40, 0x00, 0x00,
    0x07, 0x05, 0x02, 0x02, 0x40, 0x00, 0x00
};
#endif

/* String 0 must be the LANGID list, not a product string. */
static const uint8_t str_lang[] = { 0x04, 0x03, 0x09, 0x04 };
static const uint8_t str_mfr[] =
    { 16, 0x03, 'l', 0, 'i', 0, 'b', 0, 'p', 0, 'l', 0, 'a', 0, 'y', 0 };
#if HAL_USB_MIDI
static const uint8_t str_prod_midi[] =
    { 26, 0x03, 'l', 0, 'i', 0, 'b', 0, 'p', 0, 'l', 0, 'a', 0, 'y', 0,
      ' ', 0, 'M', 0, 'I', 0, 'D', 0, 'I', 0 };
#else
static const uint8_t str_prod[] =
    { 24, 0x03, 'l', 0, 'i', 0, 'b', 0, 'p', 0, 'l', 0, 'a', 0, 'y', 0,
      ' ', 0, 'a', 0, 'p', 0, 'p', 0 };
#endif
static const uint8_t str_ser[] =
    { 8, 0x03, '0', 0, '0', 0, '0', 0, '1', 0 };

/* -------------------------------------------------------------- helpers -- */

static void bdt_clear(int idx)
{
    table[idx].desc = 0;
    table[idx].addr = 0;
}

static void bdt_set(int idx, void *buf, uint16_t len, uint8_t data1)
{
    table[idx].addr = (uint32_t)(uintptr_t)buf;
    table[idx].desc = BDT_DESC(len, data1);
}

/* Arm an OUT (RX) BDT without DTS so a DATA0/DATA1 toggle or ping-pong
 * phase mismatch (e.g. across SET_CONFIGURATION / SET_INTERFACE / host
 * reopen) never silently discards a packet and leaves OWN=0.  Used by both
 * the MIDI endpoint and the vendor EP2 bulk sink. */
static void bdt_set_rx(int idx, void *buf, uint16_t len)
{
    table[idx].addr = (uint32_t)(uintptr_t)buf;
    table[idx].desc = BDT_OWN | ((uint32_t)(len) << 16);
}

static uint32_t bdt_pid(int idx)
{
    return (table[idx].desc >> 2) & 0x0F;
}

/* --------------------------------------------------------------- EP0 ----- */

static void endpoint0_transmit(const void *data, uint32_t len)
{
    uint8_t bank = ep0_tx_bank;
    if (len && data) memcpy(ep0_tx[bank], data, len);
    table[BDI(0, TX, bank)].addr = (uint32_t)(uintptr_t)ep0_tx[bank];
    table[BDI(0, TX, bank)].desc = BDT_DESC(len, ep0_tx_toggle);
    ep0_tx_toggle ^= 1;
    ep0_tx_bank ^= 1;
}

static void endpoint0_stall(void)
{
    USB0->USB0_ENDPT0 = 0x0F;   /* EPSTALL | EPRXEN | EPTXEN | EPHSHK */
}

typedef struct {
    uint8_t bmRequestType;
    uint8_t bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} usb_setup_t;

static volatile usb_setup_t setup;
static uint8_t reply[8];
static uint8_t dbg_reply[256];
static uint8_t flash_read_buf[64];  /* 0x48 readback staging (offset 0 is NULL) */

volatile uint32_t hal_debug_input[8];   /* 0x42 90..121 */
volatile uint32_t hal_debug_extra[4];   /* 0x42 128..143 */
volatile uint32_t hal_debug_misc[4];    /* app-defined, 0x42 240..255 */

/* Per-image identity: the CRC32 that tools/make_app_image.py patches into
 * hal_app_id (startup.c).  0 for an image that was not packaged. */
uint32_t hal_build_id;

static void dbg_put32(int off, uint32_t v)
{
    dbg_reply[off + 0] = (uint8_t)v;
    dbg_reply[off + 1] = (uint8_t)(v >> 8);
    dbg_reply[off + 2] = (uint8_t)(v >> 16);
    dbg_reply[off + 3] = (uint8_t)(v >> 24);
}

static void usb_setup_send(const uint8_t *data, uint32_t datalen)
{
    uint32_t size;

    if (datalen > setup.wLength) datalen = setup.wLength;

    size = datalen > EP0_SIZE ? EP0_SIZE : datalen;
    endpoint0_transmit(data, size);
    data += size;
    datalen -= size;
    if (datalen == 0 && size < EP0_SIZE) return;

    size = datalen > EP0_SIZE ? EP0_SIZE : datalen;
    endpoint0_transmit(data, size);
    data += size;
    datalen -= size;
    if (datalen == 0 && size < EP0_SIZE) return;

    ep0_tx_ptr = data;
    ep0_tx_len = (uint16_t)datalen;
}

static volatile uint8_t *usb_endpt_reg(int ep)
{
    switch (ep) {
    case 0: return &USB0->USB0_ENDPT0;
    case 1: return &USB0->USB0_ENDPT1;
    case 2: return &USB0->USB0_ENDPT2;
#if HAL_USB_MIDI
    case 3: return &USB0->USB0_ENDPT3;
    case 4: return &USB0->USB0_ENDPT4;
#endif
    default: return NULL;
    }
}

static void usb_setup_request(void)
{
    const uint8_t *data = NULL;
    uint32_t datalen = 0;

    switch ((setup.bRequest << 8) | setup.bmRequestType) {
    case 0x0500:                    /* SET_ADDRESS: defer until status IN */
        set_address_pending = true;
        set_address_value = (uint8_t)(setup.wValue & 0x7F);
        break;

    case 0x0900:                    /* SET_CONFIGURATION */
        configured = setup.wValue != 0;
        if (configured) {
            /* EP1 IN: TX+handshake (0x15).  EP2 OUT: RX+handshake (0x19). */
            USB0->USB0_ENDPT1 = 0x15;
            USB0->USB0_ENDPT2 = 0x19;
            bdt_set_rx(BDI(2, RX, 0), bulk_rx[0], sizeof bulk_rx[0]);
            bdt_set_rx(BDI(2, RX, 1), bulk_rx[1], sizeof bulk_rx[1]);
#if HAL_USB_MIDI
            /* SET_CONFIGURATION resets host data toggles without issuing a
             * USB bus reset (no ODDRST), so preserve/resync midi_tx_bank to
             * match the SIE's live ping-pong pointer while resetting toggle,
             * busy flag, and rings. */
            midi_reset_internal(false);
            USB0->USB0_ENDPT3 = 0x19;      /* MIDI OUT, host -> device */
            USB0->USB0_ENDPT4 = 0x15;      /* MIDI IN, device -> host  */
            bdt_set_rx(BDI(3, RX, 0), midi_rx[0], sizeof midi_rx[0]);
            bdt_set_rx(BDI(3, RX, 1), midi_rx[1], sizeof midi_rx[1]);
            dbg_cfg_desc[0] = table[BDI(3, RX, 0)].desc;     /* BUG_HUNT 42 */
            dbg_cfg_desc[1] = table[BDI(3, RX, 1)].desc;
            dbg_cfg_count++;
#endif
        } else {
            USB0->USB0_ENDPT1 = 0;
            USB0->USB0_ENDPT2 = 0;
#if HAL_USB_MIDI
            USB0->USB0_ENDPT3 = 0;
            USB0->USB0_ENDPT4 = 0;
            midi_reset_internal(false);
#endif
            for (int i = 1; i <= NUM_ENDPOINTS; i++) {
                bdt_clear(BDI(i, RX, 0));
                bdt_clear(BDI(i, RX, 1));
                bdt_clear(BDI(i, TX, 0));
                bdt_clear(BDI(i, TX, 1));
            }
        }
        break;

    case 0x0880:                    /* GET_CONFIGURATION */
        reply[0] = configured ? 1 : 0;
        data = reply; datalen = 1;
        break;

    case 0x0080:                    /* GET_STATUS (device) */
        reply[0] = 0; reply[1] = 0;
        data = reply; datalen = 2;
        break;

    case 0x0082:                    /* GET_STATUS (endpoint) */
        reply[0] = 0; reply[1] = 0;
        {
            int ep = setup.wIndex & 0x7F;
            volatile uint8_t *reg = usb_endpt_reg(ep);
            if (reg == NULL) { endpoint0_stall(); return; }
            if (*reg & 0x02)
                reply[0] = 1;
        }
        data = reply; datalen = 2;
        break;

    case 0x0680:                    /* GET_DESCRIPTOR */
        switch (setup.wValue >> 8) {
        case 0x01:
            /* Host-visible proof that THIS ISR ran: bcdDevice = RRSS where
             * RR = bus resets handled, SS = SETUPs handled so far (this one
             * included).  Linux prints it as "bcdDevice=RR.SS" in hex. */
            memcpy(dev_desc_ram, dev_desc, sizeof dev_desc);
            dev_desc_ram[12] = stat_setups;
            dev_desc_ram[13] = stat_resets;
            data = dev_desc_ram; datalen = sizeof dev_desc;
            break;
        case 0x02: data = cfg_desc; datalen = sizeof cfg_desc; break;
        case 0x03:
            switch (setup.wValue & 0xFF) {
            case 0: data = str_lang; datalen = sizeof str_lang; break;
            case 1: data = str_mfr;  datalen = sizeof str_mfr;  break;
            case 2:
#if HAL_USB_MIDI
                data = str_prod_midi; datalen = sizeof str_prod_midi;
#else
                data = str_prod; datalen = sizeof str_prod;
#endif
                break;
            default: data = str_ser; datalen = sizeof str_ser; break;
            }
            break;
        default:
            endpoint0_stall(); return;
        }
        break;

    case 0x0A81:                    /* GET_INTERFACE (USB 2.0 Table 9-4) */
#if HAL_USB_MIDI
        if (setup.wIndex > 2u) { endpoint0_stall(); return; }
#else
        if (setup.wIndex > 0u) { endpoint0_stall(); return; }
#endif
        reply[0] = 0;
        data = reply; datalen = 1;
        break;

    case 0x0B01:                    /* SET_INTERFACE (USB 2.0 Table 9-4) */
#if HAL_USB_MIDI
        if (setup.wIndex > 2u || setup.wValue != 0u) { endpoint0_stall(); return; }
#else
        if (setup.wIndex > 0u || setup.wValue != 0u) { endpoint0_stall(); return; }
#endif
        dbg_set_if++;
        break;

    case 0x0102:                    /* CLEAR_FEATURE (endpoint) */
    case 0x0302:                    /* SET_FEATURE (endpoint) */
        {
            int ep = setup.wIndex & 0x7F;
            volatile uint8_t *reg = usb_endpt_reg(ep);
            if (ep == 0 || reg == NULL || setup.wValue != 0) {
                endpoint0_stall(); return;
            }
            if (setup.bRequest == 3)
                *reg |= 0x02;
            else {
                *reg &= (uint8_t)~0x02;
#if HAL_USB_MIDI
                if (ep == 3 && configured) {
                    bdt_set_rx(BDI(3, RX, 0), midi_rx[0], sizeof midi_rx[0]);
                    bdt_set_rx(BDI(3, RX, 1), midi_rx[1], sizeof midi_rx[1]);
                } else if (ep == 4 && configured) {
                    midi_ep4_clear_halt();
                }
#endif
            }
        }
        break;

    case 0x42C0: {                  /* vendor debug read: up to 256 bytes */
        /* Layout: see hal_debug.h. */
        volatile uint32_t *boot = (volatile uint32_t *)0x1FFF7FF0u;
        dbg_reply[0] = hal_debug_stage;
        dbg_reply[1] = hal_debug_sub;
        for (int i = 0; i < 3; i++) dbg_put32(2 + i * 4, boot[i]);
        dbg_put32(14, hal_build_id);

        /* SD slots 18..49 */
        for (int i = 0; i < 8; i++)
            dbg_put32(18 + i * 4, hal_debug_sd[i]);

        /* Video/EVE slots 50..89 (10 words, including the initial
         * REG_CMD_READ/WRITE inherited from the previous image). */
        for (int i = 0; i < 10; i++)
            dbg_put32(50 + i * 4, hal_debug_video[i]);

        /* Input/UART4 slots 90..121. */
        for (int i = 0; i < 8; i++)
            dbg_put32(90 + i * 4, hal_debug_input[i]);

        /* 122..125: RAM_G upload verification counters, low 16 bits =
         * retries, high 16 bits = uploads that still failed after the slow
         * retry. */
        dbg_put32(122, (hal_display_upload_retries & 0xFFFFu) |
                       ((hal_display_upload_failures & 0xFFFFu) << 16));
        dbg_reply[126] = stat_resets;
        dbg_reply[127] = stat_setups;

        /* Selftest slots 128..143: module 13 (audio) is extra[0..1];
         * extra[2] is the live SPI2 timeout count and extra[3] the max
         * REG_CMD_DL seen by the EVE writer. */
        hal_debug_extra[2] = hal_spi2_timeouts;
        hal_debug_extra[3] = hal_eve_cmd_dl_max;
        for (int i = 0; i < 4; i++)
            dbg_put32(128 + i * 4, hal_debug_extra[i]);

        /* Per-IRQ cost: count, entries/s, mean cycles, max cycles. */
        for (int i = 0; i < HAL_IRQ_COUNT; i++) {
            hal_irq_cost_t c;
            hal_irq_cost_get((uint32_t)i, &c);
            dbg_put32(144 + i * 16 + 0, c.count);
            dbg_put32(144 + i * 16 + 4, c.rate);
            dbg_put32(144 + i * 16 + 8, c.mean);
            dbg_put32(144 + i * 16 + 12, c.max);
        }

        /* I2C and pin-guard values: 224..239. */
        dbg_put32(224, hal_debug_i2c[0]);
        dbg_put32(228, hal_debug_i2c[1]);
        dbg_put32(232, hal_pin_fault_count);
        dbg_put32(236, hal_pin_fault);

        /* App-defined block: 240..255. */
        for (int i = 0; i < 4; i++)
            dbg_put32(240 + i * 4, hal_debug_misc[i]);

        data = dbg_reply;
        datalen = (setup.wLength < sizeof dbg_reply) ? setup.wLength : sizeof dbg_reply;
        break;
    }

    case 0x49C0: {                  /* snapshot stream: 60 data bytes + header */
        uint32_t idx = setup.wValue;
        uint32_t off = idx * HAL_DISPLAY_SNAP_STEP;
        if (off >= HAL_DISPLAY_SNAP_BYTES) {
            endpoint0_stall();
            return;
        }
        uint32_t n = HAL_DISPLAY_SNAP_BYTES - off;
        if (n > HAL_DISPLAY_SNAP_STEP) n = HAL_DISPLAY_SNAP_STEP;
        int rc = hal_display_snapshot_read(off, dbg_reply + 4, n);
        uint32_t magic;
        if (rc == 0) {
            magic = 0xA5A50000u | (idx & 0xFFFu);
            for (uint32_t i = 4 + n; i < 64u; i++) dbg_reply[i] = 0xFFu;
        } else if (rc == 1) {
            magic = 0xDEAD0000u | (idx & 0xFFFu);   /* EVE busy: retry */
            for (uint32_t i = 4; i < 64u; i++) dbg_reply[i] = 0xFFu;
        } else {
            magic = 0xBAD00000u | (idx & 0xFFFu);   /* no ready snapshot */
            for (uint32_t i = 4; i < 64u; i++) dbg_reply[i] = 0xFFu;
        }
        dbg_put32(0, magic);
        data = dbg_reply; datalen = 64;
        break;
    }

    case 0x4AC0: {                  /* snapshot control and status */
        uint32_t w0;
        if (setup.wValue == 0) {
            /* Defer CMD_SNAPSHOT submission to hal_usb_poll() so the USB ISR
             * never initiates EVE command transactions. */
            if (snap_req_pending) {
                w0 = 1u;
            } else {
                snap_req_err = 0u;
                snap_req_pending = 1u;
                w0 = 0u;
            }
        } else {
            int st;
            if (snap_req_pending)
                st = HAL_DISPLAY_SNAP_BUSY;
            else if (snap_req_err)
                st = HAL_DISPLAY_SNAP_ERROR;
            else
                st = hal_display_snapshot_state();
            w0 = ((uint32_t)st & 0xFu) |
                 ((uint32_t)hal_display_snapshot_rotate() << 8) |
                 (0x37u << 16);
        }
        dbg_put32(0, w0);
        dbg_put32(4, HAL_DISPLAY_SNAP_W |
                     ((uint32_t)HAL_DISPLAY_SNAP_H << 16));
        data = dbg_reply; datalen = 8;
        break;
    }

    case 0x4DC0: {                  /* EVE state dump: RAM_G/RAM_DL/registers */
        uint32_t idx = setup.wValue;
        uint32_t region = setup.wIndex;

        if (idx == 0xFFFFu) {       /* header */
            dbg_put32(0, HAL_EVE_DUMP_MAGIC);
            dbg_put32(4, 1u);       /* version */
            dbg_put32(8, HAL_EVE_DUMP_RAMG_SIZE);
            dbg_put32(12, HAL_EVE_DUMP_RAMDL_SIZE);
            dbg_put32(16, HAL_EVE_DUMP_REG_BASE);
            dbg_put32(20, HAL_EVE_DUMP_REG_SIZE);
            dbg_put32(24, HAL_EVE_DUMP_STEP);
            dbg_put32(28, 0u);
            data = dbg_reply;
            datalen = 32;
            break;
        }

        uint32_t base, size;
        if (region == 0) {
            base = HAL_EVE_DUMP_RAMG_BASE;
            size = HAL_EVE_DUMP_RAMG_SIZE;
        } else if (region == 1) {
            base = HAL_EVE_DUMP_RAMDL_BASE;
            size = HAL_EVE_DUMP_RAMDL_SIZE;
        } else if (region == 2) {
            base = HAL_EVE_DUMP_REG_BASE;
            size = HAL_EVE_DUMP_REG_SIZE;
        } else {
            endpoint0_stall();
            return;
        }

        uint32_t off = idx * HAL_EVE_DUMP_STEP;
        if (off >= size) {
            endpoint0_stall();
            return;
        }
        uint32_t n = size - off;
        if (n > HAL_EVE_DUMP_STEP) n = HAL_EVE_DUMP_STEP;

        int rc = hal_eve_dump_read(base + off, dbg_reply + 4, n);
        uint32_t magic = (rc == 0) ? 0xA5A50000u :
                         (rc == 1) ? 0xDEAD0000u : 0xBAD00000u;
        for (uint32_t i = 4u + n; i < 64u; i++)
            dbg_reply[i] = 0xFFu;
        dbg_put32(0, magic);
        data = dbg_reply;
        datalen = 64;
        break;
    }

    case 0x4BC0: {                  /* SD failure diagnostic (read-only) */
        dbg_put32(0, hal_sd_last_fail.irqstat);
        dbg_put32(4, hal_sd_last_fail.prsstat);
        dbg_put32(8, hal_sd_last_fail.micros);
        dbg_put32(12, hal_sd_last_fail.dwt_us);
        dbg_put32(16, hal_sd_last_fail.loops);
        dbg_put32(20, hal_sd_last_fail.code);
        dbg_put32(24, hal_sd_last_fail.block);
        dbg_put32(28, hal_sd_last_fail.sub);
        dbg_put32(32, hal_debug_sd[11]);   /* CMD25 R1 on start error */
        dbg_put32(36, hal_debug_sd[12]);   /* multi stall index         */
        for (int i = 0; i < 16; i++)
            dbg_put32(40 + i * 4, hal_sd_dbg[i]);
        data = dbg_reply; datalen = 104;
        break;
    }

    case 0x4EC0: {                  /* host command inject (hal_debug.h) */
        /* wValue/wIndex carry one command; the app drains the ring from its
         * main loop (hal_usb_inject_pop).  Kind 7 is a MIDI message and goes
         * straight into the USB-MIDI receive path, as if it came on EP3.
         * Reply: [accepted, ring entries free, 0, 0]. */
        uint8_t kind = (uint8_t)(setup.wValue & 0xFFu);
        uint8_t ok = 0;

        if (kind == 7) {
            uint8_t st = (uint8_t)(setup.wValue >> 8);
            uint8_t pkt[4] = { (uint8_t)(st >> 4), st,
                               (uint8_t)(setup.wIndex & 0x7Fu),
                               (uint8_t)((setup.wIndex >> 8) & 0x7Fu) };
#if HAL_USB_MIDI
            usb_midi_rx(pkt, 4);
            ok = 1;
#else
            (void)pkt;
#endif
        } else if (kind != 0) {
            uint8_t next = (uint8_t)((inj_head + 1u) & (INJ_CAP - 1u));
            if (next != inj_tail) {
                inj_q[inj_head][0] = setup.wValue;
                inj_q[inj_head][1] = setup.wIndex;
                inj_head = next;
                ok = 1;
            }
        }
        reply[0] = ok;
        reply[1] = (uint8_t)((inj_tail - inj_head - 1u) & (INJ_CAP - 1u));
        reply[2] = reply[3] = 0;
        data = reply; datalen = 4;
        break;
    }

    case 0x48C0: {                  /* app flash readback: 64 bytes per chunk */
        /* The app window is memory-mapped at 0x0.  wValue is the 64-byte
         * chunk index; 0xB1000 is exactly 11328 chunks.  This is the host
         * side of tools/play_flash.py's read-back verification.
         *
         * Copy through a RAM buffer: at off 0 the source pointer is NULL and
         * endpoint0_transmit() skips the copy for a NULL pointer, which would
         * send a stale USB buffer for the first chunk. */
        uint32_t off = (uint32_t)setup.wValue * 64u;
        if (off >= 0xB1000u) {
            endpoint0_stall();
            return;
        }
        uint32_t n = 0xB1000u - off;
        if (n > 64u) n = 64u;
        const volatile uint8_t *src = (const volatile uint8_t *)(uintptr_t)off;
        for (uint32_t i = 0; i < n; i++)
            flash_read_buf[i] = src[i];
        data = flash_read_buf;
        datalen = n;
        break;
    }

    default:
        endpoint0_stall();
        return;
    }

    usb_setup_send(data, datalen);
}

/* ------------------------------------------------------------- ISR ----- */

static volatile uint8_t *setup_buffer;

void hal_usb_handler(void)            /* IRQ53 */
{
    uint32_t irq_t0 = HAL_DWT_CYCCNT;
    uint8_t status = USB0->USB0_ISTAT;

    if (status & 0x01) {              /* USBRST */
        if (stat_resets != 255) stat_resets++;
        USB0->USB0_CTL = 0x02;        /* ODDRST: BDT pointer -> even */
        ep0_tx_bank = 0;
        configured = false;
        set_address_pending = false;
        ep0_tx_ptr = NULL;
        ep0_tx_len = 0;
        snap_req_pending = 0u;
        snap_req_err = 0u;

        bdt_set(BDI(0, RX, 0), ep0_rx[0], EP0_SIZE, DATA0);
        bdt_set(BDI(0, RX, 1), ep0_rx[1], EP0_SIZE, DATA0);
        bdt_clear(BDI(0, TX, 0));
        bdt_clear(BDI(0, TX, 1));
        USB0->USB0_ENDPT1 = 0;
        USB0->USB0_ENDPT2 = 0;
#if HAL_USB_MIDI
        USB0->USB0_ENDPT3 = 0;
        USB0->USB0_ENDPT4 = 0;
#endif
        for (int i = 1; i <= NUM_ENDPOINTS; i++) {
            bdt_clear(BDI(i, RX, 0));
            bdt_clear(BDI(i, RX, 1));
            bdt_clear(BDI(i, TX, 0));
            bdt_clear(BDI(i, TX, 1));
        }
#if HAL_USB_MIDI
        hal_usb_midi_reset();         /* ODDRST just ran: bank -> 0 */
#endif

        USB0->USB0_ENDPT0 = 0x0D;     /* RX | TX | handshake */
        USB0->USB0_ERRSTAT = 0xFF;
        USB0->USB0_ISTAT = 0xFF;
        USB0->USB0_ADDR = 0;

        USB0->USB0_ERREN = 0xFF;
        USB0->USB0_INTEN = 0x9F;      /* post-reset interrupt mask */
        USB0->USB0_CTL = 0x01;        /* USBENSOFEN */
        hal_irq_cost_add(HAL_IRQ_USB, HAL_DWT_CYCCNT - irq_t0);
        return;
    }

    if (status & 0x08) {              /* TOKDNE */
        int idx = (USB0->USB0_STAT >> 2) & 0x3F;
        uint32_t pid = bdt_pid(idx);
        int ep = idx >> 2;

        if (pid == 0x0D) {            /* SETUP received */
            setup_buffer = (volatile uint8_t *)(uintptr_t)table[idx].addr;
            setup.bmRequestType = setup_buffer[0];
            setup.bRequest      = setup_buffer[1];
            setup.wValue  = (uint16_t)(setup_buffer[2] | (setup_buffer[3] << 8));
            setup.wIndex  = (uint16_t)(setup_buffer[4] | (setup_buffer[5] << 8));
            setup.wLength = (uint16_t)(setup_buffer[6] | (setup_buffer[7] << 8));

            /* Give this OUT bank back for the next host packet. */
            bdt_set(idx, ep0_rx[idx & 1], EP0_SIZE, DATA1);

            /* The SIE's EP0 TX even/odd pointer flips after every completed IN
             * and is reset only by CTL.ODDRST.  Software must stay in
             * lock-step with it rather than resetting ep0_tx_bank to 0 on
             * every SETUP.
             *
             * If the previous control transfer was abandoned with exactly one
             * armed-but-unsent IN BDT, the SIE pointer is on that BDT (it
             * services banks in order), so resync to it before discarding. */
            {
                bool own0 = (table[BDI(0, TX, 0)].desc & BDT_OWN) != 0;
                bool own1 = (table[BDI(0, TX, 1)].desc & BDT_OWN) != 0;
                if (own0 && !own1) ep0_tx_bank = 0;
                else if (own1 && !own0) ep0_tx_bank = 1;
            }
            bdt_clear(BDI(0, TX, 0));
            bdt_clear(BDI(0, TX, 1));
            ep0_tx_ptr = NULL;
            ep0_tx_len = 0;
            ep0_tx_toggle = 1;        /* first IN after SETUP is DATA1 */
            stat_setups++;

            usb_setup_request();
            USB0->USB0_CTL = 0x01;    /* clear TXSUSPENDTOKENBUSY */
        }
        else if (pid == 0x09) {       /* IN completed */
#if HAL_USB_MIDI
            if (ep == 4) {
                midi_tx_busy = false;
                hal_usb_midi_pump();
            } else if (ep == 0)
#else
            if (ep == 0)
#endif
            {
                const uint8_t *p = ep0_tx_ptr;
                if (p) {
                    uint32_t size = ep0_tx_len > EP0_SIZE ? EP0_SIZE : ep0_tx_len;
                    endpoint0_transmit(p, size);
                    p += size;
                    ep0_tx_len = (uint16_t)(ep0_tx_len - size);
                    ep0_tx_ptr = (ep0_tx_len > 0 || size == EP0_SIZE) ? p : NULL;
                }
                if (set_address_pending) {
                    set_address_pending = false;
                    USB0->USB0_ADDR = set_address_value;
                }
            }
        }
        else if (pid == 0x01 || pid == 0x02) {  /* OUT completed */
            if (ep >= 0 && ep < 5) dbg_out_tok[ep]++;
            if (ep == 0) {
                /* Keep one OUT bank armed for the next setup/status. */
                bdt_set(idx, ep0_rx[idx & 1], EP0_SIZE, DATA1);
            } else if (ep == 2 && configured) {
                int n = (int)(table[idx].desc >> 16) & 0x3FF;
                uint8_t *buf = bulk_rx[idx & 1];

                /* Consume before re-arming so USB DMA cannot overwrite this
                 * ping-pong bank mid-read. */
                if (midi_sink && n > 0 && n <= (int)sizeof bulk_rx[0]) {
                    for (int i = 0; i + 3 < n; i += 4) {
                        int ci = buf[i] & 0x0F;
                        for (int j = 1; j <= 3 && ci > 0; j++, ci--)
                            if (buf[i + j]) midi_sink(buf[i + j]);
                    }
                }
                bdt_set_rx(idx, buf, sizeof bulk_rx[0]);
            }
#if HAL_USB_MIDI
            else if (ep == 3 && configured) {
                int n = (int)(table[idx].desc >> 16) & 0x3FF;
                uint8_t bank = (uint8_t)(idx & 1);
                usb_midi_rx(midi_rx[bank], n);
                bdt_set_rx(idx, midi_rx[bank], sizeof midi_rx[bank]);
            }
#endif
        }
        USB0->USB0_CTL = 0x01;        /* clear TXSUSPENDTOKENBUSY */
        USB0->USB0_ISTAT = 0x08;
    }

    if (status & 0x80) {              /* STALL */
        USB0->USB0_ENDPT0 = 0x0D;
        USB0->USB0_ISTAT = 0x80;
    }
    if (status & 0x02) {              /* ERROR */
        USB0->USB0_ERRSTAT = 0xFF;
        USB0->USB0_ISTAT = 0x02;
    }
    if (status & 0x04) {              /* SOF token */
        USB0->USB0_ISTAT = 0x04;
    }
    if (status & 0x10) {              /* SLEEP */
        USB0->USB0_ISTAT = 0x10;
    }

    hal_irq_cost_add(HAL_IRQ_USB, HAL_DWT_CYCCNT - irq_t0);
}

/* --------------------------------------------------------------- API ---- */

void hal_usb_init(void)
{
    hal_build_id = hal_app_id;
    SIM->SIM_SCGC4 |= SIM_SIM_SCGC4_USBOTG_MASK;
    /* USB regulator: SOPT1 (0x40047000) and SOPT1CFG (0x40047004). */
    SIM->SIM_SOPT1CFG |= SIM_SIM_SOPT1CFG_URWE_MASK;
    SIM->SIM_SOPT1 |= SIM_SIM_SOPT1_USBREGEN_MASK;
    /* Bus-master grant for the USB DMA engine (hardware writes
     * MPU_RGDAAC0 at 0x4000D800, not the USB OTG block). */
    *(volatile uint32_t *)0x4000D800u |= 0x03000000u;

    for (unsigned i = 0; i < sizeof table / sizeof table[0]; i++)
        bdt_clear((int)i);

    /* IRC48M clock recovery, as Teensy does for F_CPU >= 180 MHz. */
    USB0->USB0_CLK_RECOVER_IRC_EN = 0x03;
    USB0->USB0_CLK_RECOVER_CTRL = 0xA0;

    uint32_t b = (uint32_t)(uintptr_t)table;
    USB0->USB0_BDTPAGE1 = (uint8_t)(b >> 8);
    USB0->USB0_BDTPAGE2 = (uint8_t)(b >> 16);
    USB0->USB0_BDTPAGE3 = (uint8_t)(b >> 24);

    USB0->USB0_ISTAT = 0xFF;
    USB0->USB0_ERRSTAT = 0xFF;
    USB0->USB0_OTGISTAT = 0xFF;

    USB0->USB0_CTL = 0x01;            /* USBENSOFEN */
    USB0->USB0_USBCTRL = 0x00;
    USB0->USB0_INTEN = 0x01;          /* USBRST; the reset handler enables the rest */

    /* Let the IRC48M recovery settle before the host starts resetting. */
    for (volatile int i = 0; i < 200000; i++) { }

    /* Arm EP0 and enable TOKDNE before attach.  The reset ISR repeats this,
     * but if the first reset interrupt is late the host still gets a setup
     * buffer instead of a 5 s timeout (-110). */
    bdt_set(BDI(0, RX, 0), ep0_rx[0], EP0_SIZE, DATA0);
    bdt_set(BDI(0, RX, 1), ep0_rx[1], EP0_SIZE, DATA0);
    bdt_clear(BDI(0, TX, 0));
    bdt_clear(BDI(0, TX, 1));
    USB0->USB0_ENDPT0 = 0x0D;
    USB0->USB0_INTEN = 0x9F;

#if HAL_USB_MIDI
    hal_usb_midi_init();
#endif

    /* Attach: D+ pull-up.  The host reset then drives the sequence above. */
    USB0->USB0_CONTROL = 0x10;

    /* Configure SOPT2 for PLL-clocked USB and external bus. */
    SIM->SIM_SOPT2 = 0x020710C0;

    ((volatile uint8_t *)0xE000E400)[53] = 0x70;      /* USB IRQ priority */
    ((volatile uint32_t *)0xE000E100)[53 >> 5] = 1u << (53 & 31);
}

void hal_usb_set_midi_sink(void (*sink)(uint8_t byte))
{
    midi_sink = sink;
}

bool hal_usb_configured(void)
{
    return configured;
}

/* The app main loop polls this; the actual work is interrupt-driven. */
/* Mask only USB IRQ53 (and lower-urgency IRQs like PendSV 0xF0) via
 * BASEPRI_MAX so SysTick (0x20), UART4/PIT/WS2812 (0x40), and composer
 * Audio DMA (0x60) are never masked. */
static inline uint32_t usb_irq_lock(void)
{
#if defined(__arm__)
    uint32_t old;
    uint32_t prio = ((volatile uint8_t *)0xE000E400u)[53];
    if (prio == 0u) prio = 0x70u;
    __asm volatile (
        "mrs %0, basepri\n"
        "msr basepri_max, %1\n"
        "isb\n"
        : "=&r" (old)
        : "r" (prio)
        : "memory");
    return old;
#else
    return 0u;
#endif
}

static inline void usb_irq_unlock(uint32_t old)
{
#if defined(__arm__)
    __asm volatile (
        "msr basepri, %0\n"
        :: "r" (old)
        : "memory");
#else
    (void)old;
#endif
}

void hal_usb_poll(void)
{
    if (snap_req_pending) {
        /* Advance any in-flight snapshot out of BUSY first so a back-to-back
         * 0x4AC0 wValue=0 request cannot deadlock waiting for BUSY to clear. */
        if (hal_display_snapshot_state() != HAL_DISPLAY_SNAP_BUSY) {
            int rc = hal_display_snapshot();
            if (rc == 0 || rc < 0) {
                uint32_t lk = usb_irq_lock();
                if (snap_req_pending) {
                    snap_req_err = (rc < 0) ? 1u : 0u;
                    snap_req_pending = 0u;
                }
                usb_irq_unlock(lk);
            }
        }
    }
#if HAL_USB_MIDI
    hal_usb_midi_pump();
#endif
}

/* Send up to 64 raw bytes on the vendor bulk IN endpoint (EP1).  For
 * class-compliant USB-MIDI use hal_usb_midi_send_msg() (HAL_USB_MIDI=1). */
void hal_usb_midi_send(const uint8_t *bytes, int n)
{
#if HAL_USB_MIDI
    uint8_t *tx = vendor_tx;
#else
    static uint8_t tx[64];
#endif
    if (!configured || n <= 0 || n > 64) return;
    for (int i = 0; i < n; i++) tx[i] = bytes[i];
    bdt_set(BDI(1, TX, 0), tx, (uint16_t)n, DATA0);
}

#if HAL_USB_MIDI
/* --------------------------------------------------------- USB-MIDI class -- *
 * EP3 OUT carries host -> device 4-byte USB-MIDI event packets; EP4 IN
 * carries device -> host packets.  The packet format and the CIN/SysEx
 * handling are in libplay/src/midi.c (midi_usb_encode/midi_usb_decode).
 */

#define USB_MIDI_TX_PACKETS 128u
#define USB_MIDI_RX_PACKETS 64u   /* capacity 63 >= 32 (both 64 B ping-pong banks) */

static uint8_t midi_tx_ring[USB_MIDI_TX_PACKETS * 4u];
static volatile uint16_t midi_tx_head;
static volatile uint16_t midi_tx_tail;
static uint8_t midi_tx_bank;
static uint8_t midi_tx_toggle;
static midi_parser_t midi_usb_parser;   /* main-loop only (SysEx stays valid) */

static uint8_t midi_rx_ring[USB_MIDI_RX_PACKETS * 4u];
static volatile uint8_t midi_rx_head;
static volatile uint8_t midi_rx_tail;
static volatile uint8_t midi_rx_reset_pending;
static hal_usb_midi_stats_t midi_stats;

static inline uint32_t midi_irq_lock(void) { return usb_irq_lock(); }
static inline void midi_irq_unlock(uint32_t old) { usb_irq_unlock(old); }

static inline void midi_barrier(void)
{
#if defined(__arm__)
    __asm volatile ("dmb" ::: "memory");
#else
    __asm volatile ("" ::: "memory");
#endif
}

static void midi_tx_bank_resync(void)
{
    bool own0 = (table[BDI(4, TX, 0)].desc & BDT_OWN) != 0u;
    bool own1 = (table[BDI(4, TX, 1)].desc & BDT_OWN) != 0u;
    if (own0 && !own1) midi_tx_bank = 0u;
    else if (own1 && !own0) midi_tx_bank = 1u;
}

static void midi_ep4_clear_halt(void)
{
    midi_tx_bank_resync();
    bdt_clear(BDI(4, TX, 0));
    bdt_clear(BDI(4, TX, 1));
    midi_tx_toggle = 0u;
    midi_tx_busy = false;
    hal_usb_midi_pump();
}

static void midi_reset_internal(bool reset_bank)
{
    midi_tx_head = 0u;
    midi_tx_tail = 0u;
    if (reset_bank)
        midi_tx_bank = 0u;
    else
        midi_tx_bank_resync();
    midi_tx_toggle = 0u;
    midi_tx_busy = false;
    bdt_clear(BDI(4, TX, 0));
    bdt_clear(BDI(4, TX, 1));
    midi_rx_head = 0u;
    midi_rx_tail = 0u;
    /* Defer midi_parser_init() to hal_usb_midi_poll_msg() so an ISR reset
     * cannot zero the live SysEx buffer while the main loop reads it. */
    midi_rx_reset_pending = 1u;
    memset(&midi_stats, 0, sizeof(midi_stats));
}

void hal_usb_midi_reset(void)
{
    midi_reset_internal(true);
}

void hal_usb_midi_init(void)
{
    midi_parser_init(&midi_usb_parser);
    midi_reset_internal(true);
    midi_rx_reset_pending = 0u;
}

/* BUG_HUNT 42: after the very first enumeration following a power-up the EP3
 * receive descriptors (and EP2's) read all zero although SET_CONFIGURATION armed
 * them; a re-enumeration arms them and input then works.  Cause still unknown
 * (something clears BDT entries 8..13 after configuration).  Until it is found,
 * re-arm a configured, never-armed (or cleared) OUT endpoint from the main loop. */
static void usb_rearm_cleared_out(void)
{
    if (!configured) return;
    if (table[BDI(3, RX, 0)].desc == 0u && table[BDI(3, RX, 0)].addr == 0u &&
        table[BDI(3, RX, 1)].desc == 0u && table[BDI(3, RX, 1)].addr == 0u) {
        uint32_t lk = midi_irq_lock();
        if (configured &&
            table[BDI(3, RX, 0)].desc == 0u && table[BDI(3, RX, 0)].addr == 0u &&
            table[BDI(3, RX, 1)].desc == 0u && table[BDI(3, RX, 1)].addr == 0u) {
            bdt_set_rx(BDI(3, RX, 0), midi_rx[0], sizeof midi_rx[0]);
            bdt_set_rx(BDI(3, RX, 1), midi_rx[1], sizeof midi_rx[1]);
            dbg_heal++;
        }
        midi_irq_unlock(lk);
    }
}

void hal_usb_midi_pump(void)
{
    usb_rearm_cleared_out();
    uint32_t lk = midi_irq_lock();
    if (!configured || midi_tx_busy || midi_tx_head == midi_tx_tail) {
        midi_irq_unlock(lk);
        return;
    }

    uint16_t tail = midi_tx_tail;
    uint16_t head = midi_tx_head;
    int packets = 0;
    while (packets < 16 && tail != head) {
        memcpy(&midi_tx[packets * 4], &midi_tx_ring[tail * 4], 4);
        tail = (uint16_t)((tail + 1u) & (USB_MIDI_TX_PACKETS - 1u));
        packets++;
    }
    midi_tx_tail = tail;
    midi_tx_busy = true;
    bdt_set(BDI(4, TX, midi_tx_bank), midi_tx, (uint16_t)(packets * 4),
            midi_tx_toggle);
    midi_tx_bank ^= 1;
    midi_tx_toggle ^= 1;
    midi_irq_unlock(lk);
}

uint32_t hal_usb_midi_clock_count(void)
{
    return midi_clock_count;
}

uint32_t hal_usb_midi_last_clock_us(void)
{
    return midi_last_clock_us;
}

static inline void midi_tx_push_pkt(uint16_t *head, uint8_t b0, uint8_t b1,
                                    uint8_t b2, uint8_t b3)
{
    uint8_t *dst = &midi_tx_ring[*head * 4u];
    dst[0] = b0;
    dst[1] = b1;
    dst[2] = b2;
    dst[3] = b3;
    *head = (uint16_t)((*head + 1u) & (USB_MIDI_TX_PACKETS - 1u));
}

int hal_usb_midi_send_msg(const midi_msg_t *m)
{
    if (!configured || m == NULL) {
        return -1;
    }

    if (m->type == MIDI_MSG_SYSEX) {
        if (m->sysex == NULL || m->sysex_len < 2u ||
            m->sysex_len > MIDI_SYSEX_MAX) {
            return -1;
        }
        uint16_t n = (uint16_t)((m->sysex_len + 2u) / 3u);
        uint32_t lk = midi_irq_lock();
        uint16_t head = midi_tx_head;
        uint16_t tail = midi_tx_tail;
        uint16_t space = (uint16_t)((uint16_t)(tail - head - 1u) &
                                    (uint16_t)(USB_MIDI_TX_PACKETS - 1u));
        if (n > space) {
            midi_stats.tx_dropped++;
            midi_irq_unlock(lk);
            return -1;
        }
        uint16_t off = 0u;
        uint16_t left = m->sysex_len;
        while (left > 3u) {
            midi_tx_push_pkt(&head, 0x04u, m->sysex[off],
                             m->sysex[off + 1u], m->sysex[off + 2u]);
            off = (uint16_t)(off + 3u);
            left = (uint16_t)(left - 3u);
        }
        midi_tx_push_pkt(&head, (uint8_t)(0x04u + left), m->sysex[off],
                         (left > 1u) ? m->sysex[off + 1u] : 0u,
                         (left > 2u) ? m->sysex[off + 2u] : 0u);
        midi_tx_head = head;
        midi_stats.tx_packets += (uint32_t)n;
        midi_stats.tx_bytes += (uint32_t)n * 4u;
        midi_stats.tx_messages++;
        midi_irq_unlock(lk);

        hal_usb_midi_pump();
        return 0;
    }

    uint8_t pkt[4];
    int n = midi_usb_encode(0, m, pkt, sizeof(pkt));
    if (n != 1) {
        return -1;
    }

    uint32_t lk = midi_irq_lock();
    uint16_t head = midi_tx_head;
    uint16_t tail = midi_tx_tail;
    uint16_t space = (uint16_t)((uint16_t)(tail - head - 1u) &
                                (uint16_t)(USB_MIDI_TX_PACKETS - 1u));
    if (space < 1u) {
        midi_stats.tx_dropped++;
        midi_irq_unlock(lk);
        return -1;
    }
    midi_tx_push_pkt(&head, pkt[0], pkt[1], pkt[2], pkt[3]);
    midi_tx_head = head;
    midi_stats.tx_packets += 1u;
    midi_stats.tx_bytes += 4u;
    midi_stats.tx_messages++;
    midi_irq_unlock(lk);

    hal_usb_midi_pump();
    return 0;
}

static void usb_midi_rx(const uint8_t *data, int n)
{
    midi_stats.rx_bytes += (uint32_t)n;
    midi_stats.rx_packets += (uint32_t)(n / 4);

    for (int i = 0; i + 3 < n; i += 4) {
        uint8_t b0 = data[i];
        uint8_t cin = (uint8_t)(b0 & 0x0Fu);
        if ((b0 >> 4) == 0u && (cin == 0x0Fu || cin == 0x05u) &&
            data[i + 1] == 0xF8u) {
            midi_last_clock_us = (uint32_t)hal_micros();
            midi_clock_count++;
        }
        uint8_t head = midi_rx_head;
        uint8_t next = (uint8_t)((head + 1u) & (USB_MIDI_RX_PACKETS - 1u));
        if (next != midi_rx_tail) {
            uint8_t *dst = &midi_rx_ring[head * 4u];
            dst[0] = b0;
            dst[1] = data[i + 1];
            dst[2] = data[i + 2];
            dst[3] = data[i + 3];
            midi_barrier();
            midi_rx_head = next;
        } else {
            midi_stats.rx_dropped++;
        }
    }
}

int hal_usb_midi_poll_msg(midi_msg_t *out)
{
    if (!configured || out == NULL) {
        return 0;
    }

    for (;;) {
        uint8_t pkt[4];
        uint32_t lk = midi_irq_lock();
        if (midi_rx_reset_pending) {
            midi_rx_reset_pending = 0u;
            midi_irq_unlock(lk);
            midi_parser_init(&midi_usb_parser);
            continue;
        }
        uint8_t tail = midi_rx_tail;
        if (tail == midi_rx_head) {
            midi_irq_unlock(lk);
            return 0;
        }
        const uint8_t *src = &midi_rx_ring[tail * 4u];
        pkt[0] = src[0];
        pkt[1] = src[1];
        pkt[2] = src[2];
        pkt[3] = src[3];
        midi_barrier();
        midi_rx_tail = (uint8_t)((tail + 1u) & (USB_MIDI_RX_PACKETS - 1u));
        midi_irq_unlock(lk);

        int r = midi_usb_decode(&midi_usb_parser, 0, pkt, out);
        lk = midi_irq_lock();
        if (midi_rx_reset_pending) {
            /* A USBRST/SET_CONFIGURATION happened mid-decode: drop the stale
             * pre-reset result without touching the freshly zeroed stats. */
            midi_rx_reset_pending = 0u;
            midi_irq_unlock(lk);
            midi_parser_init(&midi_usb_parser);
            continue;
        }
        if (r == 1) {
            midi_stats.rx_messages++;
            midi_irq_unlock(lk);
            return 1;
        }
        if (r < 0) {
            midi_stats.rx_malformed++;
        }
        midi_irq_unlock(lk);
    }
}

int hal_usb_inject_pop(uint16_t *value, uint16_t *index)
{
    if (inj_tail == inj_head) return 0;
    *value = inj_q[inj_tail][0];
    *index = inj_q[inj_tail][1];
    inj_tail = (uint8_t)((inj_tail + 1u) & (INJ_CAP - 1u));
    return 1;
}

void hal_usb_midi_debug2(uint32_t out[8])
{
    out[0] = dbg_cfg_desc[0];            /* EP3 RX even desc right after arming  */
    out[1] = dbg_cfg_desc[1];
    out[2] = table[BDI(3, RX, 0)].desc;  /* now */
    out[3] = table[BDI(3, RX, 1)].desc;
    out[4] = table[BDI(3, RX, 0)].addr;
    out[5] = dbg_cfg_count | ((uint32_t)stat_resets << 8) | ((uint32_t)dbg_heal << 16);
    out[6] = table[BDI(2, RX, 0)].desc;  /* EP2 for comparison */
    out[7] = (uint32_t)USB0->USB0_ERRSTAT | ((uint32_t)USB0->USB0_STAT << 8) |
             ((uint32_t)USB0->USB0_ENDPT2 << 16);
}

void hal_usb_midi_debug(uint32_t out[6])
{
    out[0] = USB0->USB0_ENDPT3;
    out[1] = table[BDI(3, RX, 0)].desc;
    out[2] = table[BDI(3, RX, 1)].desc;
    out[3] = dbg_out_tok[2];
    out[4] = dbg_out_tok[3];
    out[5] = dbg_set_if;
}

void hal_usb_midi_get_stats(hal_usb_midi_stats_t *s)
{
    if (s == NULL) {
        return;
    }
    uint32_t lk = midi_irq_lock();
    *s = midi_stats;
    midi_irq_unlock(lk);
}
#endif /* HAL_USB_MIDI */
