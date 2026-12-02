/* SPDX-License-Identifier: MIT */
/* libplay: hal_i2c
 * Rules: only this file touches I2C0/I2C2; wait IICIF, not TCF
 * Public API: hal_i2c_init(), hal_i2c_write_reg(), hal_i2c_read_reg()
 */
/* hal_i2c.c -- polled I2C master for the two TCA8418 keypads.
 *
 * Initialises I2C0 on PTD8/PTD9 and I2C2 on PTA14/PTA11, both with F=0x22
 * (400 kHz from the 90 MHz clock).  This is the only file allowed to touch
 * I2C0_/I2C2_ registers.
 *
 * Every wait has a timeout.  On timeout or arbitration loss the bus is
 * recovered with nine SCL clocks and a STOP, and the recovery is counted in
 * hal_debug_i2c[1].
 */
#include "play_hal.h"
#include "mk66_regs.h"
#include "hal_i2c.h"

typedef struct {
    volatile uint8_t A1;    /* 0x00 */
    volatile uint8_t F;     /* 0x01 */
    volatile uint8_t C1;    /* 0x02 */
    volatile uint8_t S;     /* 0x03 */
    volatile uint8_t D;     /* 0x04 */
    volatile uint8_t C2;    /* 0x05 */
    volatile uint8_t FLT;   /* 0x06 */
    volatile uint8_t RA;    /* 0x07 */
    volatile uint8_t SMB;   /* 0x08 */
    volatile uint8_t A2;    /* 0x09 */
    volatile uint8_t SLTH;  /* 0x0a */
    volatile uint8_t SLTL;  /* 0x0b */
} i2c_regs_t;

#define I2C0_REGS ((i2c_regs_t *)0x40066000u)
#define I2C2_REGS ((i2c_regs_t *)0x400e6000u)

/* C1 bits */
#define C1_IICEN 0x80u
#define C1_MST   0x20u
#define C1_TX    0x10u
#define C1_TXAK  0x08u
#define C1_RSTA  0x04u

/* S bits */
#define S_BUSY   0x20u
#define S_ARBL   0x10u
#define S_RXAK   0x01u

/* Bounded waits.  A 400 kHz byte is ~23 us; 250 us is more than ten byte
 * times, so a healthy bus never reaches it.  The DWT cycle counter is enabled
 * by hal_clock_init()/hal_timer_init(); when it is not running yet, the
 * fallback iteration count is still short enough to stay under a millisecond. */
#define I2C_WAIT_US   250u
#define I2C_WAIT_LOOPS 20000

#define DWT_CTRL   (*(volatile uint32_t *)0xE0001000u)
#define DWT_CYCCNT (*(volatile uint32_t *)0xE0001004u)

static uint32_t i2c_timeout_us = I2C_WAIT_US;

static int i2c_timed_out(uint32_t t0)
{
    if ((DWT_CTRL & 1u) == 0) return 0;
    return (uint32_t)(DWT_CYCCNT - t0) >= i2c_timeout_us * 180u;
}

void hal_i2c_set_timeout_us(uint32_t us)
{
    if (us < 50u) us = 50u;
    if (us > 5000u) us = 5000u;
    i2c_timeout_us = us;
}

uint32_t hal_i2c_get_timeout_us(void)
{
    return i2c_timeout_us;
}

volatile uint32_t hal_debug_i2c[4];

static int i2c_ready;

static void i2c_error(uint8_t bus, uint16_t step)
{
    hal_debug_i2c[0]++;
    hal_debug_i2c[2] = ((uint32_t)bus << 24) | step;
}

static void i2c_delay(void)
{
    for (volatile int i = 0; i < 200; i++) { }
}

/* Byte handshake: wait for TCF once before a transfer starts, then for every
 * byte write D and wait for IICIF (S bit 1), clearing it by writing 1.
 * TCF reads 1 while the bus is idle, so polling TCF after a D write can
 * return before the byte has even started (stale-flag bug). */
#define S_IICIF  0x02u

static int wait_iicif(i2c_regs_t *r)
{
    uint32_t t0 = DWT_CYCCNT;
    int limit = (DWT_CTRL & 1u) ? 200000 : I2C_WAIT_LOOPS;
    for (int i = 0; i < limit; i++) {
        uint8_t st = r->S;
        if (st & S_ARBL) { r->S = S_ARBL; return -3; }      /* W1C */
        if (st & S_IICIF) { r->S = S_IICIF; return 0; }     /* W1C */
        if ((i & 0x3Fu) == 0x3Fu && i2c_timed_out(t0)) return -1;
    }
    return -1;
}

