/* SPDX-License-Identifier: MIT */
/* Host tests for the shared MIDI byte layer (libplay/src/midi.c).
 *
 *   make midi-test
 *
 * No hardware, no target toolchain: the same C file is compiled with the
 * host gcc.
 */
#include "midi.h"

#include <stdio.h>
#include <string.h>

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

static midi_msg_t msg_note_off(uint8_t ch, uint8_t note, uint8_t vel)
{
    midi_msg_t m = {0};
    m.type = MIDI_MSG_NOTE_OFF;
    m.channel = ch;
    m.data1 = note;
    m.data2 = vel;
    return m;
}

static midi_msg_t msg_note_on(uint8_t ch, uint8_t note, uint8_t vel)
{
    midi_msg_t m = {0};
    m.type = MIDI_MSG_NOTE_ON;
    m.channel = ch;
    m.data1 = note;
    m.data2 = vel;
    return m;
}

static midi_msg_t msg_cc(uint8_t ch, uint8_t cc, uint8_t val)
{
    midi_msg_t m = {0};
    m.type = MIDI_MSG_CC;
    m.channel = ch;
    m.data1 = cc;
    m.data2 = val;
    return m;
}

static midi_msg_t msg_pitch(uint8_t ch, uint16_t value)
{
    midi_msg_t m = {0};
    m.type = MIDI_MSG_PITCH_BEND;
    m.channel = ch;
    m.value = value;
    m.data1 = (uint8_t)(value & 0x7F);
    m.data2 = (uint8_t)((value >> 7) & 0x7F);
    return m;
}

static midi_msg_t msg_song_pos(uint16_t value)
{
    midi_msg_t m = {0};
    m.type = MIDI_MSG_SONG_POSITION;
    m.value = value;
    m.data1 = (uint8_t)(value & 0x7F);
    m.data2 = (uint8_t)((value >> 7) & 0x7F);
    return m;
}

static int msg_eq(const midi_msg_t *a, const midi_msg_t *b)
{
    if (a->type != b->type || a->channel != b->channel ||
        a->data1 != b->data1 || a->data2 != b->data2 ||
        a->value != b->value || a->overflow != b->overflow) {
        return 0;
    }
    if (a->type == MIDI_MSG_SYSEX) {
        return a->sysex_len == b->sysex_len && a->sysex != NULL &&
               b->sysex != NULL &&
               memcmp(a->sysex, b->sysex, a->sysex_len) == 0;
    }
    return 1;
}

static void test_din_roundtrip(void)
{
    const midi_msg_t messages[] = {
        msg_note_off(0, 60, 0),
        msg_note_on(1, 61, 100),
        { .type = MIDI_MSG_POLY_AT, .channel = 2, .data1 = 62, .data2 = 77 },
        msg_cc(3, 7, 100),
        { .type = MIDI_MSG_PROGRAM, .channel = 4, .data1 = 12 },
        { .type = MIDI_MSG_CHANNEL_AT, .channel = 5, .data1 = 88 },
        msg_pitch(6, 8192),
        msg_pitch(6, 0),
        msg_pitch(6, 16383),
        msg_song_pos(0x1234),
        { .type = MIDI_MSG_SONG_SELECT, .data1 = 5 },
        { .type = MIDI_MSG_MTC_QUARTER_FRAME, .data1 = 0x35 },
        { .type = MIDI_MSG_TUNE_REQUEST },
        { .type = MIDI_MSG_CLOCK },
        { .type = MIDI_MSG_START },
        { .type = MIDI_MSG_CONTINUE },
        { .type = MIDI_MSG_STOP },
        { .type = MIDI_MSG_ACTIVE_SENSING },
        { .type = MIDI_MSG_RESET },
    };
    const uint8_t sysex[] = { 0xF0, 0x01, 0x02, 0x03, 0xF7 };

    for (size_t i = 0; i < sizeof(messages) / sizeof(messages[0]); i++) {
        uint8_t bytes[16];
        midi_encoder_t enc;
        midi_parser_t par;
        midi_msg_t got;
        midi_encoder_init(&enc, false);
        midi_parser_init(&par);
        int n = midi_encode(&enc, &messages[i], bytes, sizeof(bytes));
        check(n > 0, "DIN encode returns bytes");
        int got_msg = 0;
        for (int j = 0; j < n; j++) {
            got_msg |= midi_parser_feed(&par, bytes[j], &got);
        }
        check(got_msg == 1, "DIN parse returns a message");
        check(msg_eq(&messages[i], &got), "DIN round-trip matches");
    }

    {
        uint8_t bytes[32];
        midi_encoder_t enc;
        midi_parser_t par;
        midi_msg_t got;
        midi_msg_t expected = { .type = MIDI_MSG_SYSEX, .sysex = sysex,
                                .sysex_len = sizeof(sysex) };
        midi_encoder_init(&enc, false);
        midi_parser_init(&par);
        int n = midi_encode(&enc, &expected, bytes, sizeof(bytes));
        check(n == (int)sizeof(sysex), "DIN SysEx encodes whole buffer");
        int got_msg = 0;
        for (int j = 0; j < n; j++) {
            got_msg |= midi_parser_feed(&par, bytes[j], &got);
        }
        check(got_msg == 1, "DIN SysEx parse returns a message");
        check(msg_eq(&expected, &got), "DIN SysEx round-trip matches");
    }
}

