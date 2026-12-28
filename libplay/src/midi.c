/* SPDX-License-Identifier: MIT */
/* libplay: midi
 * Rules: pure C, no hardware access; host-tested by make midi-test
 * Public API: midi_parser_init/feed, midi_encoder_init/encode,
 *             midi_usb_encode(), midi_usb_decode()
 */
/* midi.c -- the shared MIDI byte layer.  See midi.h for the contract.
 *
 * No hardware access, no allocation, no globals: the parser and encoder are
 * plain structs so the UART4 IRQ, the USB handler and the host tests can use
 * the same code.
 */
#include "midi.h"

#include <string.h>

static bool is_channel_status(uint8_t b)
{
    return b >= 0x80 && b < 0xF0;
}

static bool is_realtime(uint8_t b)
{
    return b >= 0xF8;
}

static uint8_t channel_expected(uint8_t status)
{
    uint8_t kind = status & 0xF0;
    return (kind == 0xC0 || kind == 0xD0) ? 1u : 2u;
}

static void msg_init(midi_msg_t *m)
{
    memset(m, 0, sizeof(*m));
}

const char *midi_msg_name(midi_msg_type_t type)
{
    switch (type) {
    case MIDI_MSG_NONE:             return "none";
    case MIDI_MSG_NOTE_OFF:         return "note-off";
    case MIDI_MSG_NOTE_ON:          return "note-on";
    case MIDI_MSG_POLY_AT:          return "poly-at";
    case MIDI_MSG_CC:               return "cc";
    case MIDI_MSG_PROGRAM:          return "program";
    case MIDI_MSG_CHANNEL_AT:       return "channel-at";
    case MIDI_MSG_PITCH_BEND:       return "pitch-bend";
    case MIDI_MSG_SONG_POSITION:    return "song-position";
    case MIDI_MSG_SONG_SELECT:      return "song-select";
    case MIDI_MSG_MTC_QUARTER_FRAME:return "mtc-quarter-frame";
    case MIDI_MSG_TUNE_REQUEST:     return "tune-request";
    case MIDI_MSG_CLOCK:            return "clock";
    case MIDI_MSG_START:            return "start";
    case MIDI_MSG_CONTINUE:         return "continue";
    case MIDI_MSG_STOP:             return "stop";
    case MIDI_MSG_ACTIVE_SENSING:   return "active-sensing";
    case MIDI_MSG_RESET:            return "reset";
    case MIDI_MSG_SYSEX:            return "sysex";
    }
    return "?";
}

void midi_parser_init(midi_parser_t *p)
{
    memset(p, 0, sizeof(*p));
}

static int finish_message(midi_parser_t *p, midi_msg_t *out)
{
    uint8_t status = p->status;
    uint8_t d1 = p->data[0];
    uint8_t d2 = (p->expected > 1u) ? p->data[1] : 0u;

    msg_init(out);
    out->channel = (uint8_t)(status & 0x0F);
    out->data1 = d1;
    out->data2 = d2;

    if (is_channel_status(status)) {
        switch (status & 0xF0) {
        case 0x80:
            out->type = MIDI_MSG_NOTE_OFF;
            break;
        case 0x90:
            /* Note on with velocity 0 is note off on input. */
            out->type = (d2 == 0u) ? MIDI_MSG_NOTE_OFF : MIDI_MSG_NOTE_ON;
            break;
        case 0xA0:
            out->type = MIDI_MSG_POLY_AT;
            break;
        case 0xB0:
            out->type = MIDI_MSG_CC;
            break;
        case 0xC0:
            out->type = MIDI_MSG_PROGRAM;
            break;
        case 0xD0:
            out->type = MIDI_MSG_CHANNEL_AT;
            break;
        case 0xE0:
            out->type = MIDI_MSG_PITCH_BEND;
            out->value = (uint16_t)(d1 | ((uint16_t)d2 << 7));
            break;
        default:
            p->malformed++;
            return 0;
        }
    } else {
        out->channel = 0;
        switch (status) {
        case 0xF1:
            out->type = MIDI_MSG_MTC_QUARTER_FRAME;
            break;
        case 0xF2:
            out->type = MIDI_MSG_SONG_POSITION;
            out->value = (uint16_t)(d1 | ((uint16_t)d2 << 7));
            break;
        case 0xF3:
            out->type = MIDI_MSG_SONG_SELECT;
            break;
        default:
            p->malformed++;
            return 0;
        }
    }

    p->status = 0;
    p->expected = 0;
    p->data_count = 0;
    p->messages++;
    return 1;
}

