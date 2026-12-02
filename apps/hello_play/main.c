/* SPDX-License-Identifier: MIT */
/* hello_play -- the smallest app on libplay, and the template for a new one.
 *
 * startup.c has already run hal_init() (clocks, USB, SDRAM, keypads, the
 * 1 kHz tick) before main().  This app brings up the display, shows
 * "hello play" and the image's build ID, then prints the row/column of every
 * pad press and release.  Each line is also sent as a text SysEx on the
 * vendor USB endpoint.
 *
 * No stdio and no register access: only the libplay API.
 */
#include "play_hal.h"

static char build_line[24];

static void make_build_line(void)
{
    static const char hex[] = "0123456789ABCDEF";
    const char *prefix = "build 0x";
    int n = 0;
    while (*prefix) build_line[n++] = *prefix++;
    for (int i = 7; i >= 0; i--)
        build_line[n++] = hex[(hal_build_id >> (i * 4)) & 0xFu];
    build_line[n] = '\0';
}

static void make_pad_line(char *out, int row, int col, int down)
{
    const char *p = "pad r";
    while (*p) *out++ = *p++;
    *out++ = (char)('0' + (row % 10));
    *out++ = ' ';
    *out++ = 'c';
    if (col >= 10) *out++ = (char)('0' + (col / 10));
    *out++ = (char)('0' + (col % 10));
    *out++ = ' ';
    p = down ? "down" : "up";
    while (*p) *out++ = *p++;
    *out = '\0';
}

static void usb_line(const char *s)
{
    uint8_t buf[64];
    int n = 0;
    if (!hal_usb_configured()) return;
    buf[n++] = 0xF0;                       /* SysEx start */
    while (*s && n < 62) buf[n++] = (uint8_t)*s++;
    buf[n++] = 0xF7;                       /* SysEx end */
    hal_usb_midi_send(buf, n);
}

static void show(const char *l1, const char *l2, const char *l3)
{
    const char *lines[] = { l1, l2, l3 };
    hal_display_lines(lines, 3);
}

int main(void)
{
    hal_display_init();

    make_build_line();
    show("hello play", build_line, "press a pad");
    usb_line("hello play");

    for (;;) {
        hal_usb_poll();
        hal_event ev;
        while (hal_input_poll(&ev)) {
            if (ev.type != HAL_EV_PAD) continue;
            char pad[32];
            make_pad_line(pad, ev.id / 20, ev.id % 20, ev.value != 0);
            show("hello play", build_line, pad);
            usb_line(pad);
        }
    }
}