static void test_running_status(void)
{
    uint8_t bytes[32];
    midi_encoder_t enc;
    midi_parser_t par;
    midi_msg_t got;
    midi_msg_t m;

    midi_encoder_init(&enc, true);
    m = msg_note_on(0, 60, 100);
    int n1 = midi_encode(&enc, &m, bytes, sizeof(bytes));
    m = msg_note_on(0, 61, 101);
    int n2 = midi_encode(&enc, &m, bytes + n1, sizeof(bytes) - (size_t)n1);
    m = msg_cc(0, 7, 100);
    int n3 = midi_encode(&enc, &m, bytes + n1 + n2,
                         sizeof(bytes) - (size_t)(n1 + n2));
    m = msg_note_on(0, 62, 102);
    int n4 = midi_encode(&enc, &m, bytes + n1 + n2 + n3,
                         sizeof(bytes) - (size_t)(n1 + n2 + n3));
    check(n1 == 3, "running status: first note-on carries status");
    check(n2 == 2, "running status: repeated note-on omits status");
    check(n3 == 3, "running status: CC carries status");
    check(n4 == 3, "running status: note-on after CC carries status");
    check(bytes[n1] == 61 && bytes[n1 + 1] == 101,
          "running status: omitted status leaves data bytes");

    midi_parser_init(&par);
    int count = 0;
    for (int i = 0; i < n1 + n2 + n3 + n4; i++) {
        if (midi_parser_feed(&par, bytes[i], &got)) {
            count++;
        }
    }
    check(count == 4, "running status: parser returns four messages");

    /* A status byte in the middle of a message aborts it. */
    midi_parser_init(&par);
    midi_parser_feed(&par, 0x90, &got);
    midi_parser_feed(&par, 60, &got);
    check(midi_parser_feed(&par, 0xB0, &got) == 0,
          "status byte aborts the partial note-on");
    check(midi_parser_feed(&par, 7, &got) == 0, "CC waits for its value");
    check(midi_parser_feed(&par, 100, &got) == 1, "CC completes");
    check(got.type == MIDI_MSG_CC && got.data1 == 7 && got.data2 == 100,
          "aborted note-on did not leak into the CC");
    check(par.dropped >= 1u, "aborted message counted as dropped");

    /* Note-on with velocity 0 is note-off on input. */
    midi_parser_init(&par);
    midi_parser_feed(&par, 0x90, &got);
    midi_parser_feed(&par, 64, &got);
    check(midi_parser_feed(&par, 0, &got) == 1, "velocity-0 note completes");
    check(got.type == MIDI_MSG_NOTE_OFF && got.data1 == 64,
          "velocity-0 note-on becomes note-off");

    /* A stray data byte is dropped. */
    midi_parser_init(&par);
    check(midi_parser_feed(&par, 0x40, &got) == 0, "stray data byte ignored");
    check(par.dropped == 1, "stray data byte counted");

    /* Stray 0xF7 outside SysEx cancels running status and any partial message
     * (MIDI 1.0 System Common rule). */
    midi_parser_init(&par);
    midi_parser_feed(&par, 0x90, &got);
    midi_parser_feed(&par, 60, &got);
    check(midi_parser_feed(&par, 100, &got) == 1 && got.type == MIDI_MSG_NOTE_ON,
          "note-on sets running status");
    check(midi_parser_feed(&par, 0xF7, &got) == 0, "stray 0xF7 dropped");
    check(par.running_status == 0, "stray 0xF7 clears running status");
    check(midi_parser_feed(&par, 62, &got) == 0, "data1 after stray 0xF7 ignored");
    check(midi_parser_feed(&par, 100, &got) == 0,
          "data2 after stray 0xF7 emits no phantom note-on");

    /* Stray 0xF7 mid-message also clears partial status. */
    midi_parser_init(&par);
    midi_parser_feed(&par, 0x90, &got);
    midi_parser_feed(&par, 60, &got);
    check(midi_parser_feed(&par, 0xF7, &got) == 0, "mid-msg 0xF7 dropped");
    check(par.status == 0 && par.running_status == 0 && par.data_count == 0,
          "mid-msg 0xF7 clears partial message");
    check(midi_parser_feed(&par, 100, &got) == 0,
          "trailing data after mid-msg 0xF7 emits nothing");
}

