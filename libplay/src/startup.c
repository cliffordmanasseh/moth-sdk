/* SPDX-License-Identifier: MIT */
/* libplay: startup -- vector table, flash configuration field and C runtime entry.
 * Rules: the vector table, .data/.bss and the 0x1D0 entry contract
 * Public API: ResetHandler(), FaultHandler(), hal_set_exception_handler()
 *
 *
 * The Kinetis boot ROM takes the initial SP and the reset vector from
 * address 0x0; the 16 bytes at 0x400 are the FTFE flash configuration field.
 */
#include <stdint.h>
#include <string.h>
#include "play_hal.h"
#include "mk66_regs.h"

extern uint32_t _sidata[], _sdata[], _edata[], _sbss[], _ebss[], _stack_top[];
/* Defined only by linker scripts that have these sections; weak otherwise. */
extern uint32_t _sramfunc[] __attribute__((weak));
extern uint32_t _eramfunc[] __attribute__((weak));
extern uint32_t _sramfunc_load[] __attribute__((weak));
extern uint32_t _sramfunc_hi[] __attribute__((weak));
extern uint32_t _eramfunc_hi[] __attribute__((weak));
extern uint32_t _sramfunc_hi_load[] __attribute__((weak));
extern uint32_t _ssdram_bss[] __attribute__((weak));
extern uint32_t _esdram_bss[] __attribute__((weak));
extern uint32_t _ssdram_bss_hi[] __attribute__((weak));
extern uint32_t _esdram_bss_hi[] __attribute__((weak));

/* Copy/verify results, readable by the app after boot; 0 = clean. */
volatile uint32_t hal_ramfunc_errors;
volatile uint32_t hal_ramfunc_hi_errors;

/* Image identity word at 0x410 (.app_id in every libplay linker script).
 * tools/make_app_image.py patches it with the CRC32 of the padded image
 * (computed with this word zeroed); hal_usb_init() publishes it as
 * hal_build_id. */
__attribute__((section(".app_id"), used))
const volatile uint32_t hal_app_id = 0;

void hal_init(void);
void hal_systick_handler(void);
void hal_dma0_handler(void);
/* Weak default for apps that do not link hal_audio.c (IRQ0/IRQ1). */
__attribute__((weak)) void hal_dma0_handler(void) { for (;;) { } }
void hal_porte_handler(void);
int  main(void);

#define BOOT_RECORD ((volatile uint32_t *)0x1FFF7FF0u)
#define BOOT_STAGE_MAGIC 0xB0070000u
#define BOOT_FAULT_MAGIC 0xDEAD0000u

/* Copy one executable window from its flash load image and compare it back.
 * A plain word loop (not memcpy) keeps the copy independent of libc and of
 * any code that may itself live in the destination. */
static uint32_t copy_exec_window(uint32_t *dst, const uint32_t *src,
                                 uint32_t *end)
{
    uint32_t n = (uint32_t)(end - dst);
    for (uint32_t i = 0; i < n; i++)
        dst[i] = src[i];
    uint32_t bad = 0;
    for (uint32_t i = 0; i < n; i++)
        if (dst[i] != src[i]) bad++;
    return bad;
}

/* Run after .bss is cleared and before hal_init().  Both windows are in
 * SRAM_L, which needs no clock or controller setup. */
static void ramfunc_copy_all(void)
{
    if ((uintptr_t)_sramfunc != 0 &&
        (uintptr_t)_eramfunc > (uintptr_t)_sramfunc)
        hal_ramfunc_errors = copy_exec_window(_sramfunc, _sramfunc_load,
                                              _eramfunc);
    if ((uintptr_t)_sramfunc_hi != 0 &&
        (uintptr_t)_eramfunc_hi > (uintptr_t)_sramfunc_hi)
        hal_ramfunc_hi_errors = copy_exec_window(_sramfunc_hi,
                                                 _sramfunc_hi_load,
                                                 _eramfunc_hi);
}

void hal_boot_stage(uint32_t stage)
{
    BOOT_RECORD[0] = BOOT_STAGE_MAGIC | (stage & 0xFFu);
}

void hal_boot_heartbeat(void)
{
    BOOT_RECORD[6]++;
}