int midi_parser_feed(midi_parser_t *p, uint8_t b, midi_msg_t *out)
{
    if (p == NULL || out == NULL) {
        return 0;
    }

    p->rx_bytes++;

    /* Real-time messages are emitted immediately and never disturb a
     * partially assembled message or a SysEx. */
    if (is_realtime(b)) {
        msg_init(out);
        switch (b) {
        case 0xF8: out->type = MIDI_MSG_CLOCK; break;
        case 0xFA: out->type = MIDI_MSG_START; break;
        case 0xFB: out->type = MIDI_MSG_CONTINUE; break;
        case 0xFC: out->type = MIDI_MSG_STOP; break;
        case 0xFE: out->type = MIDI_MSG_ACTIVE_SENSING; break;
        case 0xFF: out->type = MIDI_MSG_RESET; break;
        default:
            /* 0xF9 and 0xFD are undefined. */
            p->dropped++;
            return 0;
        }
        p->messages++;
        return 1;
    }

    if (b == 0xF0) {
        if (p->in_sysex) {
            p->dropped++;           /* restart of an unfinished SysEx */
        }
        if (p->status != 0 || p->data_count != 0) {
            p->dropped++;           /* SysEx start aborts a channel message */
        }
        p->running_status = 0;
        p->status = 0;
        p->data_count = 0;
        p->expected = 0;
        p->in_sysex = true;
        p->sysex_len = 0;
        p->sysex_overflow = false;
        p->sysex[p->sysex_len++] = 0xF0;
        return 0;
    }

    if (b == 0xF7) {
        if (!p->in_sysex) {
            /* Per MIDI 1.0, System Common (0xF0..0xF7) cancels running status. */
            p->running_status = 0;
            p->status = 0;
            p->data_count = 0;
            p->expected = 0;
            p->dropped++;           /* stray end */
            return 0;
        }
        if (p->sysex_len < MIDI_SYSEX_MAX) {
            p->sysex[p->sysex_len++] = 0xF7;
        } else {
            p->sysex_overflow = true;
        }
        p->in_sysex = false;
        msg_init(out);
        out->type = MIDI_MSG_SYSEX;
        out->sysex = p->sysex;
        out->sysex_len = p->sysex_len;
        out->overflow = p->sysex_overflow;
        p->messages++;
        return 1;
    }

    if (p->in_sysex) {
        if (b < 0x80) {
            if (p->sysex_len < MIDI_SYSEX_MAX) {
                p->sysex[p->sysex_len++] = b;
            } else {
                p->sysex_overflow = true;
            }
            return 0;
        }
        /* A non-real-time status aborts the SysEx and starts a new message. */
        p->in_sysex = false;
        p->sysex_overflow = false;
        p->dropped++;
        /* fall through */
    }

    if (b & 0x80) {
        if (p->status != 0 || p->data_count != 0) {
            p->dropped++;           /* status in the middle of a message */
        }
        if (is_channel_status(b)) {
            p->running_status = b;
            p->status = b;
            p->data_count = 0;
            p->expected = channel_expected(b);
            return 0;
        }

        /* System common: cancels running status. */
        p->running_status = 0;
        p->status = b;
        p->data_count = 0;
        switch (b) {
        case 0xF1:
            p->expected = 1;
            return 0;
        case 0xF2:
            p->expected = 2;
            return 0;
        case 0xF3:
            p->expected = 1;
            return 0;
        case 0xF6:
            msg_init(out);
            out->type = MIDI_MSG_TUNE_REQUEST;
            p->status = 0;
            p->expected = 0;
            p->messages++;
            return 1;
        default:
            /* 0xF4 and 0xF5 are undefined. */
            p->status = 0;
            p->expected = 0;
            p->dropped++;
            return 0;
        }
    }

    /* Data byte. */
    if (p->status == 0 && p->running_status == 0) {
        p->dropped++;
        return 0;
    }
    if (p->status == 0) {
        p->status = p->running_status;
        p->expected = channel_expected(p->status);
        p->data_count = 0;
    }
    if (p->data_count < 2) {
        p->data[p->data_count] = b;
    }
    p->data_count++;
    if (p->data_count < p->expected) {
        return 0;
    }
    return finish_message(p, out);
}

void midi_encoder_init(midi_encoder_t *e, bool running_status)
{
    memset(e, 0, sizeof(*e));
    e->running_status = running_status;
}