static void test_realtime(void)
{
    midi_parser_t par;
    midi_msg_t got;
    int got_msg;

    /* Clock inside a note-on. */
    midi_parser_init(&par);
    check(midi_parser_feed(&par, 0x90, &got) == 0, "note-on status waits");
    check(midi_parser_feed(&par, 0xF8, &got) == 1 &&
          got.type == MIDI_MSG_CLOCK, "clock inside note-on");
    check(midi_parser_feed(&par, 60, &got) == 0, "note-on data1 waits");
    check(midi_parser_feed(&par, 0xFA, &got) == 1 &&
          got.type == MIDI_MSG_START, "start inside note-on");
    got_msg = midi_parser_feed(&par, 100, &got);
    check(got_msg == 1 && got.type == MIDI_MSG_NOTE_ON &&
          got.data1 == 60 && got.data2 == 100,
          "note-on survives the interleaved real-time");

    /* Clock inside SysEx. */
    midi_parser_init(&par);
    check(midi_parser_feed(&par, 0xF0, &got) == 0, "SysEx start");
    check(midi_parser_feed(&par, 0x01, &got) == 0, "SysEx data 1");
    check(midi_parser_feed(&par, 0xF8, &got) == 1 &&
          got.type == MIDI_MSG_CLOCK, "clock inside SysEx");
    check(midi_parser_feed(&par, 0x02, &got) == 0, "SysEx data 2");
    got_msg = midi_parser_feed(&par, 0xF7, &got);
    check(got_msg == 1 && got.type == MIDI_MSG_SYSEX &&
          got.sysex_len == 4 && got.sysex[0] == 0xF0 &&
          got.sysex[1] == 0x01 && got.sysex[2] == 0x02 &&
          got.sysex[3] == 0xF7,
          "SysEx survives the interleaved clock");

    /* Real-time after a complete message. */
    midi_parser_init(&par);
    midi_parser_feed(&par, 0x90, &got);
    midi_parser_feed(&par, 60, &got);
    midi_parser_feed(&par, 100, &got);
    check(midi_parser_feed(&par, 0xFE, &got) == 1 &&
          got.type == MIDI_MSG_ACTIVE_SENSING, "active sensing");
    check(midi_parser_feed(&par, 0xFF, &got) == 1 &&
          got.type == MIDI_MSG_RESET, "reset");
}