static void hal_boot_fault_frame(uint32_t pc, uint32_t lr, uint32_t psr)
{
    uint32_t stage = (BOOT_RECORD[0] & 0xFFu);
    BOOT_RECORD[0] = BOOT_FAULT_MAGIC | stage;
    BOOT_RECORD[1] = SystemControl->SCB_CFSR;
    BOOT_RECORD[2] = SystemControl->SCB_HFSR;
    BOOT_RECORD[3] = pc;
    BOOT_RECORD[4] = lr;
    BOOT_RECORD[5] = psr;
    for (;;) { }
}

void hal_boot_fault(void)
{
    hal_boot_fault_frame((uint32_t)__builtin_return_address(0), 0, 0);
}

/* Cortex-M exception frame: R0-R3,R12,LR,PC,xPSR.  EXC_RETURN bit2 selects
 * MSP(0) or PSP(1).  Keep this naked so the frame pointer is untouched. */
void FaultHandlerC(uint32_t *frame);
__attribute__((naked, noreturn)) void FaultHandler(void)
{
    __asm volatile(
        "tst lr, #4\n"
        "ite eq\n"
        "mrseq r0, msp\n"
        "mrsne r0, psp\n"
        "b FaultHandlerC\n"
    );
}

void FaultHandlerC(uint32_t *frame)
{
    hal_boot_fault_frame(frame[6], frame[5], frame[7]);
}

extern const uint32_t vector_table[116];
void ResetHandlerC(uint32_t handoff_msp);

/* The Cortex-M reset SP is loaded from vector[0] before this entry; read it
 * before any prologue can move it, so the record holds the handoff MSP.
 * The Play bootloader can hand off with MSP still in SRAM_L; set our own
 * stack before the C prologue and before the 0x1FFF0600 vector-table copy. */
__attribute__((section(".entry"), naked, noreturn)) void ResetHandler(void)
{
    /* Disable the watchdog in the first instructions before any C prologue,
     * stack use or memcpy/memset. */
    __asm volatile (
        "cpsid i\n"
        "ldr r0, =0x40052000\n"      /* WDOG */
        "movw r1, #0xC520\n"
        "strh r1, [r0, #0x0E]\n"     /* WDOG_UNLOCK */
        "movw r1, #0xD928\n"
        "strh r1, [r0, #0x0E]\n"
        "movs r1, #0x10\n"
        "strh r1, [r0, #0x00]\n"     /* STCTRLH: WDOGEN off */
        "mrs r0, msp\n"              /* handoff MSP -> ResetHandlerC */
        "movw r1, #:lower16:_stack_top\n"
        "movt r1, #:upper16:_stack_top\n"
        "msr msp, r1\n"              /* our stack before the C prologue */
        "b ResetHandlerC\n");
}