static int wait_idle(i2c_regs_t *r)
{
    uint32_t t0 = DWT_CYCCNT;
    int limit = (DWT_CTRL & 1u) ? 200000 : I2C_WAIT_LOOPS;
    for (int i = 0; i < limit; i++) {
        if (!(r->S & S_BUSY)) return 0;
        if ((i & 0x3Fu) == 0x3Fu && i2c_timed_out(t0)) return -1;
    }
    return -1;
}

static void stop(i2c_regs_t *r)
{
    /* Clear MST/TX/TXAK to generate STOP, then wait for BUSY=0. */
    r->C1 &= (uint8_t)~(C1_MST | C1_TX | C1_TXAK);
    (void)wait_idle(r);
}

static int bus_recover(uint8_t bus)
{
    volatile uint32_t *pcr_scl, *pcr_sda, *psor, *pcor, *pddr, *pdir;
    uint32_t scl, sda;

    if (bus == 0) {
        pcr_scl = &PORTD->PORTD_PCR8;  scl = 1u << 8;
        pcr_sda = &PORTD->PORTD_PCR9;  sda = 1u << 9;
        psor = &GPIOD->GPIOD_PSOR; pcor = &GPIOD->GPIOD_PCOR;
        pddr = &GPIOD->GPIOD_PDDR; pdir = &GPIOD->GPIOD_PDIR;
    } else if (bus == 2) {
        pcr_scl = &PORTA->PORTA_PCR14; scl = 1u << 14;
        pcr_sda = &PORTA->PORTA_PCR11; sda = 1u << 11;
        psor = &GPIOA->GPIOA_PSOR; pcor = &GPIOA->GPIOA_PCOR;
        pddr = &GPIOA->GPIOA_PDDR; pdir = &GPIOA->GPIOA_PDIR;
    } else {
        return -1;
    }

    /* Both lines as GPIO; SCL driven, SDA released with pull-up. */
    *pcr_scl = 0x00000103u;
    *pcr_sda = 0x00000103u;
    *pddr |= scl;
    *pddr &= ~sda;
    *psor = scl;

    for (int i = 0; i < 9; i++) {     /* nine clocks */
        *psor = scl;
        i2c_delay();
        *pcor = scl;
        i2c_delay();
    }

    /* STOP: SDA low while SCL high, then release SDA. */
    *pcor = sda;
    *pddr |= sda;
    *psor = scl;
    i2c_delay();
    *psor = sda;
    *pddr &= ~sda;                    /* release SDA to the pull-up */
    i2c_delay();

    /* Bounded check that the slave let SDA go.  A stuck low line means the
     * recovery did not work; report it instead of pretending the bus is
     * usable.  The wait is at most 1000 short iterations. */
    int released = 0;
    for (int i = 0; i < 1000; i++) {
        if (*pdir & sda) { released = 1; break; }
    }

    /* Restore the I2C pin mux and input direction. */
    if (bus == 0) {
        PORTD->PORTD_PCR8 = 0x00000220u;
        PORTD->PORTD_PCR9 = 0x00000220u;
    } else {
        PORTA->PORTA_PCR14 = 0x00000520u;
        PORTA->PORTA_PCR11 = 0x00000520u;
    }
    *pddr &= ~(scl | sda);

    hal_debug_i2c[1]++;
    if (!released) {
        i2c_error(bus, 0x400u);
        return -1;
    }
    return 0;
}

static int start_write(i2c_regs_t *r, uint8_t addr7)
{
    /* Wait for bus idle, then C1 |= MST|TX, D = address.
     * No TCF wait here: TCF stays 0 after a receive (reading D clears it). */
    if (wait_idle(r) != 0) return -1;
    r->S = S_IICIF | S_ARBL;                    /* clear stale flags (W1C) */
    r->C1 |= C1_MST | C1_TX;
    r->D = (uint8_t)((addr7 << 1) | 0);
    int rc = wait_iicif(r);
    if (rc != 0) return rc;
    if (r->S & S_RXAK) return -2;               /* address NAK */
    return 0;
}

