/* SPDX-License-Identifier: MIT */
/* midi.h -- the shared MIDI byte layer (no hardware access).
 *
 * This is the pure-C half of the MIDI stack:
 *   - midi_parser_t: a byte-stream parser with running status, real-time
 *     interleaving and a fixed SysEx buffer;
 *   - midi_encoder_t: message -> DIN bytes, with optional running status;
 *   - midi_usb_encode / midi_usb_decode: USB-MIDI 1.0 event packets
 *     (cable number, CIN 0x2..0xF, SysEx split into CIN 4/5/6/7).
 *
 * The drivers (UART4 in hal_midi_uart.c, USB in hal_usb.c) own the rings and
 * the interrupts.  This file only turns bytes into messages and back, so it
 * is compiled and tested on the host as well as on the target.
 *
 * SysEx ownership: midi_parser_feed() and midi_usb_decode() return a
 * midi_msg_t whose sysex pointer points into the parser's fixed buffer.  It
 * stays valid until the next call that feeds the same parser.  Copy it if
 * you need to keep it.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Includes F0 and F7.  A 300-byte payload therefore needs 302 bytes. */
#define MIDI_SYSEX_MAX 302

typedef enum {
    MIDI_MSG_NONE = 0,
    MIDI_MSG_NOTE_OFF,
    MIDI_MSG_NOTE_ON,
    MIDI_MSG_POLY_AT,
    MIDI_MSG_CC,
    MIDI_MSG_PROGRAM,
    MIDI_MSG_CHANNEL_AT,
    MIDI_MSG_PITCH_BEND,
    MIDI_MSG_SONG_POSITION,
    MIDI_MSG_SONG_SELECT,
    MIDI_MSG_MTC_QUARTER_FRAME,
    MIDI_MSG_TUNE_REQUEST,
    MIDI_MSG_CLOCK,
    MIDI_MSG_START,
    MIDI_MSG_CONTINUE,
    MIDI_MSG_STOP,
    MIDI_MSG_ACTIVE_SENSING,
    MIDI_MSG_RESET,
    MIDI_MSG_SYSEX,
} midi_msg_type_t;

typedef struct {
    midi_msg_type_t type;
    uint8_t channel;        /* 0..15 for channel messages, 0 otherwise      */
    uint8_t data1;          /* note, CC, program, MTC, song-select value    */
    uint8_t data2;          /* velocity, CC value, pitch-bend MSB           */
    uint16_t value;         /* 14-bit pitch bend / song position, 0..16383 */
    const uint8_t *sysex;   /* MIDI_MSG_SYSEX: F0 ... F7                    */
    uint16_t sysex_len;     /* includes F0 and F7                           */
    bool overflow;          /* SysEx was longer than MIDI_SYSEX_MAX         */
} midi_msg_t;

typedef struct {
    uint8_t running_status; /* last channel status, 0 when none             */
    uint8_t status;         /* status of the message being assembled        */
    uint8_t data[2];
    uint8_t data_count;
    uint8_t expected;       /* data bytes needed for the current status     */
    bool in_sysex;
    uint16_t sysex_len;
    uint8_t sysex[MIDI_SYSEX_MAX];
    bool sysex_overflow;
    uint32_t rx_bytes;
    uint32_t messages;
    uint32_t dropped;       /* stray data bytes / aborted messages          */
    uint32_t malformed;     /* bad USB packets                              */
} midi_parser_t;

typedef struct {
    bool running_status;    /* omit a repeated channel status byte          */
    uint8_t last_status;
} midi_encoder_t;

void midi_parser_init(midi_parser_t *p);

/* Feed one byte.  Returns 1 and fills *out when a complete message is ready;
 * returns 0 when more bytes are needed.  Real-time bytes are returned
 * immediately and do not disturb a partially assembled message or SysEx. */
int midi_parser_feed(midi_parser_t *p, uint8_t byte, midi_msg_t *out);

void midi_encoder_init(midi_encoder_t *e, bool running_status);

/* Encode one message to DIN bytes.  Returns the byte count, or -1 if the
 * message cannot be encoded or the output buffer is too small. */
int midi_encode(midi_encoder_t *e, const midi_msg_t *m, uint8_t *out,
                size_t cap);

/* Encode one message to USB-MIDI 1.0 event packets (4 bytes each).  Returns
 * the packet count, or -1 if the message cannot be encoded or the buffer is
 * too small.  cable is 0..15. */
int midi_usb_encode(uint8_t cable, const midi_msg_t *m, uint8_t *out,
                    size_t cap);

/* Decode one 4-byte USB-MIDI event packet.  cable is the expected cable
 * number (0..15) or 0xFF for any.  Returns 1 and fills *out when a complete
 * message is ready, 0 when the packet was a fragment or belonged to another
 * cable, and -1 for a malformed packet. */
int midi_usb_decode(midi_parser_t *p, uint8_t cable, const uint8_t *packet,
                    midi_msg_t *out);

const char *midi_msg_name(midi_msg_type_t type);