void ResetHandlerC(uint32_t handoff_msp)
{
    BOOT_RECORD[19] = handoff_msp;       /* handoff MSP, before any push */
    /* The naked entry already set MSP to _stack_top before this C prologue;
     * do not write MSP here after the prologue has pushed a frame. */
    /* The bootloader jumps here without an MCU reset, so VTOR and the
     * interrupt state are whatever it left behind.  Point the vector table
     * at our image and mask interrupts before touching anything else;
     * otherwise the first SysTick/USB/DMA exception vectors into the
     * bootloader and the app dies before it can draw. */
    __asm volatile ("cpsid i" ::: "memory");
    SystemControl->SCB_VTOR = 0;
    __asm volatile ("dsb 0xF" ::: "memory");
    __asm volatile ("isb 0xF" ::: "memory");

    /* The bootloader can leave peripheral interrupts enabled and pending.
     * Clear all NVIC enables and pending flags (including PORTA..PORTE)
     * before enabling interrupts so a pending IRQ does not fire into
     * DefaultHandler before drivers are ready. */
    NVIC->NVICICER0 = 0xFFFFFFFFu;
    NVIC->NVICICER1 = 0xFFFFFFFFu;
    NVIC->NVICICER2 = 0xFFFFFFFFu;
    NVIC->NVICICER3 = 0xFFFFFFFFu;
    NVIC->NVICICPR0 = 0xFFFFFFFFu;
    NVIC->NVICICPR1 = 0xFFFFFFFFu;
    NVIC->NVICICPR2 = 0xFFFFFFFFu;
    NVIC->NVICICPR3 = 0xFFFFFFFFu;
    /* PENDSVCLR | PENDSTCLR */
    SystemControl->SCB_ICSR = 0x08000000u | 0x02000000u;
    SysTick->SYST_CSR = 0;
    SysTick->SYST_CVR = 0;
    for (int i = 0; i < 100; i++)
        ((volatile uint8_t *)0xE000E400u)[i] = 0x80;   /* default priorities */

    /* Relocate the vector table to SRAM (VTOR=0x1FFF0600) so drivers can
     * install handlers dynamically at runtime. */
    memcpy((void *)0x1FFF0600u, vector_table, sizeof vector_table);
    SystemControl->SCB_VTOR = 0x1FFF0600u;
    __asm volatile ("dsb 0xF" ::: "memory");
    __asm volatile ("isb 0xF" ::: "memory");

    hal_boot_stage(1);       /* reset handler entered, NVIC/VTOR prepared */

    memcpy(_sdata, _sidata, (uint8_t *)_edata - (uint8_t *)_sdata);
    memset(_sbss, 0, (uint8_t *)_ebss - (uint8_t *)_sbss);
    ramfunc_copy_all();

    hal_init();

    /* SDRAM-backed .bss must be cleared *after* hal_init() has run
     * hal_sdram_init(); before that the writes have nowhere to go. */
    if ((uintptr_t)_ssdram_bss != 0 &&
        (uintptr_t)_esdram_bss > (uintptr_t)_ssdram_bss)
        memset(_ssdram_bss, 0,
               (uint8_t *)_esdram_bss - (uint8_t *)_ssdram_bss);
    if ((uintptr_t)_ssdram_bss_hi != 0 &&
        (uintptr_t)_esdram_bss_hi > (uintptr_t)_ssdram_bss_hi)
        memset(_ssdram_bss_hi, 0,
               (uint8_t *)_esdram_bss_hi - (uint8_t *)_ssdram_bss_hi);

    main();
    for (;;) { }
}

extern void hal_usb_handler(void);

static void DefaultHandler(void) { for (;;) { } }

/* Live vector table in SRAM (VTOR=0x1FFF0600, copied in ResetHandlerC).
 * Only the 16 system entries are addressable here; IRQs are not part of this
 * API.  Reset (index 1) is deliberately not writable. */
#define RAM_VECTOR ((volatile uint32_t *)0x1FFF0600u)

/* 2..15 except the reserved slots 7..10 and 13.  Index 1 (Reset) is never
 * writable; the reserved entries have no Cortex-M exception behind them. */
static int exception_index_ok(unsigned n)
{
    if (n < 2u || n > 15u) return 0;
    if (n >= 7u && n <= 10u) return 0;
    if (n == 13u) return 0;
    return 1;
}

int hal_set_exception_handler(hal_exception exc, void (*handler)(void))
{
    unsigned n = (unsigned)exc;

    if (!exception_index_ok(n))
        return -1;
    if (!handler)
        handler = (n >= 3u && n <= 6u) ? FaultHandler : DefaultHandler;

    RAM_VECTOR[n] = (uint32_t)handler;
    __asm volatile ("dsb 0xF" ::: "memory");
    __asm volatile ("isb 0xF" ::: "memory");
    return 0;
}

void (*hal_get_exception_handler(hal_exception exc))(void)
{
    unsigned n = (unsigned)exc;

    if (!exception_index_ok(n))
        return 0;
    return (void (*)(void))RAM_VECTOR[n];
}

