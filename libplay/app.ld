/* SPDX-License-Identifier: MIT */
/* libplay link script with RAM functions and SDRAM .bss (LP_LD_APP).
 *
 * FLASH  2 MiB at 0x0, entry at 0x1D0, FCFG at 0x400.
 * SRAM   192 KiB at 0x20000000 for .data/.bss and the stack.
 * SRAM_L 64 KiB at 0x1FFF0000, split into fixed reservations and two
 *        executable windows:
 *          0x1FFF0000..0x1FFF07FF  libplay USB BDT / endpoint buffers
 *          0x1FFF0600..0x1FFF07CF  vector-table copy (inside that window)
 *          0x1FFF0800..0x1FFF7FEF  .ramfunc        (0x77F0 bytes)
 *          0x1FFF7FF0..0x1FFF803F  boot/fault record (20 words)
 *          0x1FFF8040..0x1FFFFFFF  .ramfunc_hi     (0x7FC0 bytes)
 * SDRAM  32 MiB in two 16 MiB windows at 0x70000000 and 0x71000000:
 *          0x70000000..0x705FFFFF  .sdram_bss      (6 MiB)
 *          0x70600000..0x709FFFFF  .sdram_video    (4 MiB, fixed)
 *          0x70A00000..0x71FFFFFF  .sdram_bss_hi   (22 MiB)
 *
 * .ramfunc and .ramfunc_hi are code+data: startup copies both from flash
 * before hal_init().  .sdram_bss and .sdram_bss_hi are NOLOAD and startup
 * zeroes the used part after hal_init() has brought SDRAM up.
 *
 * The .data sentinel keeps an otherwise empty .data from making objcopy emit
 * a 512 MiB binary starting at 0x20000000.
 */
MEMORY
{
    FLASH     (rx)  : ORIGIN = 0x00000000, LENGTH = 2M
    SRAM      (rwx) : ORIGIN = 0x20000000, LENGTH = 192K
    SRAM_L    (rwx) : ORIGIN = 0x1FFF0800, LENGTH = 0x77F0
    SRAM_L_HI (rwx) : ORIGIN = 0x1FFF8040, LENGTH = 0x7FC0
    SDRAM_LO  (rwx) : ORIGIN = 0x70000000, LENGTH = 0x600000
    VIDEO     (rwx) : ORIGIN = 0x70600000, LENGTH = 4M
    SDRAM_HI  (rwx) : ORIGIN = 0x70A00000, LENGTH = 0x1600000
}

_stack_top = ORIGIN(SRAM) + LENGTH(SRAM);

ENTRY(ResetHandler)

SECTIONS
{
    .vector_table 0x00000000 : { KEEP(*(.vector_table)) } > FLASH
    .entry 0x000001D0 : { KEEP(*(.entry)) } > FLASH
    .flash_config 0x00000400 : { KEEP(*(.flash_config)) } > FLASH
    /* Image identity word, patched by tools/make_app_image.py. */
    .app_id 0x00000410 : { KEEP(*(.app_id)) } > FLASH
    .text : {
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
    } > FLASH

    /* Executable code/data in SRAM_L.  The load image stays in flash; the
     * startup copy runs after .bss is cleared and before hal_init(). */
    .ramfunc : ALIGN(4) {
        _sramfunc = .;
        KEEP(*(.ramfunc))
        KEEP(*(.ramfunc.*))
        . = ALIGN(4);
        _eramfunc = .;
    } > SRAM_L AT > FLASH
    _sramfunc_load = LOADADDR(.ramfunc);

    /* Second executable window, above the 20-word boot/fault record.  It is
     * a separate output section, so an app opts in with
     * __attribute__((section(".ramfunc_hi"))). */
    .ramfunc_hi : ALIGN(4) {
        _sramfunc_hi = .;
        KEEP(*(.ramfunc_hi))
        KEEP(*(.ramfunc_hi.*))
        . = ALIGN(4);
        _eramfunc_hi = .;
    } > SRAM_L_HI AT > FLASH
    _sramfunc_hi_load = LOADADDR(.ramfunc_hi);

    _sidata = LOADADDR(.data);
    .data : ALIGN(4) {
        _sdata = .;
        *(.data*)
        . = ALIGN(4);
        LONG(0);                 /* keep .data non-empty for objcopy */
        _edata = .;
    } > SRAM AT > FLASH

    /* Fixed 4 MiB video window. */
    .sdram_video (NOLOAD) : ALIGN(4) {
        *(.sdram_video)
    } > VIDEO

    /* SDRAM state.  NOLOAD: startup must not copy these from flash; it
     * zeroes _ssdram_bss.._esdram_bss after hal_init() (SDRAM is up only
     * then).  0x70000000..0x705FFFFF is free for app state because the VIDEO
     * window is fixed at 0x70600000. */
    .sdram_bss (NOLOAD) : ALIGN(8) {
        _ssdram_bss = .;
        *(.sdram_bss)
        *(.sdram_bss.*)
        . = ALIGN(8);
        _esdram_bss = .;
    } > SDRAM_LO

    /* The rest of the 32 MiB, across the 0x71000000 bank boundary. */
    .sdram_bss_hi (NOLOAD) : ALIGN(8) {
        _ssdram_bss_hi = .;
        *(.sdram_bss_hi)
        *(.sdram_bss_hi.*)
        . = ALIGN(8);
        _esdram_bss_hi = .;
    } > SDRAM_HI

    .bss (NOLOAD) : ALIGN(4) {
        _sbss = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
        _ebss = .;
        end = .;
        _end = .;
    } > SRAM

    ASSERT(ADDR(.entry) == 0x000001D0, "entry must be at 0x1D0")
    ASSERT(ADDR(.flash_config) == 0x00000400, "FCFG must be at 0x400")
    ASSERT(SIZEOF(.flash_config) == 16, "FCFG must be 16 bytes")
    ASSERT(ADDR(.app_id) == 0x00000410, "app id must be at 0x410")
    ASSERT(SIZEOF(.app_id) == 4, "app id must be one word")
    ASSERT(ADDR(.text) >= 0x00000414, "text overlaps the app id at 0x410")
    ASSERT(_sramfunc >= 0x1FFF0800, ".ramfunc overlaps the USB BDT")
    ASSERT(_eramfunc <= 0x1FFF7FF0, ".ramfunc overflows into the boot record")
    ASSERT(_sramfunc_hi >= 0x1FFF8040, ".ramfunc_hi overlaps the boot record")
    ASSERT(_esdram_bss <= 0x70600000, ".sdram_bss overlaps .sdram_video")
    ASSERT(_esdram_bss_hi <= 0x72000000, ".sdram_bss_hi runs past SDRAM")

    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.attributes*) }
}
