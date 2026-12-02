/* SPDX-License-Identifier: MIT */
/* sim_midi.c -- replaces hal_midi_uart.c (DIN on UART4) and hal_usb_midi.c
 * (USB-MIDI EP3/EP4) with one ALSA MIDI (snd_seq) client, "Play Sim", with two
 * ports: "DIN" and "USB".
 *
 * The real midi.c does the byte work: outgoing messages are encoded with
 * midi_encode() (as the UART driver does) and incoming bytes go through
 * midi_parser_feed() (as the UART RX IRQ does).  midi_port.c is the real
 * router above both.  Everything runs on the app thread.
 */
#include "sim.h"
#include "midi.h"
#include "hal_midi_uart.h"
#include "hal_usb_midi.h"

#include <alsa/asoundlib.h>
#include <stdio.h>
#include <string.h>

enum { P_DIN = 0, P_USB = 1 };

static snd_seq_t *seq;
static int port[2] = { -1, -1 };
static snd_midi_event_t *enc_ev, *dec_ev;
static midi_parser_t parser[2];
static midi_encoder_t encoder[2];
static char status[96] = "MIDI: not started";

#define MQ 256
static midi_msg_t inq[2][MQ];
static int in_h[2], in_t[2];
static hal_midi_uart_stats_t ustat;
static hal_usb_midi_stats_t bstat;
static uint32_t last_clock_us;

static void open_alsa(void)
{
    if (seq) return;
    if (snd_seq_open(&seq, "default", SND_SEQ_OPEN_DUPLEX, SND_SEQ_NONBLOCK) < 0) {
        seq = 0;
        snprintf(status, sizeof status, "MIDI: no ALSA MIDI (snd_seq)");
        return;
    }
    snd_seq_set_client_name(seq, "Play Sim");
    unsigned caps = SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ |
                    SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE;
    unsigned type = SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION;
    port[P_DIN] = snd_seq_create_simple_port(seq, "DIN", caps, type);
    port[P_USB] = snd_seq_create_simple_port(seq, "USB", caps, type);
    snd_midi_event_new(256, &enc_ev);
    snd_midi_event_new(256, &dec_ev);
    snd_midi_event_no_status(dec_ev, 1);
    for (int i = 0; i < 2; i++) {
        midi_parser_init(&parser[i]);
        midi_encoder_init(&encoder[i], false);
    }
    snprintf(status, sizeof status, "MIDI: ALSA client %d \"Play Sim\" (DIN, USB)",
             snd_seq_client_id(seq));
}

const char *sim_midi_status(void) { return status; }

static int send(int p, const midi_msg_t *m)
{
    open_alsa();
    if (!seq) return -1;
    uint8_t buf[MIDI_SYSEX_MAX + 8];
    int n = midi_encode(&encoder[p], m, buf, sizeof buf);
    if (n <= 0) return -1;
    snd_midi_event_reset_encode(enc_ev);
    for (int i = 0; i < n; i++) {
        snd_seq_event_t ev;
        snd_seq_ev_clear(&ev);
        if (snd_midi_event_encode_byte(enc_ev, buf[i], &ev) == 1) {
            snd_seq_ev_set_source(&ev, port[p]);
            snd_seq_ev_set_subs(&ev);
            snd_seq_ev_set_direct(&ev);
            snd_seq_event_output_direct(seq, &ev);
        }
    }
    if (p == P_DIN) { ustat.tx_bytes += (uint32_t)n; ustat.tx_messages++; }
    else            { bstat.tx_bytes += (uint32_t)n; bstat.tx_messages++; }
    return 0;
}

static void pump(void)
{
    open_alsa();
    if (!seq) return;
    snd_seq_event_t *ev;
    while (snd_seq_event_input_pending(seq, 1) > 0 && snd_seq_event_input(seq, &ev) >= 0 && ev) {
        int p = (ev->dest.port == port[P_USB]) ? P_USB : P_DIN;
        uint8_t buf[512];
        snd_midi_event_reset_decode(dec_ev);
        long n = snd_midi_event_decode(dec_ev, buf, sizeof buf, ev);
        for (long i = 0; i < n; i++) {
            midi_msg_t m;
            if (p == P_DIN) ustat.rx_bytes++; else bstat.rx_bytes++;
            if (midi_parser_feed(&parser[p], buf[i], &m)) {
                if (m.type == MIDI_MSG_CLOCK && p == P_DIN) last_clock_us = (uint32_t)sim_now_us();
                int next = (in_h[p] + 1) % MQ;
                if (next == in_t[p]) {
                    if (p == P_DIN) ustat.rx_dropped++; else bstat.rx_dropped++;
                    continue;
                }
                inq[p][in_h[p]] = m;
                in_h[p] = next;
                if (p == P_DIN) ustat.rx_messages++; else bstat.rx_messages++;
            }
        }
    }
}

static int poll_msg(int p, midi_msg_t *out)
{
    pump();
    if (in_t[p] == in_h[p]) return 0;
    *out = inq[p][in_t[p]];
    in_t[p] = (in_t[p] + 1) % MQ;
    return 1;
}

/* ---- hal_midi_uart.h ----------------------------------------------------- */
void hal_midi_uart_init(void) { open_alsa(); }
void hal_midi_uart_handler(void) { }
int  hal_midi_uart_send(const midi_msg_t *m) { return send(P_DIN, m); }
int  hal_midi_uart_poll(midi_msg_t *out) { return poll_msg(P_DIN, out); }
void hal_midi_uart_stats(hal_midi_uart_stats_t *s) { *s = ustat; }
uint32_t hal_midi_uart_last_clock_us(void) { return last_clock_us; }
uint32_t hal_midi_uart_clock_count(void) { return 0; }
uint32_t hal_usb_midi_clock_count(void) { return 0; }
uint32_t hal_usb_midi_last_clock_us(void) { return 0; }

/* ---- hal_usb_midi.h ------------------------------------------------------ */
void hal_usb_midi_init(void) { open_alsa(); }
void hal_usb_midi_reset(void) { }
void hal_usb_midi_pump(void) { }
int  hal_usb_midi_send_msg(const midi_msg_t *m) { return send(P_USB, m); }
int  hal_usb_midi_poll_msg(midi_msg_t *out) { return poll_msg(P_USB, out); }
void hal_usb_midi_get_stats(hal_usb_midi_stats_t *s) { *s = bstat; }
