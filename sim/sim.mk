# SPDX-License-Identifier: MIT
# play-sim build rules.  Include after libplay/app.mk (uses $(LP), $(PYTHON)).
#
#   $(SIM_B)/<app>   one host binary per app: the app sources (main() renamed
#                    play_main), the real libplay sources and this engine.
#
# The engine lives in $(LP)/sim; an app supplies only its sources (and, if it
# wants golden tests, its own sim/tests + sim/golden).  Include with:
#   include $(LP)/sim/sim.mk
#   $(eval $(call SIM_APP,myapp,apps/myapp/main.c))
#
# Host: x86-64 Linux only (sim_irq.h uses x86-64 assembler, the font objects
# are elf64-x86-64).  Needs gcc, objcopy, and the libX11 and ALSA (libasound)
# development headers.

SIM_CC      ?= gcc
SIM_OBJCOPY ?= objcopy
SIM_B       := build/sim
SIM_CFLAGS  := -std=gnu11 -O1 -g -Wall -Wextra -pthread \
               -include $(LP)/sim/sim_irq.h -fno-toplevel-reorder \
               -I$(LP)/libplay/include -I$(LP)/sim
SIM_LIBS    := -lX11 -lasound -lpthread -lm

# EVE backend.  The default is the in-tree rasteriser.  bt8xxemu links the
# proprietary Bridgetek BT8xx emulator from EVE_EMU_ROOT (a directory with
# usr/include/bt8xxemu.h and usr/lib/x86_64-linux-gnu/libbt8xxemu.so); its
# headers and binaries are never copied into this repository.
SIM_EVE ?= raster
ifeq ($(SIM_EVE),bt8xxemu)
ifeq ($(strip $(EVE_EMU_ROOT)),)
$(error SIM_EVE=bt8xxemu needs EVE_EMU_ROOT=<dir> (the Bridgetek emulator install with usr/include/bt8xxemu.h and usr/lib/x86_64-linux-gnu/libbt8xxemu.so))
endif
EVE_EMU_LIB  := $(EVE_EMU_ROOT)/usr/lib/x86_64-linux-gnu
SIM_CFLAGS   += -DSIM_EVE_BT8XX -I$(EVE_EMU_ROOT)/usr/include
SIM_LIBS     += -L$(EVE_EMU_LIB) -lbt8xxemu -Wl,-rpath,$(EVE_EMU_LIB)
SIM_EVE_SRC  := sim/sim_eve_bt8xx.c
else ifeq ($(SIM_EVE),raster)
SIM_EVE_SRC  := sim/sim_eve.c
else
$(error SIM_EVE must be raster or bt8xxemu)
endif

# Real libplay sources, compiled for the host unchanged.
SIM_SDK_SRC := libplay/src/hal_ui.c libplay/src/hal_ui_font.c libplay/src/ui_fonts.c \
               libplay/src/hal_keypad.c libplay/src/hal_keypad_map.c \
               libplay/src/hal_knobs15.c libplay/src/hal_knobs_map.c libplay/src/encoder_core.c libplay/src/hal_leds.c \
               libplay/src/midi.c libplay/src/midi_port.c libplay/src/fat32.c \
               libplay/src/hal_touch.c \
               libplay/src/sd_io.c libplay/src/sample_wav.c \
               libplay/src/midi_sync_core.c libplay/src/hal_midi_sync.c
SIM_OWN_SRC := $(SIM_EVE_SRC) sim/sim_font.c sim/sim_hal.c sim/sim_midi.c \
               sim/sim_png.c sim/sim_panel.c sim/sim_main.c sim/sim_audio.c \
               sim/sim_display.c

# Backend-specific objects: switching SIM_EVE must not reuse a sim_display.o
# compiled without (or with) SIM_EVE_BT8XX.
SIM_O        := $(SIM_B)/obj/$(SIM_EVE)
SIM_SDK_OBJ  := $(patsubst %.c,$(SIM_O)/sdk/%.o,$(SIM_SDK_SRC))
SIM_OWN_OBJ  := $(patsubst sim/%.c,$(SIM_O)/sim/%.o,$(SIM_OWN_SRC))
SIM_FONT_OBJ := $(patsubst %,$(SIM_O)/fonts/%.o,archivo28 archivo18 space16 space12 space10 kanji128)
SIM_BASE_OBJ := $(SIM_SDK_OBJ) $(SIM_OWN_OBJ) $(SIM_FONT_OBJ)

$(SIM_O)/sdk/%.o: $(LP)/%.c $(LP)/sim/sim_irq.h
	@mkdir -p $(dir $@)
	$(SIM_CC) $(SIM_CFLAGS) -DHAL_USB_MIDI=1 -c $< -o $@

$(SIM_O)/sim/%.o: $(LP)/sim/%.c $(LP)/sim/sim.h $(LP)/sim/sim_irq.h
	@mkdir -p $(dir $@)
	$(SIM_CC) $(SIM_CFLAGS) -c $< -o $@

# App sources: unchanged, with main() renamed so the runner owns main().
$(SIM_O)/app/%.o: %.c $(LP)/sim/sim_irq.h
	@mkdir -p $(dir $@)
	$(SIM_CC) $(SIM_CFLAGS) $(SIM_APP_CFLAGS) -Dmain=play_main -c $< -o $@

# The same .eve/.l8 font blocks the board links, as host objects.
define SIM_FONT_RULE
$(SIM_O)/fonts/$(1).o: $(LP)/assets/fonts/$(1).$(2)
	@mkdir -p $$(dir $$@)
	cd $(LP) && $(SIM_OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	    --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	    --redefine-sym _binary_assets_fonts_$(1)_$(2)_start=font_$(1)_start \
	    --redefine-sym _binary_assets_fonts_$(1)_$(2)_end=font_$(1)_end \
	    --redefine-sym _binary_assets_fonts_$(1)_$(2)_size=font_$(1)_size \
	    assets/fonts/$(1).$(2) $$(abspath $$@)
endef
$(eval $(call SIM_FONT_RULE,archivo28,eve))
$(eval $(call SIM_FONT_RULE,archivo18,eve))
$(eval $(call SIM_FONT_RULE,space16,eve))
$(eval $(call SIM_FONT_RULE,space12,eve))
$(eval $(call SIM_FONT_RULE,space10,eve))
$(eval $(call SIM_FONT_RULE,kanji128,l8))

# The app binaries share build/sim/<app>; relink when SIM_EVE changes so a
# raster build cannot silently reuse the emulator binary (or the reverse).
$(SIM_B)/eve.stamp: SIM_FORCE
	@mkdir -p $(dir $@)
	@if [ "$$(cat $@ 2>/dev/null)" != "$(SIM_EVE)" ]; then \
	    echo "$(SIM_EVE)" > $@; fi

SIM_FORCE:
.PHONY: SIM_FORCE

# $(call SIM_APP,name,app sources)
define SIM_APP
$(SIM_B)/$(1): $(patsubst %.c,$(SIM_O)/app/%.o,$(2)) $(SIM_BASE_OBJ) $(SIM_B)/eve.stamp
	$(SIM_CC) -pthread $$(filter-out $(SIM_B)/eve.stamp,$$^) $(SIM_LIBS) -o $$@
endef

# A fresh FAT32 card image (mkfs.fat) for the SD shim.
$(SIM_B)/sd.img:
	@mkdir -p $(dir $@)
	$(PYTHON) $(LP)/tests/fat32/mkimage.py $@
