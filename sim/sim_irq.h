/* SPDX-License-Identifier: MIT */
/* sim_irq.h -- force-included (-include) into every source play-sim builds.
 *
 * Apps mask interrupts with the Cortex-M instructions `cpsid i` / `cpsie i`
 * in inline asm.  These assembler macros turn them into play-sim's PRIMASK
 * model, so the app source stays unchanged:
 *
 *   cpsid i:  sim_primask = 1; then wait until no "ISR" (the PIT callback on
 *             the timer thread) is running.
 *   cpsie i:  sim_primask = 0.
 *
 * The timer thread sets sim_in_isr before it checks sim_primask (Dekker
 * handshake with mfence on both sides), so a callback never runs inside a
 * masked section.  Like PRIMASK, it does not nest.  Only flags are touched,
 * no registers, so the asm's "memory" clobber is enough.
 */
#pragma once
#if !defined(__x86_64__) || !defined(__linux__)
#error "play-sim builds on x86-64 Linux only (sim_irq.h emits x86-64 assembler)"
#endif
__asm__(
    ".ifndef SIM_IRQ_MACROS\n"
    ".set SIM_IRQ_MACROS, 1\n"
    ".macro cpsid flag\n"
    "    movl $1, sim_primask(%rip)\n"
    "    mfence\n"
    "1:  cmpl $0, sim_in_isr(%rip)\n"
    "    jne 1b\n"
    ".endm\n"
    ".macro cpsie flag\n"
    "    mfence\n"
    "    movl $0, sim_primask(%rip)\n"
    ".endm\n"
    ".endif\n");
