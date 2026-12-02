# play-sim: the Play UI on a PC, in real time

play-sim runs the **unchanged** app and libplay code on a Linux PC, in a
window or headless.  It gives you:
- the screen, drawn by executing the real EVE command words;
- a drawn panel with the 8×20 pads and their LEDs, the 5 screen keys, the
  6 right buttons, the encoder and the 15 knobs;
- MIDI as a real ALSA port;
- audio through ALSA, at the board's 44.1 kHz / 128-frame blocks;
- the SD card as an image file.

Use it to iterate on UI and app logic without flashing.

**Host UI simulator.** It models the HAL contract, not the chip: timing,
interrupts, DMA, the physical LED order and power are not simulated.  The
board selftest stays the hardware check.

## Requirements

- x86-64 Linux.  play-sim builds on nothing else: `sim_irq.h` uses x86-64
  assembler and the font objects are `elf64-x86-64`.
- gcc and objcopy (binutils).
- libX11 and ALSA (libasound) development headers, e.g. `libx11-dev` and
  `libasound2-dev`.  The window is plain Xlib, so it also runs under
  XWayland.
- Python 3 with Pillow for `make sim-test` (`pip install -r requirements.txt`).
- `mkfs.fat` (dosfstools) to make the SD card image.

## Make targets

```
make sim                     hello_play in a window, build/sim/sd.img as the card
make sim SIM_ARGS="--scale 3"   bigger window (1-4)
make sim-watch               rebuild + restart on every save (SIM_WATCH=hello_play)
make sim-test                run sim/tests/*.txt headless, compare with sim/golden/
make sim-golden              accept the current shots as the new goldens
```

The binaries are `build/sim/<app>` (here `hello_play` and `selftest`).

## Controls

| Panel | Mouse | Keyboard | Sends |
|---|---|---|---|
| pads (8×20; the last 4 columns are the four right-hand pads of each row) | click / hold | row 1: `QWERTYUI` `ASDFGHJK` | TCA8418 key event → real `hal_keypad_decode` |
| screen keys 1-5 | click | F1-F5 | mux channels 0, 3, 7, 8, 9 |
| right buttons 1-6 | click | 1-6 | mux channels 1, 2, 4, 5, 11, 10 |
| encoder | wheel; click = push | Up/Down; Enter or Space = push | `hal_encoder_poll` detents; push = mux 6 |
| knobs 1-15 | drag up/down, wheel; dragging touches the knob | — | values → real `hal_knobs15.c`; touch → fake touch controller → real `hal_touch.c` |
| — | — | F12 | screenshot (screen and whole window) to `build/sim/shots/` |
| — | — | Esc | quit |

The mux channel numbers match `hal_buttons_mux.c`.

## What runs, and what is replaced

Fake input and output enter at the lowest layer that has no register
access, so the real decode, mapping and drawing code runs.

| Real code (compiled for the host, unchanged) | Replaced in `sim/` |
|---|---|
| app sources (`main()` is renamed `play_main` with `-Dmain=`) | `startup.c`: the runner calls `hal_init()` and then `play_main()` on the app thread |
| `hal_ui.c`, `hal_ui_font.c`, `ui_fonts.c`, the `.eve`/`.l8` font blocks | `hal_eve_cmd.c`, `hal_display_font.c` → `sim_eve.c` (rasteriser, default) or `sim_eve_bt8xx.c` (BT8xx emulator) |
| `hal_keypad.c`, `hal_keypad_map.c` | `hal_i2c.c` → two fake TCA8418 chips at 0x34 (`sim_hal.c`) |
| `hal_touch.c`, `hal_knobs_map.c` | `hal_i2c.c` → two fake touch controllers at 0x28 |
| — | `hal_input.c`: same queue; the app's `hal_input_poll()` drives the scan instead of the 1 kHz tick |
| — | `hal_buttons_mux.c` (reads GPIOA): same events, `8 + channel` |
| `hal_knobs15.c`, `encoder_core.c` | the knob mux pipeline → `hal_knobs15_set_raw()` per knob; `hal_knobs_adc()` reads 0 |
| — | `hal_encoder.c` (ADC axes): returns detents |
| `hal_leds.c` | `hal_ws2812.c` → frame capture; the panel uses `hal_leds.c`'s own pad map |
| `midi.c`, `midi_port.c`, `midi_sync_core.c`, `hal_midi_sync.c` (USB-MIDI build) | `hal_midi_uart.c`, USB-MIDI in `hal_usb.c` → ALSA client "Play Sim", ports DIN and USB (`sim_midi.c`) |
| `fat32.c`, `sd_io.c`, `sample_wav.c` | `hal_sd.c` → 512-byte blocks of an image file |
| — | `hal_display.c` text pages → the same EVE command words (`sim_display.c`) |
| — | `hal_audio.c` (I2S + SGTL5000) → ALSA PCM (`sim_audio.c`); without an ALSA device the callback is still paced at one block per 2.9 ms |
| — | `hal_timer.c` (PIT0 10 kHz) → a timer thread; `hal_millis`/`hal_micros` from the PC clock |
| — | clock, SDRAM, display, USB and I²C init → no-ops |

