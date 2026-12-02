/* SPDX-License-Identifier: MIT */
/* libplay link script, SRAM-only layout (LP_LD_PLAY): 2 MiB internal flash
 * at 0x0, 192 KiB SRAM_U at 0x20000000 (stack top at 0x20030000). */
MEMORY
{
    FLASH  (rx)  : ORIGIN = 0x00000000, LENGTH = 2M
    SRAM   (rwx) : ORIGIN = 0x20000000, LENGTH = 192K
}

_stack_top = ORIGIN(SRAM) + LENGTH(SRAM);

ENTRY(ResetHandler)

SECTIONS
{
    .vector_table 0x00000000 : { KEEP(*(.vector_table)) } > FLASH
    /* The bootloader enters the application at 0x1D0, not at the vector
     * table's reset value.  Keep the reset stub at 0x1D0. */
    .entry 0x000001D0 : { KEEP(*(.entry)) } > FLASH
    .flash_config 0x00000400 : { KEEP(*(.flash_config)) } > FLASH
    /* Image identity word, patched by tools/make_app_image.py. */
    .app_id 0x00000410 : { KEEP(*(.app_id)) } > FLASH
    .text : {
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
    } > FLASH

    .data : ALIGN(4) {
        _sdata = .;
        *(.data*)
        . = ALIGN(4);
        /* GNU ld gives an empty .data its VMA as LMA, which makes objcopy
         * emit a 512 MiB binary starting at 0x20000000.  One sentinel word
         * keeps the section non-empty so AT > FLASH is honoured. */
        LONG(0);
        _edata = .;
    } > SRAM AT > FLASH
    _sidata = LOADADDR(.data);

    .bss : ALIGN(4) {
        _sbss = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
        _ebss = .;
        end = .;
        _end = .;
    } > SRAM

    /* Hard safety: the FTFE flash configuration field must stay at
     * 0x400..0x40F.  If code ever grows over it, fail the link instead of
     * silently changing FSEC/FOPT (mass-erase/secure lock). */
    ASSERT(ADDR(.entry) == 0x000001D0, "entry must be at 0x1D0")
    ASSERT(ADDR(.flash_config) == 0x00000400, "FCFG must be at 0x400")
    ASSERT(SIZEOF(.flash_config) == 16, "FCFG must be 16 bytes")
    ASSERT(ADDR(.app_id) == 0x00000410, "app id must be at 0x410")
    ASSERT(SIZEOF(.app_id) == 4, "app id must be one word")
    ASSERT(ADDR(.text) >= 0x00000414, "text overlaps the app id at 0x410")

    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.attributes*) }
}
