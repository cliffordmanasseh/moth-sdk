/* SPDX-License-Identifier: MIT */
/* sim_main.c -- the play-sim runner.
 *
 *   build/sim/<app> [--scale N] [--script file] [--headless] [--shots dir]
 *                   [--sd image] [--name label]
 *                   [--replay dump.bin] [--replay-out out.png]   (bt8xxemu)
 *                   [--save-dump dump.bin]                       (bt8xxemu)
 *
 *   --scale N       window scale 1..4 (default 2)
 *   --script FILE   run a script (below); in the window or with --headless
 *   --headless      no window: run the script, then exit
 *   --shots DIR     where shot/shotnow/winshot write PNGs (build/sim/shots)
 *   --sd IMAGE      SD card image (build/sim/sd.img)
 *   --name LABEL    window title and F12 screenshot prefix
 *   --replay DUMP   render an EVEDUMP1 file to --replay-out and exit
 *   --save-dump F   after a headless script, save the EVE state to F
 *
 * The app's main() is compiled as play_main() and runs on its own thread,
 * as on the board (init, then its endless loop).  The PIT callback runs on
 * the timer thread.  This thread owns the window (Xlib) or, with
 * --headless, only runs the script.
 *
 * Script lines (rows, columns, keys, buttons and knobs count from 1):
 *   wait MS           sleep
 *   pad R C           press and release a pad; press R C / release R C
 *   key N             tap screen key N (1..5); button N: right button (1..6)
 *   push              tap the encoder push; turn N: N detents (+/-)
 *   knob K VALUE      set knob K to VALUE (0..4095)
 *   waitpage N        wait up to 60 s for (hal_debug_misc[3] & 0x7F) == N;
 *                     a timeout fails the script
 *   marker            print hal_debug_misc[3] & 0x7F and the swap count
 *   waitexit MS       wait up to MS for the app's main() to return; a
 *                     timeout fails the script
 *   shot NAME         save the screen after 3 more swaps
 *   shotnow NAME      save the screen now (a static page)
 *   winshot NAME      save the whole panel
 *   dump FILE         save the EVE state (bt8xxemu)
 *   quit              end the script; # starts a comment
 *
 * Exit status (headless): non-zero if the script failed or the app's main()
 * returned non-zero.  An app that defines `const int sim_app_finite = 1`
 * (a test that returns) is always waited for, even after `quit`.
 */
#define _GNU_SOURCE
#include "sim.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/XKBlib.h>
#include <X11/keysym.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include "mk66_regs.h"
#include "play_hal.h"
#include "hal_debug.h"

int play_main(void);

/* The selftest reads a few memory-mapped registers directly.  Give the host
 * a private zero page at the peripheral window and the SDRAM window, and put
 * the expected clock register values where test_clock() looks for them. */