static void test_sysex_lengths(void)
{
    uint8_t sysex[MIDI_SYSEX_MAX];
    uint8_t din[MIDI_SYSEX_MAX];
    midi_encoder_t enc;
    midi_parser_t par;
    midi_msg_t got;

    for (int total = 2; total <= (int)MIDI_SYSEX_MAX; total++) {
        sysex[0] = 0xF0;
        for (int i = 1; i < total - 1; i++) {
            sysex[i] = (uint8_t)(i & 0x7F);
        }
        sysex[total - 1] = 0xF7;
        midi_msg_t expected = { .type = MIDI_MSG_SYSEX, .sysex = sysex,
                                .sysex_len = (uint16_t)total };
        midi_encoder_init(&enc, false);
        midi_parser_init(&par);
        int n = midi_encode(&enc, &expected, din, sizeof(din));
        check(n == total, "DIN SysEx length");
        int got_msg = 0;
        for (int j = 0; j < n; j++) {
            got_msg |= midi_parser_feed(&par, din[j], &got);
        }
        check(got_msg == 1 && msg_eq(&expected, &got),
              "DIN SysEx round-trip at every length");

        {
            uint8_t packets[MIDI_SYSEX_MAX * 2];
            int packets_n = midi_usb_encode(0, &expected, packets,
                                            sizeof(packets));
            int want_packets = (total + 2) / 3;
            check(packets_n == want_packets,
                  "USB SysEx packet count at every length");
            midi_parser_init(&par);
            int got_msg = 0;
            for (int p = 0; p < packets_n; p++) {
                got_msg |= midi_usb_decode(&par, 0, packets + p * 4, &got);
            }
            check(got_msg == 1 && msg_eq(&expected, &got),
                  "USB SysEx round-trip at every length");
        }
    }

    /* Overflow: 301 bytes is one too many. */
    {
        uint8_t big[MIDI_SYSEX_MAX + 1];
        midi_parser_t p;
        midi_msg_t m;
        big[0] = 0xF0;
        for (int i = 1; i < (int)sizeof(big) - 1; i++) {
            big[i] = 0x11;
        }
        big[sizeof(big) - 1] = 0xF7;
        midi_parser_init(&p);
        int got_msg = 0;
        for (int i = 0; i < (int)sizeof(big); i++) {
            got_msg |= midi_parser_feed(&p, big[i], &m);
        }
        check(got_msg == 1, "oversized SysEx still completes");
        check(m.overflow, "oversized SysEx sets the overflow flag");
        check(m.sysex_len == MIDI_SYSEX_MAX, "oversized SysEx is truncated");
    }
}

