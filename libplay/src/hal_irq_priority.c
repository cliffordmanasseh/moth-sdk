/* SPDX-License-Identifier: MIT */
/* libplay: hal_irq_priority
 * Rules: one table for the IRQs this SDK owns; low nibble reserved
 * Public API: hal_irq_priority_table/set/get/init
 */
/* libplay: hal_irq_priority -- one table for the IRQ priorities we own.
 *
 * Default priorities start at 0x80 (audio DMA IRQ at 0xD0; SHPR3 = 0x20200000
 * for SysTick 0x20, PendSV 0x20).  Both default and active priorities are kept
 * in the table for diagnostics.
 */
#include "play_hal.h"
#include "mk66_regs.h"

#define NVIC_IP_BYTES ((volatile uint8_t *)0xE000E400u)
#define NVIC_IRQ_COUNT 101u

static const hal_irq_prio_entry_t table[HAL_IRQ_PRIO_COUNT] = {
    { "systick",  -1, 0x20, 0x20 },
    { "pendsv",   -2, 0x20, 0x20 },
    { "dma_audio", 1, 0xD0, 0xD0 },
    { "uart4",    66, 0x80, 0x40 },
    { "usb",      53, 0x80, 0x70 },
    { "porte",    63, 0x80, 0x80 },
    { "pit",      48, 0x80, 0x40 },
    { "ws2812",    2, 0x80, 0x40 },
};

const hal_irq_prio_entry_t *hal_irq_priority_table(void)
{
    return table;
}

int hal_irq_priority_count(void)
{
    return (int)HAL_IRQ_PRIO_COUNT;
}

int hal_irq_priority_set(hal_irq_prio_id id, uint8_t priority)
{
    if ((uint32_t)id >= HAL_IRQ_PRIO_COUNT)
        return -1;
    if (priority & 0x0Fu)              /* K66 implements four priority bits */
        return -1;

    if (id == HAL_IRQ_PRIO_SYSTICK) {
        uint32_t v = SystemControl->SCB_SHPR3;
        v = (v & ~0xFF000000u) | ((uint32_t)priority << 24);
        SystemControl->SCB_SHPR3 = v;
    } else if (id == HAL_IRQ_PRIO_PENDSV) {
        uint32_t v = SystemControl->SCB_SHPR3;
        v = (v & ~0x00FF0000u) | ((uint32_t)priority << 16);
        SystemControl->SCB_SHPR3 = v;
    } else {
        int16_t irq = table[id].irq;
        if (irq < 0 || irq >= (int16_t)NVIC_IRQ_COUNT)
            return -1;
        NVIC_IP_BYTES[irq] = priority;
    }
    return 0;
}

int hal_irq_priority_get(hal_irq_prio_id id, uint8_t *priority)
{
    if ((uint32_t)id >= HAL_IRQ_PRIO_COUNT || priority == 0)
        return -1;

    if (id == HAL_IRQ_PRIO_SYSTICK) {
        *priority = (uint8_t)(SystemControl->SCB_SHPR3 >> 24);
    } else if (id == HAL_IRQ_PRIO_PENDSV) {
        *priority = (uint8_t)(SystemControl->SCB_SHPR3 >> 16);
    } else {
        int16_t irq = table[id].irq;
        if (irq < 0 || irq >= (int16_t)NVIC_IRQ_COUNT)
            return -1;
        *priority = NVIC_IP_BYTES[irq];
    }
    return 0;
}

void hal_irq_priority_init(void)
{
    /* Default reset priority: every NVICIP byte starts at 0x80. */
    for (uint32_t i = 0; i < NVIC_IRQ_COUNT; i++)
        NVIC_IP_BYTES[i] = 0x80;

    /* SHPR3: SysTick 0x20, PendSV 0x20. */
    SystemControl->SCB_SHPR3 = 0x20200000u;

    /* Our named overrides (the same values the drivers set). */
    for (uint32_t i = 0; i < HAL_IRQ_PRIO_COUNT; i++) {
        if (table[i].irq >= 0)
            NVIC_IP_BYTES[table[i].irq] = table[i].current;
    }
}