__attribute__((section(".vector_table")))
const uint32_t vector_table[] = {
    (uint32_t)&_stack_top,
    (uint32_t)ResetHandler,
    (uint32_t)DefaultHandler,          /*  2  NMI                             */
    (uint32_t)FaultHandler,            /*  3  HardFault                       */
    (uint32_t)FaultHandler,            /*  4  MemManage                       */
    (uint32_t)FaultHandler,            /*  5  BusFault                        */
    (uint32_t)FaultHandler,            /*  6  UsageFault                      */
    0, 0, 0, 0,                        /*  7..10  reserved                    */
    (uint32_t)DefaultHandler,          /* 11  SVCall                          */
    0, 0,                              /* 12..13  reserved                    */
    (uint32_t)DefaultHandler,          /* 14  PendSV                          */
    (uint32_t)hal_systick_handler,     /* 15  SysTick -- the 1 ms tick        */
    /* The MK66 defines IRQs up to index 99.  A table that stops at IRQ0 is
     * fine until some peripheral the firmware never enabled raises an
     * interrupt -- then the CPU fetches a handler from past the end of the
     * table, i.e. from .text, and the resulting crash looks nothing like its
     * cause.  Every slot gets a real handler; DMA0/DMA1 run the audio ISR. */
    (uint32_t)hal_dma0_handler,        /* 16  IRQ0: DMA channel 0             */
    (uint32_t)hal_dma0_handler,        /* 17  IRQ1: DMA channel 1, the audio  */
    (uint32_t)DefaultHandler,   /* 16+2                                     */
    (uint32_t)DefaultHandler,   /* 16+3                                     */
    (uint32_t)DefaultHandler,   /* 16+4                                     */
    (uint32_t)DefaultHandler,   /* 16+5                                     */
    (uint32_t)DefaultHandler,   /* 16+6                                     */
    (uint32_t)DefaultHandler,   /* 16+7                                     */
    (uint32_t)DefaultHandler,   /* 16+8                                     */
    (uint32_t)DefaultHandler,   /* 16+9                                     */
    (uint32_t)DefaultHandler,   /* 16+10                                    */
    (uint32_t)DefaultHandler,   /* 16+11                                    */
    (uint32_t)DefaultHandler,   /* 16+12                                    */
    (uint32_t)DefaultHandler,   /* 16+13                                    */
    (uint32_t)DefaultHandler,   /* 16+14                                    */
    (uint32_t)DefaultHandler,   /* 16+15                                    */
    (uint32_t)DefaultHandler,   /* 16+16                                    */
    (uint32_t)DefaultHandler,   /* 16+17                                    */
    (uint32_t)DefaultHandler,   /* 16+18                                    */
    (uint32_t)DefaultHandler,   /* 16+19                                    */
    (uint32_t)DefaultHandler,   /* 16+20                                    */
    (uint32_t)DefaultHandler,   /* 16+21                                    */
    (uint32_t)DefaultHandler,   /* 16+22                                    */
    (uint32_t)DefaultHandler,   /* 16+23                                    */
    (uint32_t)DefaultHandler,   /* 16+24: I2C polled, no IRQ                 */
    (uint32_t)DefaultHandler,   /* 16+25                                    */
    (uint32_t)DefaultHandler,   /* 16+26                                    */
    (uint32_t)DefaultHandler,   /* 16+27                                    */
    (uint32_t)DefaultHandler,   /* 16+28                                    */
    (uint32_t)DefaultHandler,   /* 16+29                                    */
    (uint32_t)DefaultHandler,   /* 16+30                                    */
    (uint32_t)DefaultHandler,   /* 16+31                                    */
    (uint32_t)DefaultHandler,   /* 16+32                                    */
    (uint32_t)DefaultHandler,   /* 16+33                                    */
    (uint32_t)DefaultHandler,   /* 16+34                                    */
    (uint32_t)DefaultHandler,   /* 16+35                                    */
    (uint32_t)DefaultHandler,   /* 16+36                                    */
    (uint32_t)DefaultHandler,   /* 16+37                                    */
    (uint32_t)DefaultHandler,   /* 16+38                                    */
    (uint32_t)DefaultHandler,   /* 16+39                                    */
    (uint32_t)DefaultHandler,   /* 16+40                                    */
    (uint32_t)DefaultHandler,   /* 16+41                                    */
    (uint32_t)DefaultHandler,   /* 16+42                                    */
    (uint32_t)DefaultHandler,   /* 16+43                                    */
    (uint32_t)DefaultHandler,   /* 16+44                                    */
    (uint32_t)DefaultHandler,   /* 16+45                                    */
    (uint32_t)DefaultHandler,   /* 16+46                                    */
    (uint32_t)DefaultHandler,   /* 16+47                                    */
    (uint32_t)DefaultHandler,   /* 16+48                                    */
    (uint32_t)DefaultHandler,   /* 16+49                                    */
    (uint32_t)DefaultHandler,   /* 16+50                                    */
    (uint32_t)DefaultHandler,   /* 16+51                                    */
    (uint32_t)DefaultHandler,   /* 16+52                                    */
    (uint32_t)hal_usb_handler,    /* 16+53  USB0                        */
    (uint32_t)DefaultHandler,   /* 16+54                                    */
    (uint32_t)DefaultHandler,   /* 16+55                                    */
    (uint32_t)DefaultHandler,   /* 16+56                                    */
    (uint32_t)DefaultHandler,   /* 16+57                                    */
    (uint32_t)DefaultHandler,   /* 16+58                                    */
    (uint32_t)DefaultHandler,   /* 16+59                                    */
    (uint32_t)DefaultHandler,   /* 16+60                                    */
    (uint32_t)DefaultHandler,   /* 16+61                                    */
    (uint32_t)DefaultHandler,   /* 16+62                                    */
    (uint32_t)hal_porte_handler, /* 16+63: PORTE, TCA8418 PE26/PE27 INT      */
    (uint32_t)DefaultHandler,   /* 16+64                                    */
    (uint32_t)DefaultHandler,   /* 16+65                                    */
    (uint32_t)DefaultHandler,   /* 16+66: UART4, installed by hal_midi_uart_init() */
    (uint32_t)DefaultHandler,   /* 16+67                                    */
    (uint32_t)DefaultHandler,   /* 16+68                                    */
    (uint32_t)DefaultHandler,   /* 16+69                                    */
    (uint32_t)DefaultHandler,   /* 16+70                                    */
    (uint32_t)DefaultHandler,   /* 16+71                                    */
    (uint32_t)DefaultHandler,   /* 16+72                                    */
    (uint32_t)DefaultHandler,   /* 16+73                                    */
    (uint32_t)DefaultHandler,   /* 16+74                                    */
    (uint32_t)DefaultHandler,   /* 16+75                                    */
    (uint32_t)DefaultHandler,   /* 16+76                                    */
    (uint32_t)DefaultHandler,   /* 16+77                                    */
    (uint32_t)DefaultHandler,   /* 16+78                                    */
    (uint32_t)DefaultHandler,   /* 16+79                                    */
    (uint32_t)DefaultHandler,   /* 16+80                                    */
    (uint32_t)DefaultHandler,   /* 16+81                                    */
    (uint32_t)DefaultHandler,   /* 16+82                                    */
    (uint32_t)DefaultHandler,   /* 16+83                                    */
    (uint32_t)DefaultHandler,   /* 16+84                                    */
    (uint32_t)DefaultHandler,   /* 16+85                                    */
    (uint32_t)DefaultHandler,   /* 16+86                                    */
    (uint32_t)DefaultHandler,   /* 16+87                                    */
    (uint32_t)DefaultHandler,   /* 16+88                                    */
    (uint32_t)DefaultHandler,   /* 16+89                                    */
    (uint32_t)DefaultHandler,   /* 16+90                                    */
    (uint32_t)DefaultHandler,   /* 16+91                                    */
    (uint32_t)DefaultHandler,   /* 16+92                                    */
    (uint32_t)DefaultHandler,   /* 16+93                                    */
    (uint32_t)DefaultHandler,   /* 16+94                                    */
    (uint32_t)DefaultHandler,   /* 16+95                                    */
    (uint32_t)DefaultHandler,   /* 16+96                                    */
    (uint32_t)DefaultHandler,   /* 16+97                                    */
    (uint32_t)DefaultHandler,   /* 16+98                                    */
    (uint32_t)DefaultHandler,   /* 16+99                                    */
};

/* 16 system entries + one slot per IRQ index the part can raise. */
_Static_assert(sizeof(vector_table) / sizeof(uint32_t) == 16 + 100,
               "vector table must cover every IRQ index on the part");

/* FTFE flash configuration field at 0x400..0x40F (MK66F18 Reference Manual).
 * 0x40C = FSEC (0xDE: unsecured, backdoor key disabled, mass erase enabled),
 * 0x40D = FOPT (0xF9: NMI disabled, EzPort disabled, fast init). */
__attribute__((section(".flash_config"), used))
const uint8_t flash_config[16] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xDE, 0xF9, 0xFF, 0xFF,
};