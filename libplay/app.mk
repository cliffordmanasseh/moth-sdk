# SPDX-License-Identifier: MIT
# libplay build rules for apps.  Include this from an app's Makefile:
#
#   LIBPLAY_DIR ?= sdk            # path to the libplay repo (submodule)
#   include $(LIBPLAY_DIR)/libplay/app.mk
#
# It defines the toolchain, CFLAGS, the libplay source sets (in link order),
# the rule that compiles them into $(LPB)/, the custom UI font objects, and
# the image helper $(LP_IMAGE).

LIBPLAY_DIR ?= .
LP          := $(patsubst %/,%,$(LIBPLAY_DIR))
LPB         ?= build/lp

# Arm GNU Toolchain (arm-none-eabi, tested with 14.2) on PATH, or set CROSS
# to its prefix, e.g. CROSS=/opt/arm-gnu-toolchain/bin/arm-none-eabi-
CROSS   ?= arm-none-eabi-
PYTHON  ?= python3
HOSTCC  ?= gcc
CC      := $(CROSS)gcc
OBJCOPY := $(CROSS)objcopy
SIZE    := $(CROSS)size
AR      := $(CROSS)ar

CPUFLAGS := -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard
LP_INC   := -I$(LP)/libplay/include
CFLAGS   := $(CPUFLAGS) -Os -g -Wall -Wextra -std=gnu11 $(EXTRA_CFLAGS) -ffunction-sections \
            -fdata-sections -fno-common $(LP_INC)
LP_LINK  := $(CPUFLAGS) -nostartfiles --specs=nano.specs --specs=nosys.specs \
            -Wl,--gc-sections -lm
LP_LD_PLAY  := -T$(LP)/libplay/play.ld     # flash + SRAM only
LP_LD_VIDEO := -T$(LP)/libplay/video.ld    # adds the SDRAM video window and a heap for _sbrk
LP_LD_APP   := -T$(LP)/libplay/app.ld      # adds .ramfunc windows and SDRAM .bss

# All drivers (libplay.a), in link order.
LP_SRC := libplay/src/startup.c libplay/src/hal_clock.c \
          libplay/src/hal_lmem.c libplay/src/hal_irq_priority.c \
          libplay/src/hal_sdram.c libplay/src/hal_pins.c libplay/src/hal_input.c \
          libplay/src/hal_ws2812.c libplay/src/hal_audio.c \
          libplay/src/audio_out_core.c libplay/src/hal_i2c.c libplay/src/hal_keypad.c \
          libplay/src/hal_keypad_map.c libplay/src/hal_buttons_mux.c \
          libplay/src/hal_usb.c libplay/src/hal_sd.c libplay/src/hal_display.c \
          libplay/src/hal_video.c libplay/src/hal_eve_cmd.c \
          libplay/src/midi.c libplay/src/hal_midi_uart.c libplay/src/midi_port.c \
          libplay/src/midi_sync_core.c libplay/src/hal_midi_sync.c \
          libplay/src/hal_knobs.c libplay/src/hal_knobs_map.c \
          libplay/src/hal_timer.c libplay/src/fat32.c \
          libplay/src/sd_io.c libplay/src/sample_wav.c \
          libplay/src/hal_ui.c libplay/src/encoder_core.c \
          libplay/src/hal_encoder.c libplay/src/hal_leds.c libplay/src/hal_touch.c \
          libplay/src/hal_knobs15.c
# The minimum set every image needs (boot, clocks, USB, display, SD, panel
# input), plus newlib stubs for the video.ld heap; apps add drivers to it.
LP_BASE_SRC := libplay/src/startup.c libplay/src/hal_clock.c \
               libplay/src/hal_lmem.c libplay/src/hal_irq_priority.c \
               libplay/src/hal_sdram.c libplay/src/hal_pins.c libplay/src/hal_input.c \
               libplay/src/hal_ws2812.c \
               libplay/src/hal_i2c.c libplay/src/hal_keypad.c libplay/src/hal_keypad_map.c \
               libplay/src/hal_buttons_mux.c libplay/src/hal_usb.c \
               libplay/src/hal_sd.c libplay/src/hal_display.c \
               libplay/src/hal_video.c libplay/src/hal_eve_cmd.c libplay/src/newlib_stubs.c \
               libplay/src/hal_knobs.c libplay/src/hal_knobs15.c \
               libplay/src/hal_knobs_map.c libplay/src/encoder_core.c

lpobj = $(patsubst %.c,$(LPB)/%.o,$(1))
LP_OBJ        := $(call lpobj,$(LP_SRC))
LP_BASE_OBJ   := $(call lpobj,$(LP_BASE_SRC))
# USB-MIDI composite variants of hal_usb.c / midi_port.c.
LP_USBMIDI_OBJ := $(LPB)/usbmidi/hal_usb.o $(LPB)/usbmidi/midi_port.o
LP_MIDI_OBJ    := $(filter-out $(LPB)/libplay/src/hal_usb.o $(LPB)/libplay/src/midi_port.o,$(LP_OBJ)) \
                  $(LP_USBMIDI_OBJ)
LP_UI_OBJ := $(LPB)/libplay/src/hal_display_font.o $(LPB)/libplay/src/ui_fonts.o \
              $(LPB)/libplay/src/hal_ui_font.o

$(LPB)/%.o: $(LP)/%.c $(wildcard $(LP)/libplay/include/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(LPB)/usbmidi/%.o: $(LP)/libplay/src/%.c $(wildcard $(LP)/libplay/include/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DHAL_USB_MIDI=1 -c $< -o $@

# Custom UI fonts (TTF -> EVE L4 block, kanji -> L8 atlas), linked as data.
# objcopy runs inside $(LP) so the generated symbol names never depend on
# where the SDK lives.
define LP_FONT_RULE
$(LPB)/fonts/$(1).o: $(LP)/assets/fonts/$(1).$(2)
	@mkdir -p $$(dir $$@)
	cd $(LP) && $(OBJCOPY) -I binary -O elf32-littlearm -B arm \
	    --rename-section .data=.rodata.fonts,alloc,load,readonly,data,contents \
	    --redefine-sym _binary_assets_fonts_$(1)_$(2)_start=font_$(1)_start \
	    --redefine-sym _binary_assets_fonts_$(1)_$(2)_end=font_$(1)_end \
	    --redefine-sym _binary_assets_fonts_$(1)_$(2)_size=font_$(1)_size \
	    assets/fonts/$(1).$(2) $$(abspath $$@)
endef
$(eval $(call LP_FONT_RULE,archivo28,eve))
$(eval $(call LP_FONT_RULE,archivo18,eve))
$(eval $(call LP_FONT_RULE,space16,eve))
$(eval $(call LP_FONT_RULE,space12,eve))
$(eval $(call LP_FONT_RULE,space10,eve))
$(eval $(call LP_FONT_RULE,kanji128,l8))
LP_FONT_OBJ := $(LPB)/fonts/archivo28.o $(LPB)/fonts/archivo18.o \
               $(LPB)/fonts/space16.o $(LPB)/fonts/space12.o \
               $(LPB)/fonts/space10.o $(LPB)/fonts/kanji128.o

# $(call LP_IMAGE,build/app.bin,name) -> build/<name>_p0_0xb1000.ppf
LP_IMAGE = $(PYTHON) $(LP)/tools/make_app_image.py $(1) $(2)
