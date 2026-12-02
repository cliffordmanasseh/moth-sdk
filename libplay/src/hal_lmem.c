/* SPDX-License-Identifier: MIT */
/* libplay: hal_lmem -- K66 system cache (LMEM PSCCR) for SDRAM.
 * Rules: SDRAM region 7 only; flush before eDMA reads, invalidate after writes
 * Public API: hal_lmem_cache_init(), enable/disable/flush/invalidate, state
 *
 * hal_clock_init() enables LMEM_PCCCR (program-flash cache) only.  The
 * system-cache block is the +0x1000 sibling in the K66 LMEM chapter; this
 * driver enables it for SDRAM only.
 */
#include "play_hal.h"
#include "hal_lmem.h"

volatile uint32_t hal_lmem_status;

static int psccr_wait_go(void)
{
    /* The GO bit self-clears when the command completes.  A missing block
     * reads 0, which is reported by hal_lmem_cache_init()'s ENCACHE check. */
    for (uint32_t i = 0; i < 100000u; i++) {
        if ((HAL_LMEM_PSCCR & HAL_LMEM_PSCCR_GO) == 0u)
            return 0;
    }
    return -1;
}

int hal_lmem_cache_init(void)
{
    /* Region 7 = SDRAM, write-back.  Everything else, including SRAM_U
     * (region 2) where the audio/WS2812 DMA buffers live, is non-cacheable. */
    HAL_LMEM_PSRMR = (uint32_t)HAL_LMEM_MODE_WB <<
                     HAL_LMEM_REGION_FIELD(HAL_LMEM_REGION_SDRAM);

    /* Invalidate both ways before enabling. */
    HAL_LMEM_PSCCR = HAL_LMEM_PSCCR_INVW0 | HAL_LMEM_PSCCR_INVW1 |
                     HAL_LMEM_PSCCR_GO;
    (void)psccr_wait_go();

    HAL_LMEM_PSCCR = HAL_LMEM_PSCCR_ENCACHE | HAL_LMEM_PSCCR_ENWRBUF;
    hal_lmem_status = (HAL_LMEM_PSCCR & HAL_LMEM_PSCCR_ENCACHE) ? 1u : 0u;
    return hal_lmem_status ? 0 : -1;
}

void hal_lmem_cache_enable(void)
{
    HAL_LMEM_PSCCR = (HAL_LMEM_PSCCR &
                      ~(HAL_LMEM_PSCCR_INVW0 | HAL_LMEM_PSCCR_PUSHW0 |
                        HAL_LMEM_PSCCR_INVW1 | HAL_LMEM_PSCCR_PUSHW1 |
                        HAL_LMEM_PSCCR_GO)) |
                     HAL_LMEM_PSCCR_ENCACHE | HAL_LMEM_PSCCR_ENWRBUF;
    hal_lmem_status = (HAL_LMEM_PSCCR & HAL_LMEM_PSCCR_ENCACHE) ? 1u : 0u;
}

void hal_lmem_cache_disable(void)
{
    hal_lmem_cache_flush_all();
    HAL_LMEM_PSCCR &= ~(HAL_LMEM_PSCCR_ENCACHE | HAL_LMEM_PSCCR_ENWRBUF);
    hal_lmem_status = 0;
}

void hal_lmem_cache_flush_all(void)
{
    uint32_t keep = HAL_LMEM_PSCCR &
                    (HAL_LMEM_PSCCR_ENCACHE | HAL_LMEM_PSCCR_ENWRBUF);
    HAL_LMEM_PSCCR = keep | HAL_LMEM_PSCCR_PUSHW0 | HAL_LMEM_PSCCR_PUSHW1 |
                     HAL_LMEM_PSCCR_GO;
    (void)psccr_wait_go();
}

void hal_lmem_cache_invalidate_all(void)
{
    uint32_t keep = HAL_LMEM_PSCCR &
                    (HAL_LMEM_PSCCR_ENCACHE | HAL_LMEM_PSCCR_ENWRBUF);
    HAL_LMEM_PSCCR = keep | HAL_LMEM_PSCCR_INVW0 | HAL_LMEM_PSCCR_INVW1 |
                     HAL_LMEM_PSCCR_GO;
    (void)psccr_wait_go();
}

uint32_t hal_lmem_psccr(void)
{
    return HAL_LMEM_PSCCR;
}

uint32_t hal_lmem_psrmr(void)
{
    return HAL_LMEM_PSRMR;
}

int hal_lmem_cache_active(void)
{
    return (HAL_LMEM_PSCCR & HAL_LMEM_PSCCR_ENCACHE) ? 1 : 0;
}
