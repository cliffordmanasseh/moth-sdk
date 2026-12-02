# moth-sdk

An open-source bare-metal C SDK and host simulator for the NXP MK66FN2M0-based Polyend Play hardware (EVE display, 8x20 RGB pad matrix, 15 capacitive-touch knobs, rotary encoder, MIDI DIN/USB, SD card, and SGTL5000 I2S audio).

> **Disclaimer:** This is an unofficial community SDK. It is not affiliated with, endorsed by, or supported by Polyend. Flashing your own firmware is at your own risk.

## Layout

- `libplay/`: the hardware abstraction library: `include/` (start with `play_hal.h`), `src/` (drivers, startup code), linker scripts and `app.mk` (build rules for apps).
- `apps/`: example applications: `hello_play` (the template for a new app), `selftest` (hardware self-test), `audio_sine` (audio output).
- `sim/`: `play-sim`, a host simulator that runs the unchanged app and libplay code on a PC, with an EVE display model, panel, MIDI and ALSA audio.
- `tests/`: host unit tests (MIDI, audio, FAT32, encoders, knobs, touch, LEDs, UI, flashing tool).
- `tools/`: flashing, screenshot, font-packing and image-packaging utilities.
- `assets/fonts/`: the UI fonts (SIL OFL) and their converted EVE blocks.

## Requirements

- **Firmware:** the [Arm GNU Toolchain](https://developer.arm.com/downloads/-/arm-gnu-toolchain-downloads) for `arm-none-eabi` (tested with 14.2) on `PATH`, or pass its prefix: `make CROSS=/path/to/bin/arm-none-eabi- ...`.
- **Host tests:** `gcc`, GNU `make`, Python 3.8+, `mkfs.fat` (dosfstools), `mkfs.exfat` (exfatprogs) and `sgdisk` (gdisk).
- **Simulator:** x86-64 Linux with the X11 and ALSA development headers (Debian/Ubuntu: `libx11-dev libasound2-dev`).
- **Python packages:** `pip install -r requirements.txt` (pyusb for talking to the device, Pillow for the font tools and simulator tests).

## Quick start

```bash
make test               # all host unit tests (no hardware needed)
make sim                # run hello_play in the host simulator
make sim-test           # scripted simulator screenshot tests
make selftest-image     # build build/selftest_p0_0xb1000.ppf
make flash IMG=selftest # flash it (the Play must be in its USB update mode)
```

`make flash-permissions` installs a udev rule so the flashing tools can open the device without root.

### Flashing safety

`tools/play_flash.py` only ever erases and writes the application window (`0x0..0xB0FFF`); it refuses raw binaries, images with records outside that window, images that fail the bootloader contract (stack pointer, reset vector, flash configuration field) and images that were not packaged by `tools/make_app_image.py`. After flashing it reads the image back over USB and compares it. Use `make flash-dry IMG=...` to check an image without touching the device.

## Writing an app

Start from `apps/hello_play/main.c` and see [apps/README.md](apps/README.md) for building an app in its own repository against this SDK. Diagnostics that every libplay image exposes over USB are documented in `libplay/include/hal_debug.h`.

## Third-party code and provenance

- `libplay/src/hal_usb.c`: the USB control-endpoint engine is a port of the Teensy 3.x core library's `usb_dev.c` (PJRC.COM, LLC).
- `libplay/src/hal_audio.c`: the SGTL5000 power-up sequence and the I2S settings follow the Teensy Audio Library (Paul Stoffregen).
- `libplay/include/mk66_regs.h`: generated from NXP's MK66F18 CMSIS-SVD file.
- Fonts in `assets/fonts/`: SIL Open Font License 1.1.

Their licence texts are in the files concerned and in [THIRD_PARTY.md](THIRD_PARTY.md).

## Interoperability & USB IDs

- **Bootloader update protocol:** `tools/play_flash.py` implements a clean-room host client for the device's USB HID update mode (`16D0:0EA0`), developed through black-box USB protocol observation on user-owned hardware solely for interoperability. No vendor bootloader code or firmware is included.
- **USB Vendor/Product IDs:** Applications built with `libplay` use `pid.codes` test IDs (`1209:0001` for vendor-debug, `1209:0002` for composite USB-MIDI) pending a dedicated `1209:xxxx` allocation from `pid.codes`.

## License

The SDK is licensed under the [MIT License](LICENSE). Third-party components keep their own licences; see [THIRD_PARTY.md](THIRD_PARTY.md).
