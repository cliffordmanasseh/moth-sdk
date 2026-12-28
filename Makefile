# SPDX-License-Identifier: MIT
# moth-sdk: libplay, an unofficial SDK for the Polyend Play.
#
#   make libplay            libplay/libplay.a
#   make test               every host test (no hardware)
#   make selftest-image     the board selftest (.ppf)
#   make sim                hello_play in the host simulator
#
# Apps outside this repo include libplay/app.mk (see apps/README.md).

LIBPLAY_DIR := .
LPB         := build
include libplay/app.mk

FLASH_PYTHON ?= $(PYTHON)

# ---- play-sim (host UI simulator) ----
include sim/sim.mk
SIM_APP_CFLAGS :=
$(eval $(call SIM_APP,hello_play,apps/hello_play/main.c))
$(eval $(call SIM_APP,selftest,apps/selftest/main.c))
SIM_APPS := $(SIM_B)/hello_play $(SIM_B)/selftest
sim: $(SIM_B)/hello_play $(SIM_B)/sd.img
	$(SIM_B)/hello_play --name hello_play --sd $(SIM_B)/sd.img $(SIM_ARGS)
sim-test: $(SIM_APPS)
	$(PYTHON) sim/simtest.py --root . --lp .
sim-golden: $(SIM_APPS)
	$(PYTHON) sim/simtest.py --root . --lp . --update
# Rebuild and restart the simulator on every save (SIM_WATCH=<app>).
SIM_WATCH ?= hello_play
sim-watch:
	$(PYTHON) sim/watch.py $(SIM_WATCH) . $(SIM_ARGS)

# The forced-corruption proof needs the bt8xxemu backend (it has the RAM_G
# corruption hook).  The rasteriser is not part of this test.
ifeq ($(SIM_EVE),bt8xxemu)
$(eval $(call SIM_APP,upload_crc,sim/test_upload_crc.c))
$(eval $(call SIM_APP,font_bind,sim/font_bind_test.c))
sim-upload-test: $(SIM_B)/upload_crc
	$(SIM_B)/upload_crc --headless --script sim/upload_crc.txt
sim-font-bind: $(SIM_B)/font_bind
	$(SIM_B)/font_bind --headless --script sim/font_bind.txt --shots build/sim/shots/font_bind
else
sim-upload-test:
	@echo "sim-upload-test needs SIM_EVE=bt8xxemu"; exit 2
sim-font-bind:
	@echo "sim-font-bind needs SIM_EVE=bt8xxemu"; exit 2
endif

all: libplay hello selftest

libplay: libplay/libplay.a
libplay/libplay.a: $(LP_OBJ)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $^

# ---------------------------------------------------------------- apps ----
define LP_APP
build/$(1)/main.o: apps/$(2)/main.c
	@mkdir -p $$(dir $$@)
	$$(CC) $$(CFLAGS) $(4) -c $$< -o $$@
build/$(1).elf: $(3) build/$(1)/main.o
	$$(CC) $$^ $$(LP_LINK) $(5) -Wl,-Map=build/$(1).map -o $$@
	$$(SIZE) $$@
build/$(1).bin: build/$(1).elf
	$$(OBJCOPY) -O binary --gap-fill 0xFF $$< $$@
endef

SELFTEST_EXTRA := build/libplay/src/hal_audio.o \
                  build/libplay/src/audio_out_core.o \
                  build/libplay/src/hal_encoder.o build/libplay/src/hal_leds.o \
                  build/libplay/src/hal_touch.o build/libplay/src/fat32.o \
                  build/libplay/src/midi.o build/libplay/src/hal_midi_uart.o \
                  build/libplay/src/hal_timer.o
SELFTEST_OBJ := $(filter-out build/libplay/src/hal_usb.o,$(LP_BASE_OBJ)) \
                $(SELFTEST_EXTRA) $(LP_USBMIDI_OBJ)

$(eval $(call LP_APP,hello,hello_play,$(LP_OBJ),,$(LP_LD_PLAY)))
$(eval $(call LP_APP,hello_midi,hello_play,$(LP_MIDI_OBJ),,$(LP_LD_PLAY)))
$(eval $(call LP_APP,selftest,selftest,$(SELFTEST_OBJ),,$(LP_LD_VIDEO)))

AUDIO_SINE_OBJ := $(LP_BASE_OBJ) build/libplay/src/hal_audio.o \
                  build/libplay/src/audio_out_core.o build/libplay/src/hal_timer.o
$(eval $(call LP_APP,audio_sine,audio_sine,$(AUDIO_SINE_OBJ),,$(LP_LD_VIDEO)))

hello: build/hello.bin
hello-midi: build/hello_midi.bin
selftest: build/selftest.bin
audio-sine: build/audio_sine.bin

hello-image: hello
	$(call LP_IMAGE,build/hello.bin,hello)
selftest-image: selftest
	$(call LP_IMAGE,build/selftest.bin,selftest)
audio-sine-image: audio-sine
	$(call LP_IMAGE,build/audio_sine.bin,audio_sine)