static int write_byte(i2c_regs_t *r, uint8_t b)
{
    r->D = b;
    int rc = wait_iicif(r);
    if (rc != 0) return rc;
    if (r->S & S_RXAK) return -2;
    return 0;
}

static int repeated_start_read(i2c_regs_t *r, uint8_t addr7)
{
    /* hardware: F[MULT] is cleared around RSTA (Kinetis repeated-START
     * erratum workaround), then C1 |= TX|RSTA and the read address. */
    uint8_t f = r->F;
    r->F = f & 0x3Fu;
    r->C1 |= C1_TX | C1_RSTA;
    r->F = f;
    r->D = (uint8_t)((addr7 << 1) | 1);
    int rc = wait_iicif(r);
    if (rc != 0) return rc;
    if (r->S & S_RXAK) return -2;
    return 0;
}

/* Read one (last) byte: receive mode with NAK, a dummy READ of D starts the
 * clock, wait IICIF, generate STOP, then read the data byte (reading D
 * after STOP does not start another transfer). */
static int read_last_byte(i2c_regs_t *r, uint8_t *val)
{
    r->C1 = (uint8_t)((r->C1 & ~C1_TX) | C1_TXAK);
    (void)r->D;                                  /* dummy read starts RX */
    int rc = wait_iicif(r);
    if (rc != 0) return rc;
    stop(r);
    *val = r->D;
    return 0;
}

void hal_i2c_init(void)
{
    if (i2c_ready) return;

    /* Pin ownership is pre-seeded in hal_controls.c; same-owner re-claim is
     * allowed, a different owner is not. */
    if (!pin_claim(3, 8, HAL_PIN_I2C0) || !pin_claim(3, 9, HAL_PIN_I2C0)) {
        i2c_error(0, 0x100);
        return;
    }
    if (!pin_claim(0, 14, HAL_PIN_I2C2) || !pin_claim(0, 11, HAL_PIN_I2C2)) {
        i2c_error(2, 0x101);
        return;
    }

    SIM->SIM_SCGC4 |= SIM_SIM_SCGC4_I2C0_MASK;
    SIM->SIM_SCGC1 |= SIM_SIM_SCGC1_I2C2_MASK;

    PORTD->PORTD_PCR8 = 0x00000220u;   /* I2C0 SCL, MUX2 + ODE */
    PORTD->PORTD_PCR9 = 0x00000220u;   /* I2C0 SDA */
    PORTA->PORTA_PCR14 = 0x00000520u;  /* I2C2 SCL, MUX5 + ODE */
    PORTA->PORTA_PCR11 = 0x00000520u;  /* I2C2 SDA */

    i2c_regs_t *buses[2] = { I2C0_REGS, I2C2_REGS };
    for (int n = 0; n < 2; n++) {
        i2c_regs_t *r = buses[n];
        r->A1 = 0;
        r->F = 0;
        r->C1 = 0;
        r->S = 0xFF;
        r->C2 = 0;
        r->FLT = 0x50;
        r->RA = 0;
        r->C1 &= 0x7F;
        r->FLT |= 0x50;
        r->S = 0x12;
        r->F = 0x22;
        r->FLT = 0x54;
        r->C1 = C1_IICEN;
    }

    /* hardware pulse SCL as GPIO before use: clear a slave
     * that may be holding SDA after a reset mid-transfer. */
    (void)bus_recover(0);
    (void)bus_recover(2);
    hal_debug_i2c[1] = 0;

    i2c_ready = 1;
}

static i2c_regs_t *bus_regs(uint8_t bus)
{
    if (bus == 0) return I2C0_REGS;
    if (bus == 2) return I2C2_REGS;
    return 0;
}

int hal_i2c_write_reg(uint8_t bus, uint8_t addr7, uint8_t reg, uint8_t val)
{
    if (!i2c_ready) hal_i2c_init();
    i2c_regs_t *r = bus_regs(bus);
    if (!r || !i2c_ready) return -1;

    int step = 1, rc = start_write(r, addr7);
    if (rc == 0) { step = 2; rc = write_byte(r, reg); }
    if (rc == 0) { step = 3; rc = write_byte(r, val); }
    stop(r);
    if (rc != 0) {
        /* last_err = bus<<24 | 0x200 | step<<4 | kind
         * step 1 address, 2 register, 3 value; kind F timeout, E NAK, D ARBL */
        i2c_error(bus, (uint16_t)(0x200 | (step << 4) | (rc & 0xF)));
        (void)bus_recover(bus);
        return rc;
    }
    hal_debug_i2c[3]++;
    return 0;
}

