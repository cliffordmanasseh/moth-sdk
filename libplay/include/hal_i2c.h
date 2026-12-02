/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>

/* Polled I2C master for the two TCA8418 keypads.
 * bus 0 = I2C0 (PTD8 SCL / PTD9 SDA)
 * bus 2 = I2C2 (PTA14 SCL / PTA11 SDA)
 * Both buses run at 400 kHz (F=0x22 from the 90 MHz bus clock). */
void hal_i2c_init(void);
int  hal_i2c_read_reg(uint8_t bus, uint8_t addr7, uint8_t reg, uint8_t *val);
int  hal_i2c_write_reg(uint8_t bus, uint8_t addr7, uint8_t reg, uint8_t val);
/* 16-bit register address/data, for the SGTL5000 codec on I2C0 0x0A. */
int  hal_i2c_read_reg16(uint8_t bus, uint8_t addr7, uint16_t reg, uint16_t *val);
int  hal_i2c_write_reg16(uint8_t bus, uint8_t addr7, uint16_t reg, uint16_t val);

/* Per-wait timeout on the DWT cycle counter.  Default 500 us; the keypad
 * poll lowers it while draining so one call stays inside its 1 ms budget. */
void     hal_i2c_set_timeout_us(uint32_t us);
uint32_t hal_i2c_get_timeout_us(void);