static void test_usb_cin_roundtrip(void)
{
    const midi_msg_t messages[] = {
        msg_note_off(0, 60, 0),
        msg_note_on(1, 61, 100),
        { .type = MIDI_MSG_POLY_AT, .channel = 2, .data1 = 62, .data2 = 77 },
        msg_cc(3, 7, 100),
        { .type = MIDI_MSG_PROGRAM, .channel = 4, .data1 = 12 },
        { .type = MIDI_MSG_CHANNEL_AT, .channel = 5, .data1 = 88 },
        msg_pitch(6, 8192),
        msg_song_pos(0x1234),
        { .type = MIDI_MSG_SONG_SELECT, .data1 = 5 },
        { .type = MIDI_MSG_MTC_QUARTER_FRAME, .data1 = 0x35 },
        { .type = MIDI_MSG_TUNE_REQUEST },
        { .type = MIDI_MSG_CLOCK },
        { .type = MIDI_MSG_START },
        { .type = MIDI_MSG_CONTINUE },
        { .type = MIDI_MSG_STOP },
        { .type = MIDI_MSG_ACTIVE_SENSING },
        { .type = MIDI_MSG_RESET },
    };
    const uint8_t expected_cin[] = {
        0x8, 0x9, 0xA, 0xB, 0xC, 0xD, 0xE, 0x3, 0x2, 0x2, 0x5,
        0xF, 0xF, 0xF, 0xF, 0xF, 0xF,
    };
    const uint8_t sysex[] = { 0xF0, 0x01, 0x02, 0x03, 0xF7 };

    for (size_t i = 0; i < sizeof(messages) / sizeof(messages[0]); i++) {
        uint8_t packets[8];
        midi_parser_t par;
        midi_msg_t got;
        int n = midi_usb_encode(0, &messages[i], packets, sizeof(packets));
        check(n > 0, "USB encode returns packets");
        check((packets[0] & 0x0F) == expected_cin[i],
              "USB packet uses the expected CIN");
        midi_parser_init(&par);
        int got_msg = 0;
        for (int p = 0; p < n; p++) {
            got_msg |= midi_usb_decode(&par, 0, packets + p * 4, &got);
        }
        check(got_msg == 1, "USB decode returns a message");
        check(msg_eq(&messages[i], &got), "USB round-trip matches");
    }

    {
        uint8_t packets[8];
        midi_parser_t par;
        midi_msg_t got;
        midi_msg_t expected = { .type = MIDI_MSG_SYSEX, .sysex = sysex,
                                .sysex_len = sizeof(sysex) };
        int n = midi_usb_encode(0, &expected, packets, sizeof(packets));
        check(n == 2, "USB SysEx uses CIN 4 plus an end packet");
        check((packets[0] & 0x0F) == 0x4, "first SysEx packet is CIN 4");
        check((packets[4] & 0x0F) == 0x6, "2-byte end is CIN 6");
        midi_parser_init(&par);
        int got_msg = 0;
        for (int p = 0; p < n; p++) {
            got_msg |= midi_usb_decode(&par, 0, packets + p * 4, &got);
        }
        check(got_msg == 1 && msg_eq(&expected, &got),
              "USB SysEx round-trip matches");
    }

    /* Explicit CIN 5 and CIN 7 end packets. */
    {
        const uint8_t s5[] = { 0xF0, 0x01, 0x02, 0xF7 };
        const uint8_t s7[] = { 0xF0, 0x01, 0x02, 0x03, 0x04, 0xF7 };
        uint8_t packets[8];
        midi_msg_t m = { .type = MIDI_MSG_SYSEX, .sysex = s5,
                         .sysex_len = sizeof(s5) };
        int n = midi_usb_encode(0, &m, packets, sizeof(packets));
        check(n == 2 && (packets[4] & 0x0F) == 0x5, "1-byte end is CIN 5");
        m.sysex = s7;
        m.sysex_len = sizeof(s7);
        n = midi_usb_encode(0, &m, packets, sizeof(packets));
        check(n == 2 && (packets[4] & 0x0F) == 0x7, "3-byte end is CIN 7");
    }

    /* Cable filter: a packet for cable 5 is ignored by a cable-0 reader. */
    {
        uint8_t packets[8];
        midi_parser_t par;
        midi_msg_t got;
        midi_msg_t m = msg_note_on(0, 60, 100);
        int n = midi_usb_encode(5, &m, packets, sizeof(packets));
        check(n == 1, "cable 5 packet encoded");
        check((packets[0] >> 4) == 5, "cable number in the packet");
        midi_parser_init(&par);
        check(midi_usb_decode(&par, 0, packets, &got) == 0,
              "cable mismatch is ignored");
        check(midi_usb_decode(&par, 0xFF, packets, &got) == 1 &&
              msg_eq(&m, &got), "cable 0xFF accepts any cable");
    }
}