images: hello-image selftest-image audio-sine-image

# --------------------------------------------------------------- fonts ----
ui-fonts:
	$(PYTHON) tools/eve_font.py assets/fonts/ArchivoBlack-Regular.ttf 28 0x00050000 assets/fonts/archivo28.eve
	$(PYTHON) tools/eve_font.py assets/fonts/ArchivoBlack-Regular.ttf 18 0x0005B000 assets/fonts/archivo18.eve
	$(PYTHON) tools/eve_font.py assets/fonts/SpaceMono-Regular.ttf 16 0x00060000 assets/fonts/space16.eve
	$(PYTHON) tools/eve_font.py assets/fonts/SpaceMono-Regular.ttf 12 0x00064000 assets/fonts/space12.eve
	$(PYTHON) tools/eve_font.py assets/fonts/SpaceMono-Regular.ttf 10 0x00068000 assets/fonts/space10.eve
	$(PYTHON) tools/eve_font.py assets/fonts/ArchivoBlack-Regular.ttf 48 0x000A4000 assets/fonts/archivo48_digits.eve --digits
	$(PYTHON) tools/kanji_atlas.py assets/fonts/DelaGothicOne-Regular.ttf assets/fonts/kanji128.l8
font-test:
	$(PYTHON) tools/eve_font_check.py

# ---------------------------------------------------------- host tests ----
HOST := $(HOSTCC) -std=gnu11 -O2 -Wall -Wextra -Werror -Ilibplay/include
define HOST_TEST
build/$(1): $(2)
	@mkdir -p $$(dir $$@)
	$$(HOST) $(2) -o $$@ -lm
$(1): build/$(1)
	./build/$(1)
endef
$(eval $(call HOST_TEST,midi-test,tests/midi/test_midi.c libplay/src/midi.c))
$(eval $(call HOST_TEST,usb-midi-test,tests/midi/test_usb_midi.c libplay/src/midi.c))
$(eval $(call HOST_TEST,midi-sync-test,tests/midi/test_sync.c libplay/src/midi_sync_core.c))
$(eval $(call HOST_TEST,audio-out-test,tests/audio/test_output.c libplay/src/audio_out_core.c))
$(eval $(call HOST_TEST,sample-wav-test,tests/sample/test_sample.c libplay/src/sample_wav.c))
$(eval $(call HOST_TEST,encoder-test,tests/encoder/test_encoder.c libplay/src/encoder_core.c))
$(eval $(call HOST_TEST,knob-test,tests/knobs/test_knobs.c libplay/src/hal_knobs_map.c))
$(eval $(call HOST_TEST,knob15-test,tests/knobs/test_knobs15.c libplay/src/hal_knobs15.c libplay/src/hal_knobs_map.c libplay/src/encoder_core.c))
$(eval $(call HOST_TEST,input-test,tests/input/test_input.c libplay/src/hal_input.c))
$(eval $(call HOST_TEST,touch-test,tests/touch/test_touch.c libplay/src/hal_touch.c libplay/src/hal_knobs_map.c))
$(eval $(call HOST_TEST,led-test,tests/leds/test_leds.c libplay/src/hal_leds.c libplay/src/hal_keypad_map.c))
build/custom-font-test: tests/ui/test_custom_font.c libplay/src/hal_ui_font.c
	@mkdir -p $(dir $@)
	$(HOST) $^ -o $@
custom-font-test: build/custom-font-test
	./build/custom-font-test

build/ui-test: tests/ui/test_ui.c libplay/src/hal_ui.c
	@mkdir -p $(dir $@)
	$(HOST) $^ -o $@
ui-test: build/ui-test
	./build/ui-test

build/eve-cmd-burst-test: tests/ui/test_eve_cmd_burst.c
	@mkdir -p $(dir $@)
	$(HOST) $^ -o $@
eve-cmd-burst-test: build/eve-cmd-burst-test
	./build/eve-cmd-burst-test

# Card images (64 MiB each) are made here and deleted after each test.
FAT32_TMP ?= build/test-images
build/fat32-test: tests/fat32/test_fat32.c libplay/src/fat32.c
	@mkdir -p $(dir $@)
	$(HOST) $^ -o $@
build/fat32-stream-test: tests/fat32/test_stream.c libplay/src/fat32.c
	@mkdir -p $(dir $@)
	$(HOST) $^ -o $@
build/sd-io-test: tests/fat32/test_sd_io.c libplay/src/sd_io.c libplay/src/fat32.c
	@mkdir -p $(dir $@)
	$(HOST) $^ -o $@
build/fat32-atomic-test: tests/fat32/test_atomic.c libplay/src/fat32.c
	@mkdir -p $(dir $@)
	$(HOST) $^ -o $@
fat32-test: build/fat32-test
	@mkdir -p $(FAT32_TMP)
	$(PYTHON) tests/fat32/mkimage.py $(FAT32_TMP)/fat32_test.img
	./build/fat32-test $(FAT32_TMP)/fat32_test.img
	$(PYTHON) tests/fat32/verify.py $(FAT32_TMP)/fat32_test.img
	rm -f $(FAT32_TMP)/fat32_test.img
