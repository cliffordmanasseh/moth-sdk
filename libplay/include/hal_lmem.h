/* SPDX-License-Identifier: MIT */
/* libplay: hal_lmem -- K66 system cache (LMEM PSCCR) for SDRAM.
 *
 * The K66 has two 4 KiB caches: the program-flash cache (LMEM_PCCCR, already
 * enabled by hal_clock_init) and the system cache (LMEM_PSCCR).  The system
 * cache covers the system bus, including FlexBus SDRAM at 0x70000000.
 *
 * The system cache is NOT coherent with eDMA.  The audio and WS2812 DMA
 * buffers live in SRAM_U (region 2), which this driver leaves non-cacheable.
 * SDRAM (region 7) is write-back; a caller that shares an SDRAM buffer with
 * eDMA must call hal_lmem_cache_flush_all() before the DMA reads it and
 * hal_lmem_cache_invalidate_all() after the DMA writes it.
 *
 * Register layout: K66P144M180SF5RMV2, LMEM chapter (system cache registers
 * at 0xE0083000, +0x1000 from the program-flash cache).
 */
#pragma once

#include <stdint.h>

#define HAL_LMEM_PSCCR_ADDR   0xE0083000u
#define HAL_LMEM_PSCLCR_ADDR  0xE0083004u
#define HAL_LMEM_PSCSAR_ADDR  0xE0083008u
#define HAL_LMEM_PSCVR_ADDR   0xE008300Cu
#define HAL_LMEM_PSRMR_ADDR   0xE0083020u

#define HAL_LMEM_PSCCR   (*(volatile uint32_t *)HAL_LMEM_PSCCR_ADDR)
#define HAL_LMEM_PSCLCR  (*(volatile uint32_t *)HAL_LMEM_PSCLCR_ADDR)
#define HAL_LMEM_PSCSAR  (*(volatile uint32_t *)HAL_LMEM_PSCSAR_ADDR)
#define HAL_LMEM_PSCVR   (*(volatile uint32_t *)HAL_LMEM_PSCVR_ADDR)
#define HAL_LMEM_PSRMR   (*(volatile uint32_t *)HAL_LMEM_PSRMR_ADDR)

#define HAL_LMEM_PSCCR_ENCACHE  (1u << 0)
#define HAL_LMEM_PSCCR_ENWRBUF  (1u << 1)
#define HAL_LMEM_PSCCR_INVW0    (1u << 24)
#define HAL_LMEM_PSCCR_PUSHW0   (1u << 25)
#define HAL_LMEM_PSCCR_INVW1    (1u << 26)
#define HAL_LMEM_PSCCR_PUSHW1   (1u << 27)
#define HAL_LMEM_PSCCR_GO       (1u << 31)

/* PSRMR/PCCRMR: 16 regions of 256 MiB, two bits each. */
#define HAL_LMEM_REGION_SRAM_U  2u      /* 0x20000000..0x2FFFFFFF */
#define HAL_LMEM_REGION_SDRAM   7u      /* 0x70000000..0x7FFFFFFF */
#define HAL_LMEM_MODE_NC        0u      /* non-cacheable            */
#define HAL_LMEM_MODE_WT        2u      /* write-through            */
#define HAL_LMEM_MODE_WB        3u      /* write-back               */

#define HAL_LMEM_REGION_FIELD(region) ((uint32_t)(region) * 2u)

/* 0 = cache disabled/absent, 1 = enabled. */
extern volatile uint32_t hal_lmem_status;

/* Enable the system cache for SDRAM only.  Call after hal_sdram_init().
 * Returns 0 when the PSCCR readback shows ENCACHE, -1 otherwise. */
int  hal_lmem_cache_init(void);
void hal_lmem_cache_enable(void);
void hal_lmem_cache_disable(void);
void hal_lmem_cache_flush_all(void);
void hal_lmem_cache_invalidate_all(void);
uint32_t hal_lmem_psccr(void);
uint32_t hal_lmem_psrmr(void);
int  hal_lmem_cache_active(void);