static void test_usb_malformed(void)
{
    midi_parser_t par;
    midi_msg_t got;

    midi_parser_init(&par);
    check(midi_usb_decode(&par, 0, (const uint8_t[]){ 0x00, 0, 0, 0 }, &got) == -1,
          "CIN 0 is malformed");
    check(midi_usb_decode(&par, 0, (const uint8_t[]){ 0x01, 0, 0, 0 }, &got) == -1,
          "CIN 1 is malformed");
    check(midi_usb_decode(&par, 0, (const uint8_t[]){ 0x09, 0x80, 60, 100 }, &got) == -1,
          "CIN 9 with a note-off status is malformed");
    check(midi_usb_decode(&par, 0, (const uint8_t[]){ 0x05, 0x00, 0, 0 }, &got) == -1,
          "CIN 5 without F7 is malformed");
    check(midi_usb_decode(&par, 0, (const uint8_t[]){ 0x06, 0x01, 0x00, 0 }, &got) == -1,
          "CIN 6 without a final F7 is malformed");
    check(midi_usb_decode(&par, 0, (const uint8_t[]){ 0x0F, 0x90, 0, 0 }, &got) == -1,
          "CIN F with a channel status is malformed");
    check(midi_usb_decode(&par, 0, (const uint8_t[]){ 0x02, 0xF6, 0, 0 }, &got) == -1,
          "CIN 2 with 1-byte Tune Request 0xF6 is malformed");
    check(par.malformed >= 7u, "malformed packets are counted");

    /* Spec-compliant CIN 5 Tune Request (0xF6) decodes cleanly. */
    midi_parser_init(&par);
    check(midi_usb_decode(&par, 0, (const uint8_t[]){ 0x05, 0xF6, 0, 0 }, &got) == 1 &&
          got.type == MIDI_MSG_TUNE_REQUEST,
          "CIN 5 with 0xF6 decodes as Tune Request");

    /* CIN 5 Tune Request also aborts an unfinished SysEx cleanly. */
    midi_parser_init(&par);
    check(midi_usb_decode(&par, 0, (const uint8_t[]){ 0x04, 0xF0, 0x01, 0x02 }, &got) == 0,
          "open SysEx waits");
    check(midi_usb_decode(&par, 0, (const uint8_t[]){ 0x05, 0xF6, 0, 0 }, &got) == 1 &&
          got.type == MIDI_MSG_TUNE_REQUEST && !par.in_sysex,
          "CIN 5 with 0xF6 aborts open SysEx and emits Tune Request");
}

static void test_garbage(void)
{
    midi_parser_t par;
    midi_msg_t got;
    uint32_t seed = 0x12345678u;

    midi_parser_init(&par);
    for (int i = 0; i < 10000; i++) {
        seed = seed * 1664525u + 1013904223u;
        (void)midi_parser_feed(&par, (uint8_t)(seed >> 24), &got);
    }
    check(par.rx_bytes == 10000u, "garbage: every byte counted");
    check(par.messages <= 10000u, "garbage: message count is sane");

    /* The parser still works after the garbage. */
    midi_parser_init(&par);
    midi_parser_feed(&par, 0x90, &got);
    midi_parser_feed(&par, 60, &got);
    check(midi_parser_feed(&par, 100, &got) == 1 &&
          got.type == MIDI_MSG_NOTE_ON, "parser recovers after garbage");
}

static void test_buffer_limits(void)
{
    uint8_t small[1];
    midi_encoder_t enc;
    midi_msg_t m = msg_note_on(0, 60, 100);
    midi_encoder_init(&enc, false);
    check(midi_encode(&enc, &m, small, sizeof(small)) == -1,
          "DIN encode rejects a short buffer");

    {
        uint8_t packets[3];
        check(midi_usb_encode(0, &m, packets, sizeof(packets)) == -1,
              "USB encode rejects a short buffer");
    }

    {
        uint8_t sysex[4] = { 0xF0, 1, 2, 0xF7 };
        uint8_t out[3];
        midi_msg_t s = { .type = MIDI_MSG_SYSEX, .sysex = sysex,
                         .sysex_len = sizeof(sysex) };
        check(midi_encode(&enc, &s, out, sizeof(out)) == -1,
              "DIN SysEx rejects a short buffer");
    }
}

int main(void)
{
    test_din_roundtrip();
    test_running_status();
    test_realtime();
    test_sysex_lengths();
    test_usb_cin_roundtrip();
    test_usb_malformed();
    test_garbage();
    test_buffer_limits();

    printf("midi-test: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