fat32-stream-test: build/fat32-stream-test
	@mkdir -p $(FAT32_TMP)
	$(PYTHON) tests/fat32/mkimage.py $(FAT32_TMP)/fat32_stream.img
	./build/fat32-stream-test $(FAT32_TMP)/fat32_stream.img
	rm -f $(FAT32_TMP)/fat32_stream.img
sd-io-test: build/sd-io-test
	@mkdir -p $(FAT32_TMP)
	$(PYTHON) tests/fat32/mkimage.py $(FAT32_TMP)/fat32_sdio.img
	./build/sd-io-test $(FAT32_TMP)/fat32_sdio.img
	rm -f $(FAT32_TMP)/fat32_sdio.img
fat32-atomic-test: build/fat32-atomic-test
	@mkdir -p $(FAT32_TMP)
	$(PYTHON) tests/fat32/mkimage.py $(FAT32_TMP)/fat32_atomic.img
	./build/fat32-atomic-test $(FAT32_TMP)/fat32_atomic.img
	$(PYTHON) tests/fat32/verify_atomic.py $(FAT32_TMP)/fat32_atomic.img
	rm -f $(FAT32_TMP)/fat32_atomic.img

build/fat32-layout-test: tests/fat32/test_layout.c libplay/src/fat32.c
	@mkdir -p $(dir $@)
	$(HOST) $^ -o $@
build/fat32-edge-test: tests/fat32/test_edge.c libplay/src/fat32.c
	@mkdir -p $(dir $@)
	$(HOST) $^ -o $@
fat32-edge-test: build/fat32-edge-test
	./build/fat32-edge-test
fat32-layout-test: build/fat32-layout-test
	@mkdir -p $(FAT32_TMP)/layouts
	$(PYTHON) tests/fat32/mklayouts.py $(FAT32_TMP)/layouts
	./build/fat32-layout-test $(FAT32_TMP)/layouts/mbr0b.img 0
	./build/fat32-layout-test $(FAT32_TMP)/layouts/mbr0c.img 0
	./build/fat32-layout-test $(FAT32_TMP)/layouts/super.img 0
	./build/fat32-layout-test $(FAT32_TMP)/layouts/gpt.img 1
	./build/fat32-layout-test $(FAT32_TMP)/layouts/exfat.img 1
	./build/fat32-layout-test $(FAT32_TMP)/layouts/fat16.img 1
	rm -rf $(FAT32_TMP)/layouts

test: midi-test usb-midi-test midi-sync-test audio-out-test sample-wav-test fat32-stream-test sd-io-test encoder-test knob-test knob15-test input-test touch-test led-test ui-test \
      eve-cmd-burst-test custom-font-test fat32-test fat32-atomic-test fat32-layout-test fat32-edge-test flash-test screenshot-test font-test

flash-test:
	$(PYTHON) tests/flash/test_flash.py

screenshot-test:
	$(PYTHON) tools/play_screenshot.py --selftest

# ------------------------------------------------------------- flash ----
# Only the application window is written; tools/play_flash.py refuses raw
# binaries, multi-region PPFs and images without a libplay build stamp.
IMG ?=
flash:
	@test -n "$(IMG)" || { echo "usage: make flash IMG=<app|file.ppf> [DRY=1]"; exit 2; }
	$(FLASH_PYTHON) tools/play_flash.py "$(IMG)" $(if $(DRY),--dry-run) $(if $(DUMP),--dump "$(DUMP)") --results auto
flash-dry:
	@test -n "$(IMG)" || { echo "usage: make flash-dry IMG=<app|file.ppf>"; exit 2; }
	$(FLASH_PYTHON) tools/play_flash.py "$(IMG)" --dry-run
flash-verify:
	@test -n "$(IMG)" || { echo "usage: make flash-verify IMG=<app|file.ppf>"; exit 2; }
	$(FLASH_PYTHON) tools/play_flash.py "$(IMG)" --verify-only $(if $(DUMP),--dump "$(DUMP)") --results auto
flash-permissions:
	# 70-: must sort before systemd's 73-seat-late.rules, which applies the
	# uaccess tag to the logged-in user.
	sudo install -m 0644 tools/70-play.rules /etc/udev/rules.d/70-play.rules
	sudo udevadm control --reload-rules
	sudo udevadm trigger

clean:
	rm -rf build libplay/libplay.a

.PHONY: all libplay hello hello-midi selftest audio-sine \
        hello-image selftest-image audio-sine-image images \
        ui-fonts font-test midi-test usb-midi-test encoder-test knob-test knob15-test input-test touch-test \
        led-test ui-test eve-cmd-burst-test custom-font-test fat32-test fat32-atomic-test fat32-layout-test fat32-edge-test flash-test screenshot-test test clean \
        sim sim-test sim-golden sim-watch sim-upload-test sim-font-bind flash flash-dry flash-verify flash-permissions
