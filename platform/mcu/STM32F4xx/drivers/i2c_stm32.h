/*
 * SPDX-FileCopyrightText: Copyright 2020-2026 OpenRTX Contributors
 * 
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef I2C_STM32_H
#define I2C_STM32_H

#include "peripherals/i2c.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Device driver API for STM32 I2C peripheral.
 */
extern const struct i2cApi i2cStm32_driver;

/**
 *  Instantiate an STM32 I2C master device.
 *
 * @param name: device name.
 * @param peripheral: underlying MCU peripheral.
 * @param mutx: pointer to mutex, or NULL.
 */
#define I2C_STM32_DEVICE_DEFINE(name, peripheral, mutx) \
    const struct i2cDevice name = {                     \
        .driver = &i2cStm32_driver,                     \
        .periph = peripheral,                           \
        .mutex = mutx,                                  \
    };

/**
 * Initialise an STM32 I2C peripheral with a given bus speed.
 * This driver does not configure the I2C GPIOs, which have to be put in
 * the appropriate mode by application code.
 * The supported speeds are I2C_SPEED_LOW (20kHz), I2C_SPEED_100kHz and
 * I2C_SPEED_400kHz.
 *
 * Transfers are done by polling, with a timeout on each wait: a transfer that
 * cannot complete returns a negative error code (-ENODEV if the address is not
 * acknowledged, -EIO if a data byte is not, -ETIMEDOUT or -EBUSY if the bus
 * does not respond) and leaves the bus idle.
 *
 * @param dev: device driver handle.
 * @param speed: bus speed.
 * @return zero on success, a negative error code otherwise.
 */
int i2c_init(const struct i2cDevice *dev, const uint8_t speed);

/**
 * Reset an STM32 I2C peripheral and restore the configuration given to
 * i2c_init(). The driver does this by itself when a transfer fails and the bus
 * does not return idle. A slave that holds SDA low cannot be released by the
 * peripheral: application code has to clock SCL by hand, as it owns the GPIOs,
 * and then call this function.
 *
 * @param dev: device driver handle.
 */
void i2c_reset(const struct i2cDevice *dev);

/**
 * Shut down an STM32 I2C peripheral.
 * Is left to application code to change the operating mode of the I2C GPIOs.
 *
 * @param dev: device driver handle.
 */
void i2c_terminate(const struct i2cDevice *dev);

#ifdef __cplusplus
}
#endif

#endif /* I2C_STM32_H */