**Interrupts.** The app's `cpsid i` / `cpsie i` inline asm stays as written.
`sim_irq.h` (force-included) turns them into assembler macros for a
PRIMASK model, so the PIT callback never runs inside a masked section.

## The EVE model (`sim_eve.c`)

Coprocessor commands:
- `CMD_DLSTART`, `CMD_SWAP`, `CMD_TEXT`, `CMD_SETFONT2`, `CMD_SETBITMAP`.

Display-list words:
- `DISPLAY`, `CLEAR`, `CLEAR_COLOR_RGB`, `COLOR_RGB`, `COLOR_A`, `LINE_WIDTH`;
- `SCISSOR_XY` (`0x1B`, x and y 11 bits each) and `SCISSOR_SIZE` (`0x1C`,
  width and height 12 bits each), the FT81x layout; the scissor clips
  drawing and `CLEAR`;
- `BITMAP_HANDLE`, `CELL`, `BITMAP_SOURCE`/`LAYOUT`/`SIZE`, `VERTEX_FORMAT`;
- `BEGIN`, `END`, `VERTEX2F`, `VERTEX2II`.

Primitives and formats:
- primitives BITMAPS, LINES, LINE_STRIP, RECTS and EDGE_STRIP_A/B/L/R;
- bitmap formats L1, L4, L8, RGB565, ARGB4 and ARGB1555, tinted by `COLOR_RGB`.

The status bar counts every unknown or unmodelled word and any text in a
ROM font, so nothing is dropped silently.  ROM-font text is drawn with the
space16 host font as a legible stand-in (EVE ROM glyphs are not available),
so text pages stay readable in screenshots.

Behaviour that matches the real chip and matters for UI code:
- **`CLEAR` uses the clear colour, not `COLOR_RGB`.**  `hal_ui_begin()`
  sends `CLEAR_COLOR_RGB(bg)` before `CLEAR`.
- **`EDGE_STRIP_A` fills from each edge up to the top of the screen**, B
  down to the bottom.  `hal_ui_polygon()` uses `EDGE_STRIP_B` inside a
  `SCISSOR_XY`/`SCISSOR_SIZE` set to the polygon's bounding box, so the fill
  stays inside the box.
- **Bitmap handles and fonts persist across frames.**  The graphics context
  (colour, line width, scissor, …) resets at every `CMD_DLSTART`.
- **`VERTEX2II` coordinates are 9-bit**, so a bitmap at a negative y wraps
  off-screen.

Choices where the datasheet leaves room:
- **Rectangles** at the default 1 px line width cover their corner pixels
  inclusively.
- **Lines** are 1 px Bresenham without antialiasing.
- **Edge-strip spans** are half-open in x.
- **`CMD_SWAP`** is paced to about 60 Hz.

## The BT8xx emulator backend (optional)

The default engine is the in-tree rasteriser above.  `SIM_EVE=bt8xxemu`
replaces it with the Bridgetek BT8xx emulator (FT810 mode).  That library
is proprietary and is not part of this repository: install it yourself and
point `EVE_EMU_ROOT` at the directory that holds
`usr/include/bt8xxemu.h` and `usr/lib/x86_64-linux-gnu/libbt8xxemu.so`.
There is no default; without `EVE_EMU_ROOT` the build stops with an error.

```
make SIM_EVE=bt8xxemu EVE_EMU_ROOT=/path/to/eve-emu sim
```

What is routed to the emulator:
- `eve_cmd_*`: the RAM_CMD ring at `0x308000`, `REG_CMD_WRITE`/`READ`,
  4 KiB wrap, space flow control and bounded wait-idle;
- `eve_cmdb_*`: `REG_CMDB_SPACE` / `REG_CMDB_WRITE`;
- `hal_display_upload_ramg`, `hal_display_read_ramg`, `hal_display_set_font`
  and `hal_eve_read_reg`;
- the board display registers: HSIZE=240, VSIZE=320, ROTATE=6, SWIZZLE=2,
  PCLK=9, and the board's timing values.

Screenshots come from the emulator's Graphics callback.  The callback
receives the unturned 240x320 panel and play-sim transposes it to the
upright 320x240.  Text in ROM fonts uses the emulator's real ROM glyphs.

`--replay`, `--save-dump` and the `dump` script command exist only in this
backend; the raster build refuses them.

### State dump / replay

Replay a saved EVEDUMP1 file:

```
build/sim/hello_play --replay dump.bin --replay-out dump.png
```