static void map_fake_mmio(void)
{
    void *p = mmap((void *)0x40000000u, 0x00100000u, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED)
        fprintf(stderr, "play-sim: peripheral mmap failed: %s\n", strerror(errno));
    void *s = mmap((void *)0x70000000u, 0x02000000u, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (s == MAP_FAILED)
        fprintf(stderr, "play-sim: SDRAM mmap failed: %s\n", strerror(errno));
    if (p != MAP_FAILED) {
        SIM->SIM_CLKDIV1 = 0x01160000u;
        SIM->SIM_SOPT2 = 0x02071300u;
        MCG->MCG_C5 = 0x01u;
        MCG->MCG_C6 = 0x5Du;
    }
}

static const char *opt_script, *opt_shots = "build/sim/shots", *opt_name = "app";
static const char *opt_replay, *opt_replay_out = "build/sim/replay.png";
static const char *opt_save_dump, *opt_skin, *opt_wav, *opt_rec;
static int opt_scale = 2, opt_headless;
static volatile int script_done, script_failed, script_quit, win_quit, rec_stop;
static volatile int app_done, app_rc;


static void *app_thread(void *arg)
{
    (void)arg;
    hal_init();                   /* as startup.c does before main() */
    int rc = play_main();
    app_rc = rc;
    __atomic_store_n(&app_done, 1, __ATOMIC_SEQ_CST);
    fprintf(stderr, "play-sim: the app's main() returned %d\n", rc);
    return 0;
}

static int wait_app(uint32_t ms)
{
    for (uint32_t i = 0; i < ms; i++) {
        if (__atomic_load_n(&app_done, __ATOMIC_SEQ_CST)) return 0;
        sim_sleep_us(1000);
    }
    return __atomic_load_n(&app_done, __ATOMIC_SEQ_CST) ? 0 : -1;
}

static void mkdirs(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    mkdir(tmp, 0755);
}

static int wait_swaps(int n)
{
    uint32_t start = sim_display_swaps();
    for (int i = 0; i < 3000; i++) {
        if (sim_display_swaps() - start >= (uint32_t)n) return 0;
        sim_sleep_us(1000);
    }
    return -1;
}

static int write_shot(const char *name)
{
    static uint32_t scr[SIM_W * SIM_H];
    sim_display_front(scr);
    mkdirs(opt_shots);
    char path[600];
    snprintf(path, sizeof path, "%s/%s.png", opt_shots, name);
    if (sim_png_write(path, scr, SIM_W, SIM_H, SIM_W) != 0) {
        fprintf(stderr, "play-sim: cannot write %s\n", path);
        return -1;
    }
    printf("shot %s\n", path);
    fflush(stdout);
    return 0;
}

/* A static page swaps once and then holds; waiting for three swaps would
 * never return.  Give the emulator ~3 panel frames to publish the page. */
static int shot_now(const char *name)
{
    sim_sleep_us(50000);
    return write_shot(name);
}

static int shot(const char *name)
{
    if (wait_swaps(3) != 0) {
        fprintf(stderr, "play-sim: shot %s: the app stopped swapping frames\n", name);
        return -1;
    }
    return write_shot(name);
}

/* The whole panel (screen, pads, LEDs, controls) as one PNG; needs no X. */
static int winshot(const char *name)
{
    if (wait_swaps(3) != 0) return -1;
    sim_panel_t P;
    sim_panel_layout(&P, opt_scale);
    uint32_t *buf = calloc((size_t)P.w * (size_t)P.h, 4);
    if (!buf) return -1;
    sim_panel_draw(&P, buf, "SIMULATOR");
    mkdirs(opt_shots);
    char path[600];
    snprintf(path, sizeof path, "%s/%s.png", opt_shots, name);
    int rc = sim_png_write(path, buf, P.w, P.h, P.w);
    free(buf);
    if (rc == 0) printf("shot %s\n", path);
    return rc;
}

static void tap_mux(int ch)
{
    sim_mux(ch, 1); sim_sleep_us(80000);
    sim_mux(ch, 0); sim_sleep_us(80000);
}

static int run_line(char *line, int lineno)
{
    char *h = strchr(line, '#');
    if (h) *h = 0;
    char cmd[32] = "", arg[256] = "";
    int a = 0, b = 0;
    int n = sscanf(line, "%31s %d %d", cmd, &a, &b);
    if (n <= 0) return 0;
    if (!strcmp(cmd, "wait") && n >= 2) sim_sleep_us((uint32_t)a * 1000u);
    else if (!strcmp(cmd, "pad") && n == 3) {
        sim_pad(a - 1, b - 1, 1); sim_sleep_us(80000);
        sim_pad(a - 1, b - 1, 0); sim_sleep_us(80000);
    } else if (!strcmp(cmd, "press") && n == 3) sim_pad(a - 1, b - 1, 1);
    else if (!strcmp(cmd, "release") && n == 3) sim_pad(a - 1, b - 1, 0);
    else if (!strcmp(cmd, "key") && n >= 2 && a >= 1 && a <= 5) tap_mux(sim_screen_key_ch[a - 1]);
    else if (!strcmp(cmd, "button") && n >= 2 && a >= 1 && a <= 6) tap_mux(sim_right_btn_ch[a - 1]);
    else if (!strcmp(cmd, "push")) tap_mux(SIM_ENC_PUSH_CH);
    else if (!strcmp(cmd, "turn") && n >= 2) { sim_encoder_turn(a); sim_sleep_us(50000); }
    else if (!strcmp(cmd, "knob") && n == 3) { sim_knob_set(a - 1, b); sim_sleep_us(100000); }
    else if (!strcmp(cmd, "dump") && sscanf(line, "%31s %255s", cmd, arg) == 2) {
#ifdef SIM_EVE_BT8XX
        if (sim_eve_bt8xx_save_dump(arg) != 0) return -1;
#else
        fprintf(stderr, "line %d: dump needs SIM_EVE=bt8xxemu\n", lineno);
        return -1;
#endif
    }
    else if (!strcmp(cmd, "marker")) {
        printf("marker %u swaps %u\n", (unsigned)hal_debug_misc[3] & 0x7Fu,
               sim_display_swaps());
        fflush(stdout);
    }
    else if (!strcmp(cmd, "waitpage") && n >= 2) {
        int seen = 0;
        for (int i = 0; i < 60000; i++) {
            if (((uint32_t)hal_debug_misc[3] & 0x7Fu) == (uint32_t)a) {
                seen = 1;
                break;
            }
            sim_sleep_us(1000);
        }
        if (!seen) {
            fprintf(stderr, "play-sim: line %d: waitpage %d timed out (marker %u)\n",
                    lineno, a, (unsigned)hal_debug_misc[3] & 0x7Fu);
            return -1;
        }
    } else if (!strcmp(cmd, "waitexit") && n >= 2 && a >= 0) {
        if (wait_app((uint32_t)a) != 0) {
            fprintf(stderr, "play-sim: line %d: the app's main() did not return "
                            "within %d ms\n", lineno, a);
            return -1;
        }
    } else if (!strcmp(cmd, "shot") && sscanf(line, "%31s %255s", cmd, arg) == 2) {
        return shot(arg);
    } else if (!strcmp(cmd, "shotnow") && sscanf(line, "%31s %255s", cmd, arg) == 2) {
        return shot_now(arg);
    } else if (!strcmp(cmd, "winshot") && sscanf(line, "%31s %255s", cmd, arg) == 2) {
        return winshot(arg);
    } else if (!strcmp(cmd, "quit")) {
        script_quit = 1;
        return 1;
    } else {
        fprintf(stderr, "play-sim: script line %d not understood: %s\n", lineno, line);
        return -1;
    }
    return 0;
}

static void *script_thread(void *arg)
{
    (void)arg;
    FILE *f = fopen(opt_script, "r");
    if (!f) {
        fprintf(stderr, "play-sim: cannot open %s\n", opt_script);
        script_failed = 1;
        script_done = 1;
        return 0;
    }
    char line[512];
    int lineno = 0;
    /* Let the app boot (fonts, SD mount) before the first input. */
    wait_swaps(2);
    while (fgets(line, sizeof line, f)) {
        int r = run_line(line, ++lineno);
        if (r < 0) { script_failed = 1; break; }
        if (r > 0) break;
    }
    fclose(f);
    script_done = 1;
    return 0;
}

static void status_line(char *s, size_t n, double fps)
{
    uint32_t unk = sim_eve_unknown(), um = sim_eve_unmodelled(), rom = sim_eve_rom_text();
    char eve[96] = "EVE ok";
    if (unk || um || rom)
        snprintf(eve, sizeof eve, "EVE unknown %u (last %08X), unmodelled %u, ROM-font text %u",
                 unk, sim_eve_last_unknown(), um, rom);
    snprintf(s, n, "SIMULATOR | %s | %.0f fps | %s | %s",
             opt_name, fps, eve, sim_midi_status());
}

static int pad_key(KeySym k, int *col)
{
    static const char row1[] = "qwertyuiasdfghjk";
    const char *p = (k < 128) ? strchr(row1, (int)k) : 0;
    if (!p || !k) return 0;
    *col = (int)(p - row1);
    return 1;
}

static void key_event(KeySym k, int down, const sim_panel_t *P, uint32_t *buf)
{
    int col;
    if (k >= XK_F1 && k <= XK_F5) sim_mux(sim_screen_key_ch[k - XK_F1], down);
    else if (k >= XK_1 && k <= XK_6) sim_mux(sim_right_btn_ch[k - XK_1], down);
    else if (k == XK_Return || k == XK_KP_Enter || k == XK_space) sim_mux(SIM_ENC_PUSH_CH, down);
    else if (k == XK_Up && down) sim_encoder_turn(1);
    else if (k == XK_Down && down) sim_encoder_turn(-1);
    else if (pad_key(k, &col)) sim_pad(0, col, down);
    else if (k == XK_F12 && down) {
        static int n;
        char name[64];
        snprintf(name, sizeof name, "%s_%03d_screen", opt_name, ++n);
        shot(name);
        mkdirs(opt_shots);
        char path[600];
        snprintf(path, sizeof path, "%s/%s_%03d_window.png", opt_shots, opt_name, n);
        sim_png_write(path, buf, P->w, P->h, P->w);
        printf("shot %s\n", path);
    } else if (k == XK_Escape && down) {
        __atomic_store_n(&win_quit, 1, __ATOMIC_SEQ_CST);
    }
}

static int run_window(void)
{
    Display *d = XOpenDisplay(NULL);
    if (!d) {
        fprintf(stderr, "play-sim: no X display (use --headless)\n");
        return 1;
    }
    sim_panel_t P;
    sim_panel_layout(&P, opt_scale);
    int scr = DefaultScreen(d);
    if (DefaultDepth(d, scr) < 24) {
        fprintf(stderr, "play-sim: needs a 24/32-bit display\n");
        XCloseDisplay(d);
        return 1;
    }
    Window w = XCreateSimpleWindow(d, RootWindow(d, scr), 0, 0, (unsigned)P.w, (unsigned)P.h,
                                   0, 0, 0);
    char title[128];
    snprintf(title, sizeof title, "play-sim: %s", opt_name);
    XStoreName(d, w, title);
    XSizeHints *hints = XAllocSizeHints();
    hints->flags = PMinSize | PMaxSize;
    hints->min_width = hints->max_width = P.w;
    hints->min_height = hints->max_height = P.h;
    XSetWMNormalHints(d, w, hints);
    XFree(hints);
    XSelectInput(d, w, ExposureMask | KeyPressMask | KeyReleaseMask | ButtonPressMask |
                       ButtonReleaseMask | PointerMotionMask | StructureNotifyMask);
    Atom del = XInternAtom(d, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(d, w, &del, 1);
    XkbSetDetectableAutoRepeat(d, True, NULL);
    XMapWindow(d, w);

    uint32_t *buf = calloc((size_t)P.w * (size_t)P.h, 4);
    XImage *img = XCreateImage(d, DefaultVisual(d, scr), (unsigned)DefaultDepth(d, scr), ZPixmap,
                               0, (char *)buf, (unsigned)P.w, (unsigned)P.h, 32, 0);
    GC gc = DefaultGC(d, scr);
    char status[256];
    uint32_t last_swaps = 0;
    uint64_t last_t = sim_now_us();
    double fps = 0;

    for (;;) {
        while (XPending(d)) {
            XEvent e;
            XNextEvent(d, &e);
            switch (e.type) {
            case ButtonPress:
            case ButtonRelease:
                sim_panel_mouse(&P, e.xbutton.x, e.xbutton.y, (int)e.xbutton.button,
                                e.type == ButtonPress);
                break;
            case MotionNotify:
                sim_panel_motion(&P, e.xmotion.x, e.xmotion.y);
                break;
            case KeyPress:
            case KeyRelease:
                key_event(XLookupKeysym(&e.xkey, 0), e.type == KeyPress, &P, buf);
                break;
            case ClientMessage:
                if ((Atom)e.xclient.data.l[0] == del)
                    __atomic_store_n(&win_quit, 1, __ATOMIC_SEQ_CST);
                break;
            default:
                break;
            }
        }
        if (__atomic_load_n(&win_quit, __ATOMIC_SEQ_CST)) break;
        uint64_t now = sim_now_us();
        if (now - last_t >= 500000) {
            uint32_t s = sim_display_swaps();
            fps = (s - last_swaps) * 1e6 / (double)(now - last_t);
            last_swaps = s;
            last_t = now;
        }
        status_line(status, sizeof status, fps);
        sim_panel_draw(&P, buf, status);
        XPutImage(d, w, gc, img, 0, 0, 0, 0, (unsigned)P.w, (unsigned)P.h);
        XFlush(d);
        if (script_quit || __atomic_load_n(&win_quit, __ATOMIC_SEQ_CST)) break;
        sim_sleep_us(16000);
    }
    XDestroyImage(img);
    XDestroyWindow(d, w);
    XCloseDisplay(d);
    return 0;
}

static void *rec_thread(void *arg)
{
    (void)arg;
    mkdirs(opt_rec);
    char ppath[600], spath[600], mpath[600];
    snprintf(ppath, sizeof ppath, "%s/panel.rgb", opt_rec);
    snprintf(spath, sizeof spath, "%s/screen.rgb", opt_rec);
    snprintf(mpath, sizeof mpath, "%s/meta.txt", opt_rec);
    FILE *fp = fopen(ppath, "wb");
    FILE *fs = fopen(spath, "wb");
    if (!fp || !fs) {
        fprintf(stderr, "play-sim: cannot open rec outputs in %s\n", opt_rec);
        if (fp) fclose(fp);
        if (fs) fclose(fs);
        return 0;
    }
    sim_panel_t P;
    sim_panel_layout(&P, opt_scale);
    size_t pnpx = (size_t)P.w * (size_t)P.h;
    size_t scpx = (size_t)SIM_W * (size_t)SIM_H;
    uint32_t *pbuf = malloc(pnpx * 4);
    uint8_t *prgb = malloc(pnpx * 3);
    uint32_t *sbuf = malloc(scpx * 4);
    uint8_t *srgb = malloc(scpx * 3);
    if (!pbuf || !prgb || !sbuf || !srgb) {
        free(pbuf); free(prgb); free(sbuf); free(srgb);
        fclose(fp); fclose(fs);
        return 0;
    }

    const uint64_t step_us = 33333u; /* 30 fps */
    uint64_t next_t = sim_now_us();
    uint32_t frames = 0;
    while (!__atomic_load_n(&rec_stop, __ATOMIC_SEQ_CST)) {
        sim_panel_draw(&P, pbuf, "REC");
        sim_display_front(sbuf);
        for (size_t i = 0; i < pnpx; i++) {
            uint32_t c = pbuf[i];
            prgb[i * 3 + 0] = (uint8_t)(c >> 16);
            prgb[i * 3 + 1] = (uint8_t)(c >> 8);
            prgb[i * 3 + 2] = (uint8_t)c;
        }
        for (size_t i = 0; i < scpx; i++) {
            uint32_t c = sbuf[i];
            srgb[i * 3 + 0] = (uint8_t)(c >> 16);
            srgb[i * 3 + 1] = (uint8_t)(c >> 8);
            srgb[i * 3 + 2] = (uint8_t)c;
        }
        if (fwrite(prgb, 1, pnpx * 3, fp) != pnpx * 3 ||
            fwrite(srgb, 1, scpx * 3, fs) != scpx * 3) {
            fprintf(stderr, "play-sim: rec write error in %s\n", opt_rec);
            break;
        }
        frames++;
        next_t += step_us;
        uint64_t now = sim_now_us();
        if (next_t > now) sim_sleep_us((uint32_t)(next_t - now));
    }
    fclose(fp);
    fclose(fs);
    FILE *fm = fopen(mpath, "w");
    if (fm) {
        fprintf(fm, "pw=%d\nph=%d\nsw=%d\nsh=%d\nfps=30\nframes=%u\n",
                P.w, P.h, SIM_W, SIM_H, frames);
        fclose(fm);
    }
    free(pbuf); free(prgb); free(sbuf); free(srgb);
    fprintf(stderr, "play-sim: recorded %u frames (%dx%d + %dx%d) to %s\n",
            frames, P.w, P.h, SIM_W, SIM_H, opt_rec);
    return 0;
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--scale") && i + 1 < argc) opt_scale = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--script") && i + 1 < argc) opt_script = argv[++i];
        else if (!strcmp(argv[i], "--shots") && i + 1 < argc) opt_shots = argv[++i];
        else if (!strcmp(argv[i], "--sd") && i + 1 < argc) sim_sd_path(argv[++i]);
        else if (!strcmp(argv[i], "--name") && i + 1 < argc) opt_name = argv[++i];
        else if (!strcmp(argv[i], "--headless")) opt_headless = 1;
        else if (!strcmp(argv[i], "--replay") && i + 1 < argc) opt_replay = argv[++i];
        else if (!strcmp(argv[i], "--replay-out") && i + 1 < argc) opt_replay_out = argv[++i];
        else if (!strcmp(argv[i], "--save-dump") && i + 1 < argc) opt_save_dump = argv[++i];
        else if (!strcmp(argv[i], "--skin") && i + 1 < argc) opt_skin = argv[++i];
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) opt_wav = argv[++i];
        else if (!strcmp(argv[i], "--rec") && i + 1 < argc) opt_rec = argv[++i];
        else {
            fprintf(stderr, "usage: %s [--scale N] [--script file] [--headless] "
                            "[--shots dir] [--sd image] [--name label] "
                            "[--skin file.ppm] [--wav file.wav] [--rec dir] "
                            "[--replay dump.bin] [--replay-out out.png] "
                            "[--save-dump dump.bin]\n", argv[0]);
            return 2;
        }
    }
    if (opt_skin && sim_panel_load_skin(opt_skin) != 0)
        return 2;
    if (opt_wav) {
        if (!opt_rec) {
            if (sim_audio_record(opt_wav) != 0)
                return 2;
        } else {
            FILE *wf = fopen(opt_wav, "wb");
            if (!wf) {
                fprintf(stderr, "play-sim: cannot open WAV %s\n", opt_wav);
                return 2;
            }
            fclose(wf);
        }
    }
