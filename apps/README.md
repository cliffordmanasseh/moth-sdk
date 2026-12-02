# Apps

| App | What it is | Build |
|---|---|---|
| `hello_play` | the minimal libplay app and template: display, build ID, pad events | `make hello-image` |
| `selftest` | libplay module self-test, PASS/FAIL/SKIP on screen and over USB (`tools/selftest_read.py`) | `make selftest-image` |
| `audio_sine` | I2S0 + eDMA + SGTL5000 audio output example | `make audio-sine-image` |

`make hello-midi` builds `hello_play` against the USB-MIDI composite variant of the USB driver (`HAL_USB_MIDI=1`).

Each `*-image` target writes `build/<app>_p0_0xb1000.ppf`, which `make flash IMG=<app>` writes to the Play.

## A new app in its own repo

Add this repo as a submodule (here at `sdk/`) and include `libplay/app.mk`:

```make
LIBPLAY_DIR ?= sdk
include $(LIBPLAY_DIR)/libplay/app.mk

build/app/main.o: main.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
build/app.elf: $(LP_OBJ) build/app/main.o
	$(CC) $^ $(LP_LINK) $(LP_LD_PLAY) -o $@
build/app.bin: build/app.elf
	$(OBJCOPY) -O binary --gap-fill 0xFF $< $@
image: build/app.bin
	$(call LP_IMAGE,build/app.bin,app)
```

`app.mk` provides the toolchain (`CROSS`, default `arm-none-eabi-`), `CFLAGS`, and the source sets in their link order:
- `LP_OBJ`: every driver;
- `LP_MIDI_OBJ`: the same with the USB-MIDI composite USB driver;
- `LP_BASE_OBJ`: the minimum set (boot, clocks, USB, display, SD, panel input, heap stubs) to add drivers to;
- `LP_UI_OBJ` and `LP_FONT_OBJ`: the UI font loader and the built-in font blocks.

Linker scripts:
- `LP_LD_PLAY`: flash and SRAM only;
- `LP_LD_VIDEO`: adds the SDRAM video window (needed by `hal_video.c`) and a heap for `malloc`;
- `LP_LD_APP`: adds RAM-function windows (`.ramfunc`, `.ramfunc_hi`) and SDRAM `.bss` sections.

All three reserve the app id word at `0x410` that `LP_IMAGE` (`tools/make_app_image.py`) fills in; an image linked any other way is refused by the packager and the flasher.

To run the app in the simulator as well, include `$(LP)/sim/sim.mk` (see [sim/README.md](../sim/README.md)).