int hal_i2c_read_reg(uint8_t bus, uint8_t addr7, uint8_t reg, uint8_t *val)
{
    if (!i2c_ready) hal_i2c_init();
    i2c_regs_t *r = bus_regs(bus);
    if (!r || !i2c_ready || !val) return -1;

    int step = 1, rc = start_write(r, addr7);
    if (rc == 0) { step = 2; rc = write_byte(r, reg); }
    if (rc == 0) { step = 3; rc = repeated_start_read(r, addr7); }
    if (rc == 0) { step = 4; rc = read_last_byte(r, val); }   /* sends STOP */
    else stop(r);
    if (rc != 0) {
        /* last_err = bus<<24 | 0x300 | step<<4 | kind
         * step 1 address(W), 2 register, 3 repeated START + address(R),
         * 4 receive; kind F timeout, E NAK, D arbitration lost */
        i2c_error(bus, (uint16_t)(0x300 | (step << 4) | (rc & 0xF)));
        (void)bus_recover(bus);
        return rc;
    }
    hal_debug_i2c[3]++;
    return 0;
}

/* ------------------------------------------------------- 16-bit register --
 * The SGTL5000 codec (I2C0, 0x0A) uses 16-bit register addresses and 16-bit
 * data, unlike the 8-bit TCA8418.  hardware send reg>>8, reg,
 * val>>8, val and read the two bytes back the same way.
 */

/* Receive one non-final byte (ACK it) before the final NAK/STOP byte. */
static int read_byte_ack(i2c_regs_t *r, uint8_t *val)
{
    r->C1 = (uint8_t)(r->C1 & ~(C1_TX | C1_TXAK));   /* receive, ACK */
    (void)r->D;                                      /* dummy read starts RX */
    int rc = wait_iicif(r);
    if (rc != 0) return rc;
    *val = r->D;
    return 0;
}

int hal_i2c_write_reg16(uint8_t bus, uint8_t addr7, uint16_t reg, uint16_t val)
{
    if (!i2c_ready) hal_i2c_init();
    i2c_regs_t *r = bus_regs(bus);
    if (!r || !i2c_ready) return -1;

    int step = 1, rc = start_write(r, addr7);
    if (rc == 0) { step = 2; rc = write_byte(r, (uint8_t)(reg >> 8)); }
    if (rc == 0) { step = 3; rc = write_byte(r, (uint8_t)reg); }
    if (rc == 0) { step = 4; rc = write_byte(r, (uint8_t)(val >> 8)); }
    if (rc == 0) { step = 5; rc = write_byte(r, (uint8_t)val); }
    stop(r);
    if (rc != 0) {
        i2c_error(bus, (uint16_t)(0x210 | (step << 4) | (rc & 0xF)));
        (void)bus_recover(bus);
        return rc;
    }
    hal_debug_i2c[3]++;
    return 0;
}

int hal_i2c_read_reg16(uint8_t bus, uint8_t addr7, uint16_t reg, uint16_t *val)
{
    if (!i2c_ready) hal_i2c_init();
    i2c_regs_t *r = bus_regs(bus);
    if (!r || !i2c_ready || !val) return -1;

    uint8_t hi = 0, lo = 0;
    int step = 1, rc = start_write(r, addr7);
    if (rc == 0) { step = 2; rc = write_byte(r, (uint8_t)(reg >> 8)); }
    if (rc == 0) { step = 3; rc = write_byte(r, (uint8_t)reg); }
    if (rc == 0) { step = 4; rc = repeated_start_read(r, addr7); }
    if (rc == 0) { step = 5; rc = read_byte_ack(r, &hi); }
    if (rc == 0) { step = 6; rc = read_last_byte(r, &lo); }  /* sends STOP */
    else stop(r);
    if (rc != 0) {
        i2c_error(bus, (uint16_t)(0x310 | (step << 4) | (rc & 0xF)));
        (void)bus_recover(bus);
        return rc;
    }
    *val = ((uint16_t)hi << 8) | lo;
    hal_debug_i2c[3]++;
    return 0;
}