#ifndef SIM_EVE_BT8XX
    if (opt_replay || opt_save_dump) {
        fprintf(stderr, "play-sim: %s needs SIM_EVE=bt8xxemu\n",
                opt_replay ? "--replay" : "--save-dump");
        return 2;
    }
#else
    if (opt_replay)
        return sim_eve_bt8xx_replay(opt_replay, opt_replay_out) == 0 ? 0 : 1;
#endif
    if (opt_scale < 1) opt_scale = 1;
    if (opt_scale > 4) opt_scale = 4;
    if (opt_headless && !opt_script) {
        fprintf(stderr, "play-sim: --headless needs --script\n");
        return 2;
    }

    map_fake_mmio();
    sim_now_us();                 /* t = 0 */
    sim_leds_probe();             /* learn hal_leds.c's map before the app runs */
    sim_start_timer_thread();
    pthread_t app, rec_tid;
    int rec_started = 0;
    pthread_create(&app, 0, app_thread, 0);
    if (opt_rec) {
        wait_swaps(2);
        if (opt_wav && sim_audio_record(opt_wav) != 0)
            fprintf(stderr, "play-sim: continuing without WAV capture\n");
        if (pthread_create(&rec_tid, 0, rec_thread, 0) == 0)
            rec_started = 1;
        else
            fprintf(stderr, "play-sim: failed to start rec thread\n");
    }

    if (opt_headless) {
        script_thread(0);
        if (rec_started) {
            __atomic_store_n(&rec_stop, 1, __ATOMIC_SEQ_CST);
            pthread_join(rec_tid, 0);
        }
        if (opt_wav) sim_audio_stop_record();
        int rc = script_failed ? 1 : 0;
        /* A finite test must finish before the runner reports: a `quit` (or
         * the end of the script) cannot hide a result not yet printed. */
        if (&sim_app_finite != 0 && sim_app_finite && wait_app(120000) != 0) {
            fprintf(stderr, "play-sim: the test app did not return within 120 s\n");
            rc = 1;
        }
        if (__atomic_load_n(&app_done, __ATOMIC_SEQ_CST) && app_rc != 0) {
            fprintf(stderr, "play-sim: the app returned %d\n", app_rc);
            rc = 1;
        }
#ifdef SIM_EVE_BT8XX
        if (opt_save_dump && sim_eve_bt8xx_save_dump(opt_save_dump) != 0)
            rc = 1;
#endif
        return rc;
    }
    if (opt_script) {
        pthread_t t;
        pthread_create(&t, 0, script_thread, 0);
        pthread_detach(t);
    }
    int rc = run_window();
    if (rec_started) {
        __atomic_store_n(&rec_stop, 1, __ATOMIC_SEQ_CST);
        pthread_join(rec_tid, 0);
    }
    if (opt_wav) sim_audio_stop_record();
    if (rc == 0 && __atomic_load_n(&app_done, __ATOMIC_SEQ_CST) && app_rc != 0) rc = 1;
    return rc;
}