static int put_byte(uint8_t *out, size_t cap, int *n, uint8_t b)
{
    if ((size_t)*n >= cap) {
        return -1;
    }
    out[(*n)++] = b;
    return 0;
}

static int encode_one(uint8_t b, uint8_t *out, size_t cap)
{
    if (cap < 1u) {
        return -1;
    }
    out[0] = b;
    return 1;
}

static int put_status(midi_encoder_t *e, uint8_t status, uint8_t *out,
                      size_t cap, int *n)
{
    if (e->running_status && e->last_status == status) {
        return 0;
    }
    if (put_byte(out, cap, n, status) != 0) {
        return -1;
    }
    e->last_status = status;
    return 0;
}

static int encode_channel(midi_encoder_t *e, uint8_t status, uint8_t d1,
                          uint8_t d2, uint8_t *out, size_t cap)
{
    int n = 0;
    if (put_status(e, status, out, cap, &n) != 0) {
        return -1;
    }
    if (put_byte(out, cap, &n, (uint8_t)(d1 & 0x7F)) != 0) {
        return -1;
    }
    if ((status & 0xF0) != 0xC0 && (status & 0xF0) != 0xD0) {
        if (put_byte(out, cap, &n, (uint8_t)(d2 & 0x7F)) != 0) {
            return -1;
        }
    }
    return n;
}

static int encode_system(uint8_t status, uint8_t d1, uint8_t d2,
                         uint8_t *out, size_t cap)
{
    int n = 0;
    if (put_byte(out, cap, &n, status) != 0) {
        return -1;
    }
    switch (status) {
    case 0xF1:
    case 0xF3:
        if (put_byte(out, cap, &n, (uint8_t)(d1 & 0x7F)) != 0) {
            return -1;
        }
        break;
    case 0xF2:
        if (put_byte(out, cap, &n, (uint8_t)(d1 & 0x7F)) != 0) {
            return -1;
        }
        if (put_byte(out, cap, &n, (uint8_t)(d2 & 0x7F)) != 0) {
            return -1;
        }
        break;
    default:
        break;
    }
    return n;
}

int midi_encode(midi_encoder_t *e, const midi_msg_t *m, uint8_t *out,
                size_t cap)
{
    if (e == NULL || m == NULL || out == NULL) {
        return -1;
    }

    switch (m->type) {
    case MIDI_MSG_NOTE_OFF:
        return encode_channel(e, (uint8_t)(0x80 | (m->channel & 0x0F)),
                              m->data1, m->data2, out, cap);
    case MIDI_MSG_NOTE_ON:
        return encode_channel(e, (uint8_t)(0x90 | (m->channel & 0x0F)),
                              m->data1, m->data2, out, cap);
    case MIDI_MSG_POLY_AT:
        return encode_channel(e, (uint8_t)(0xA0 | (m->channel & 0x0F)),
                              m->data1, m->data2, out, cap);
    case MIDI_MSG_CC:
        return encode_channel(e, (uint8_t)(0xB0 | (m->channel & 0x0F)),
                              m->data1, m->data2, out, cap);
    case MIDI_MSG_PROGRAM:
        return encode_channel(e, (uint8_t)(0xC0 | (m->channel & 0x0F)),
                              m->data1, 0, out, cap);
    case MIDI_MSG_CHANNEL_AT:
        return encode_channel(e, (uint8_t)(0xD0 | (m->channel & 0x0F)),
                              m->data1, 0, out, cap);
    case MIDI_MSG_PITCH_BEND:
        return encode_channel(e, (uint8_t)(0xE0 | (m->channel & 0x0F)),
                              (uint8_t)(m->value & 0x7F),
                              (uint8_t)((m->value >> 7) & 0x7F), out, cap);
    case MIDI_MSG_SONG_POSITION:
        e->last_status = 0;
        return encode_system(0xF2, (uint8_t)(m->value & 0x7F),
                             (uint8_t)((m->value >> 7) & 0x7F), out, cap);
    case MIDI_MSG_SONG_SELECT:
        e->last_status = 0;
        return encode_system(0xF3, m->data1, 0, out, cap);
    case MIDI_MSG_MTC_QUARTER_FRAME:
        e->last_status = 0;
        return encode_system(0xF1, m->data1, 0, out, cap);
    case MIDI_MSG_TUNE_REQUEST:
        e->last_status = 0;
        return encode_system(0xF6, 0, 0, out, cap);
    case MIDI_MSG_CLOCK:
        return encode_one(0xF8, out, cap);
    case MIDI_MSG_START:
        return encode_one(0xFA, out, cap);
    case MIDI_MSG_CONTINUE:
        return encode_one(0xFB, out, cap);
    case MIDI_MSG_STOP:
        return encode_one(0xFC, out, cap);
    case MIDI_MSG_ACTIVE_SENSING:
        return encode_one(0xFE, out, cap);
    case MIDI_MSG_RESET:
        return encode_one(0xFF, out, cap);
    case MIDI_MSG_SYSEX:
        if (m->sysex == NULL || m->sysex_len < 2 ||
            m->sysex_len > MIDI_SYSEX_MAX) {
            return -1;
        }
        if (cap < (size_t)m->sysex_len) {
            return -1;
        }
        memcpy(out, m->sysex, m->sysex_len);
        e->last_status = 0;
        return m->sysex_len;
    case MIDI_MSG_NONE:
    default:
        return -1;
    }
}