`--save-dump FILE` writes the emulator's state in the same format after a
headless script, and a `dump FILE` script line does it at that point.  A
dump is a live capture; take it on a static screen.  The emulator keeps the
just-rendered DL in a shadow until the next swap, so its save path
re-swaps once to make RAM_DL match the frame; a second save without a new
page can toggle back.

### Font upload and binding tests

```
make SIM_EVE=bt8xxemu EVE_EMU_ROOT=/path/to/eve-emu sim-upload-test
make SIM_EVE=bt8xxemu EVE_EMU_ROOT=/path/to/eve-emu sim-font-bind
```

`sim-upload-test` uses the real `hal_display_upload_ramg()` path: source
CRC-32, RAM_G readback CRC, one slow retry.  The backend flips a byte after
the fast upload; the test requires the readback CRC to catch it and the
slow path to repair it.  It also flips both attempts (must return `-2`),
uploads a 4,095-byte odd block through the slow path (with the 4-byte zero
pad), and uploads the real fixed UI fonts plus kanji atlas with zero retries
and zero failures.  The CRC is computed by the MCU from bytes read back from
RAM_G; the emulator does not model `CMD_MEMCRC`, so the test does not
depend on it.

`sim-font-bind` checks the binding API and the handle range: it loads
Space Mono 16 on handles 1, 7, 14 and 26, refuses the reserved handle 15,
checks that `hal_ui_font_bind()` refuses outside a DL and that
`hal_ui_begin()` emits `CMD_SETFONT2` for every recorded font, and leaves
handle 30 as a ROM font.  It saves the page it draws to
`build/sim/shots/font_bind/font_bind.png` for a visual check.

Both are finite tests: they define `const int sim_app_finite = 1`, print
PASS or FAIL and return.  The runner waits for them and exits non-zero on a
failure.

## Scripts and tests

Scripts drive the panel, in a window (`--script FILE`) or with
`--headless --script FILE`.  Rows, columns, keys, buttons and knobs count
from 1:

| Command | Effect |
|---|---|
| `wait MS` | sleep |
| `pad R C` | press and release a pad (`press R C` / `release R C` for one edge) |
| `key N` | tap screen key N (1-5) |
| `button N` | tap right button N (1-6) |
| `push` | tap the encoder push |
| `turn N` | turn the encoder N detents (negative = back) |
| `knob K VALUE` | set knob K to VALUE (0-4095) |
| `waitpage N` | wait up to 60 s until `hal_debug_misc[3] & 0x7F == N`; a timeout fails the script |
| `marker` | print `hal_debug_misc[3] & 0x7F` and the swap count |
| `waitexit MS` | wait up to MS for the app's `main()` to return; a timeout fails the script |
| `shot NAME` | save the screen at 1:1 (320×240) after three more swaps |
| `shotnow NAME` | save the screen now (for a static page that swapped once) |
| `winshot NAME` | save the whole panel |
| `dump FILE` | save the EVE state (bt8xxemu only) |
| `quit` | end the script |
| `# ...` | comment |

`waitpage`/`marker` read the page marker an app may publish in the low
seven bits of `hal_debug_misc[3]`.

Exit status with `--headless`: non-zero if a script line failed, or if the
app's `main()` returned non-zero.  An app that defines
`const int sim_app_finite = 1` is always waited for (up to 120 s), even
after `quit`, so a test cannot pass before it has printed its result.

In `sim/tests/*.txt`:
- a `# app: NAME` line names the binary in `build/sim/`;
- tests may share an SD card (`# card: NAME`) and then run in file-name
  order; every other test gets a fresh blank card.

`make sim-test` compares every shot with `sim/golden/` and writes a
`_diff.png` for any change.  The goldens are for the default raster backend;
the bt8xxemu backend draws real ROM glyphs and will not match them.  Keep
audio playback out of golden shots: it depends on real time.

To check MIDI by hand, run `aseqdump -p "Play Sim:0"` (DIN) or
`"Play Sim:1"` (USB) while `make sim` is running.  You can also connect
the ports to a DAW.

## Using play-sim from your own app repo

With this SDK in your repo (for example as a submodule at `sdk/`), add to
your Makefile:

```make
LIBPLAY_DIR := sdk
include $(LIBPLAY_DIR)/libplay/app.mk
SIM_APP_CFLAGS := -Iapps/myapp
include $(LP)/sim/sim.mk
$(eval $(call SIM_APP,myapp,apps/myapp/main.c apps/myapp/other.c))

sim-test: $(SIM_B)/myapp
	$(PYTHON) $(LP)/sim/simtest.py --root . --lp $(LP)
sim-watch:
	$(PYTHON) $(LP)/sim/watch.py myapp $(LP) $(SIM_ARGS)
```

That builds `build/sim/myapp`.  Keep your scripts in `sim/tests/` and your
goldens in `sim/golden/` of your own repo.  App sources must not touch
registers directly, which libplay's rules already require.  If an app
needs a driver that has no shim yet, the link error names it: add the shim
to `sim_hal.c`.
