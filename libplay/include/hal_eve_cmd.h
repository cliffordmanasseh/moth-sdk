/* SPDX-License-Identifier: MIT */
/* hal_eve_cmd.h -- the single writer for the EVE command processor.
 *
 * RAM_CMD is a 4 KiB ring behind REG_CMD_WRITE.  Only this module may write
 * it.  The writer streams the list, publishes REG_CMD_WRITE at least every
 * 1 KiB, and never writes within 4 bytes of REG_CMD_READ.  A frame end is
 * non-blocking: the next begin does the bounded drain poll and returns busy
 * instead of sleeping.
 */
#pragma once
#include <stdint.h>

typedef struct {
    uint32_t faults;        /* REG_CMD_READ == 0xFFF recoveries            */
    uint32_t busy;          /* begin/space polls that timed out            */
    uint32_t publishes;     /* REG_CMD_WRITE writes                        */
    uint32_t wraps;         /* RAM_CMD 4 KiB wraps                         */
    uint32_t last_bytes;    /* bytes in the last list                      */
    uint32_t last_write_us; /* begin -> end (write/publish only)           */
    uint32_t max_write_us;
    uint32_t last_read;     /* REG_CMD_READ sampled at end                 */
    uint32_t last_write;    /* REG_CMD_WRITE published at end              */
    uint32_t last_dl;       /* REG_CMD_DL sampled at end                   */
    uint32_t max_dl;        /* largest REG_CMD_DL seen                     */
    uint32_t cmdb_space;    /* last REG_CMDB_SPACE read                    */
    uint32_t cmdb_ok;       /* 1 = CMDB_SPACE looked plausible             */
    uint32_t active;
    uint32_t error;
    uint32_t off;
    uint32_t published;
} hal_eve_cmd_status_t;

/* 0 = ready, -1 = the previous list is still being consumed.  A coprocessor
 * fault (REG_CMD_READ == 0xFFF) is recovered here and counted. */
int eve_cmd_begin(void);

/* Append one 32-bit command word.  Publishes incrementally and applies flow
 * control; drops the word if the ring cannot make space in time. */
void eve_cmd_word(uint32_t word);

/* Append a NUL-terminated command string, padded to a 32-bit boundary. */
void eve_cmd_str(const char *s);

/* Publish the final REG_CMD_WRITE and return immediately.  0 = published,
 * -1 = the list was already marked bad (partial list / busy). */
int eve_cmd_end(void);

/* Drop all cached writer state after the EVE has been reset/re-initialised. */
void eve_cmd_reset(void);

/* Full CPURESET/pointer-clear reset of the coprocessor, e.g. so a pending
 * CMD_SWAP from an earlier page cannot block the next list.  Not counted as
 * a stream fault. */
void eve_cmd_engine_reset(void);

/* Bounded wait for the coprocessor to consume up to the last published
 * REG_CMD_WRITE.  0 = idle, -1 = timeout or REG_CMD_READ fault. */
int eve_cmd_wait_idle(uint32_t timeout_us);

void hal_eve_cmd_get_status(hal_eve_cmd_status_t *out);
void hal_eve_cmd_clear_status(void);

/* CMDB path: REG_CMDB_SPACE/REG_CMDB_WRITE (FT81x).  The chip owns the ring
 * wrap and REG_CMD_WRITE; the host only respects the free-space readback. */
int  eve_cmd_idle(void);      /* 1 = READ==WRITE, 0 = running, -1 = fault */
int  eve_cmd_cmdb_available(void);
int  eve_cmdb_begin(void);
void eve_cmdb_word(uint32_t word);
void eve_cmdb_write_burst(const uint32_t *words, uint32_t n);
void eve_cmdb_str(const char *s);
int  eve_cmdb_end(void);
int  eve_cmdb_wait_idle(uint32_t timeout_us);

extern volatile uint32_t hal_eve_cmd_faults;
extern volatile uint32_t hal_eve_cmd_dl_max;