static int put_packet(uint8_t cable, uint8_t cin, uint8_t b1, uint8_t b2,
                      uint8_t b3, uint8_t *out, size_t cap, int *n)
{
    if ((size_t)(*n + 4) > cap) {
        return -1;
    }
    out[*n + 0] = (uint8_t)(((cable & 0x0F) << 4) | (cin & 0x0F));
    out[*n + 1] = b1;
    out[*n + 2] = b2;
    out[*n + 3] = b3;
    *n += 4;
    return 0;
}

int midi_usb_encode(uint8_t cable, const midi_msg_t *m, uint8_t *out,
                    size_t cap)
{
    if (m == NULL || out == NULL || cable > 15) {
        return -1;
    }

    int n = 0;
    switch (m->type) {
    case MIDI_MSG_NOTE_OFF:
        if (put_packet(cable, 0x8, (uint8_t)(0x80 | (m->channel & 0x0F)),
                       m->data1, m->data2, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_NOTE_ON:
        if (put_packet(cable, 0x9, (uint8_t)(0x90 | (m->channel & 0x0F)),
                       m->data1, m->data2, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_POLY_AT:
        if (put_packet(cable, 0xA, (uint8_t)(0xA0 | (m->channel & 0x0F)),
                       m->data1, m->data2, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_CC:
        if (put_packet(cable, 0xB, (uint8_t)(0xB0 | (m->channel & 0x0F)),
                       m->data1, m->data2, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_PROGRAM:
        if (put_packet(cable, 0xC, (uint8_t)(0xC0 | (m->channel & 0x0F)),
                       m->data1, 0, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_CHANNEL_AT:
        if (put_packet(cable, 0xD, (uint8_t)(0xD0 | (m->channel & 0x0F)),
                       m->data1, 0, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_PITCH_BEND:
        if (put_packet(cable, 0xE, (uint8_t)(0xE0 | (m->channel & 0x0F)),
                       (uint8_t)(m->value & 0x7F),
                       (uint8_t)((m->value >> 7) & 0x7F),
                       out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_SONG_POSITION:
        if (put_packet(cable, 0x3, 0xF2, (uint8_t)(m->value & 0x7F),
                       (uint8_t)((m->value >> 7) & 0x7F),
                       out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_SONG_SELECT:
        if (put_packet(cable, 0x2, 0xF3, m->data1, 0, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_MTC_QUARTER_FRAME:
        if (put_packet(cable, 0x2, 0xF1, m->data1, 0, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_TUNE_REQUEST:
        /* USB-MIDI 1.0 Table 4-1: 1-byte System Common (0xF6) uses CIN 0x5. */
        if (put_packet(cable, 0x5, 0xF6, 0, 0, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_CLOCK:
        if (put_packet(cable, 0xF, 0xF8, 0, 0, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_START:
        if (put_packet(cable, 0xF, 0xFA, 0, 0, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_CONTINUE:
        if (put_packet(cable, 0xF, 0xFB, 0, 0, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_STOP:
        if (put_packet(cable, 0xF, 0xFC, 0, 0, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_ACTIVE_SENSING:
        if (put_packet(cable, 0xF, 0xFE, 0, 0, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_RESET:
        if (put_packet(cable, 0xF, 0xFF, 0, 0, out, cap, &n) != 0) {
            return -1;
        }
        return n / 4;
    case MIDI_MSG_SYSEX:
        if (m->sysex == NULL || m->sysex_len < 2 ||
            m->sysex_len > MIDI_SYSEX_MAX) {
            return -1;
        }
        {
            uint16_t off = 0;
            uint16_t left = m->sysex_len;
            while (left > 3u) {
                if (put_packet(cable, 0x4, m->sysex[off],
                               m->sysex[off + 1], m->sysex[off + 2],
                               out, cap, &n) != 0) {
                    return -1;
                }
                off = (uint16_t)(off + 3u);
                left = (uint16_t)(left - 3u);
            }
            if (left == 0u) {
                return -1;          /* cannot happen with len > 0 */
            }
            uint8_t cin = (uint8_t)(0x4u + left); /* 1->5, 2->6, 3->7 */
            uint8_t b1 = m->sysex[off];
            uint8_t b2 = (left > 1u) ? m->sysex[off + 1] : 0u;
            uint8_t b3 = (left > 2u) ? m->sysex[off + 2] : 0u;
            if (put_packet(cable, cin, b1, b2, b3, out, cap, &n) != 0) {
                return -1;
            }
        }
        return n / 4;
    case MIDI_MSG_NONE:
    default:
        return -1;
    }
}

static int feed_all(midi_parser_t *p, const uint8_t *bytes, int count,
                    midi_msg_t *out)
{
    int got = 0;
    for (int i = 0; i < count; i++) {
        if (midi_parser_feed(p, bytes[i], out)) {
            got = 1;
        }
    }
    return got;
}

int midi_usb_decode(midi_parser_t *p, uint8_t cable, const uint8_t *packet,
                    midi_msg_t *out)
{
    if (p == NULL || packet == NULL || out == NULL) {
        return -1;
    }

    uint8_t cin = (uint8_t)(packet[0] & 0x0F);
    uint8_t pkt_cable = (uint8_t)(packet[0] >> 4);
    if (cable != 0xFF && pkt_cable != cable) {
        return 0;                   /* not ours */
    }

    uint8_t status = packet[1];
    uint8_t d1 = packet[2];
    uint8_t d2 = packet[3];

    switch (cin) {
    case 0x2:                       /* 2-byte system common */
        if (status != 0xF1 && status != 0xF3) {
            p->malformed++;
            return -1;
        }
        {
            uint8_t b[2] = { status, d1 };
            return feed_all(p, b, 2, out);
        }
    case 0x3:                       /* 3-byte system common */
        if (status != 0xF2) {
            p->malformed++;
            return -1;
        }
        {
            uint8_t b[3] = { status, d1, d2 };
            return feed_all(p, b, 3, out);
        }
    case 0x4:                       /* SysEx start/continue */
        if (!(status == 0xF0 || status == 0xF7 || status < 0x80) ||
            !(d1 == 0xF7 || d1 < 0x80) ||
            !(d2 == 0xF7 || d2 < 0x80)) {
            p->malformed++;
            return -1;
        }
        {
            uint8_t b[3] = { status, d1, d2 };
            return feed_all(p, b, 3, out);
        }
    case 0x5:                       /* 1-byte system common (0xF6) / SysEx end / RT */
        if (status != 0xF6 && status != 0xF7 && status < 0xF8) {
            p->malformed++;
            return -1;
        }
        return midi_parser_feed(p, status, out);
    case 0x6:                       /* SysEx end with 2 bytes */
        if (!(status == 0xF0 || status == 0xF7 || status < 0x80) ||
            d1 != 0xF7) {
            p->malformed++;
            return -1;
        }
        {
            uint8_t b[2] = { status, d1 };
            return feed_all(p, b, 2, out);
        }
    case 0x7:                       /* SysEx end with 3 bytes */
        if (!(status == 0xF0 || status == 0xF7 || status < 0x80) ||
            !(d1 == 0xF7 || d1 < 0x80) || d2 != 0xF7) {
            p->malformed++;
            return -1;
        }
        {
            uint8_t b[3] = { status, d1, d2 };
            return feed_all(p, b, 3, out);
        }
    case 0x8:
    case 0x9:
    case 0xA:
    case 0xB:
    case 0xC:
    case 0xD:
    case 0xE:
        if ((status & 0xF0) != (uint8_t)(cin << 4)) {
            p->malformed++;
            return -1;
        }
        if (cin == 0xC || cin == 0xD) {
            uint8_t b[2] = { status, d1 };
            return feed_all(p, b, 2, out);
        }
        {
            uint8_t b[3] = { status, d1, d2 };
            return feed_all(p, b, 3, out);
        }
    case 0xF:
        if (status < 0xF8) {
            p->malformed++;
            return -1;
        }
        return midi_parser_feed(p, status, out);
    default:
        p->malformed++;
        return -1;
    }
}
