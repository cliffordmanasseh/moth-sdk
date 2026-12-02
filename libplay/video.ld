/* SPDX-License-Identifier: MIT */
/* libplay link script, SDRAM/video layout (LP_LD_VIDEO).
 *
 * The SDRAM map is:
 *   0x70000000  6 MiB   not used by this script (free for the app)
 *   0x70600000  4 MiB   video framebuffers (.sdram_video)
 *   0x70A00000  6 MiB   newlib heap (_sbrk, newlib_stubs.c)
 *   0x71000000  16 MiB  upper SDRAM bank (not used by this script)
 *
 * HAL objects, the stack and the vector table stay in SRAM/flash.
 */
MEMORY
{
    FLASH      (rx)  : ORIGIN = 0x00000000, LENGTH = 2M
    SRAM       (rwx) : ORIGIN = 0x20000000, LENGTH = 192K
    SDRAM_VID  (rwx) : ORIGIN = 0x70600000, LENGTH = 4M
}

_stack_top = ORIGIN(SRAM) + LENGTH(SRAM);

/* Bounded newlib heap between video window and upper SDRAM bank at 0x71000000. */
_heap_start = 0x70A00000;
_heap_end   = 0x71000000;
PROVIDE(end = _heap_end);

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

    _sidata = LOADADDR(.data);
    .data : ALIGN(4) {
        _sdata = .;
        *(.data*)
        . = ALIGN(4);
        /* Keep .data non-empty so AT > FLASH is honoured (see play.ld). */
        LONG(0);
        _edata = .;
    } > SRAM AT > FLASH

    /* Fixed 4 MiB video window. */
    .sdram_video (NOLOAD) : ALIGN(4) {
        *(.sdram_video)
    } > SDRAM_VID

    .bss (NOLOAD) : ALIGN(4) {
        _sbss = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
        _ebss = .;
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
