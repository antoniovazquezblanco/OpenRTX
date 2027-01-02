/*
 * SPDX-FileCopyrightText: Copyright 2020-2026 OpenRTX Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "stm32f4xx.h"
#include <pthread.h>
#include <errno.h>
#include <stdbool.h>
#include "interfaces/delays.h"
#include "i2c_stm32.h"

/*
 * Clock frequency of the APB1 bus, to which the I2C peripherals are connected,
 * on STM32F405 running at 168MHz.
 */
#define APB1_MHZ 42

/*
 * Waiting for a flag: the first spins do not read the system time, to keep the
 * reaction time to fast events short. After that, give up if the flag does not
 * show up within the timeout.
 */
#define FLAG_SPINS 256
#define FLAG_TIMEOUT_MS 10

#define I2C_INSTANCES 3

static uint8_t busSpeed[I2C_INSTANCES];

static int instanceIndex(const I2C_TypeDef *i2c)
{
    switch ((uint32_t)i2c) {
        case I2C1_BASE:
            return 0;

        case I2C2_BASE:
            return 1;

        case I2C3_BASE:
            return 2;

        default:
            return -ENODEV;
    }
}

static uint32_t apbMask(const int index)
{
    static const uint32_t masks[I2C_INSTANCES] = {
        RCC_APB1ENR_I2C1EN,
        RCC_APB1ENR_I2C2EN,
        RCC_APB1ENR_I2C3EN,
    };

    return masks[index];
}

/*
 * Set the timings for the given bus speed and enable the peripheral.
 * Reference: RM0090 "Inter-integrated circuit (I2C) interface", registers
 * I2C_CR2, I2C_CCR and I2C_TRISE.
 */
static int configure(I2C_TypeDef *i2c, const uint8_t speed)
{
    switch (speed) {
        case I2C_SPEED_LOW:
            i2c->CR2 = APB1_MHZ; /* No interrupts */
            i2c->CCR = 1050;     /* Freq = 20kHz  */
            i2c->TRISE = 63;     /* Max possible rise time */
            break;

        case I2C_SPEED_100kHz:
            i2c->CR2 = APB1_MHZ;
            i2c->CCR = 210;  /* Freq = 100kHz */
            i2c->TRISE = 43; /* Conforms to max rise time of 1000 ns */
            break;

        case I2C_SPEED_400kHz:
            i2c->CR2 = APB1_MHZ;
            i2c->CCR = I2C_CCR_FS | 35; /* Fast mode, duty 2: freq = 400kHz */
            i2c->TRISE = 13; /* Conforms to max rise time of 300 ns */
            break;

        default:
            return -EINVAL;
    }

    i2c->CR1 = I2C_CR1_PE; /* Enable peripheral */

    return 0;
}

int i2c_init(const struct i2cDevice *dev, const uint8_t speed)
{
    I2C_TypeDef *i2c = (I2C_TypeDef *)dev->periph;
    int index = instanceIndex(i2c);

    if (index < 0)
        return index;

    RCC->APB1ENR |= apbMask(index);
    __DSB();

    RCC->APB1RSTR |= apbMask(index);
    RCC->APB1RSTR &= ~apbMask(index);

    int ret = configure(i2c, speed);
    if (ret < 0)
        return ret;

    busSpeed[index] = speed;

    if (dev->mutex != NULL)
        pthread_mutex_init((pthread_mutex_t *)dev->mutex, NULL);

    return 0;
}

void i2c_terminate(const struct i2cDevice *dev)
{
    I2C_TypeDef *i2c = (I2C_TypeDef *)dev->periph;
    int index = instanceIndex(i2c);

    if (index < 0)
        return;

    i2c_acquire(dev);

    i2c->CR1 &= ~I2C_CR1_PE;
    RCC->APB1ENR &= ~apbMask(index);
    __DSB();

    if (dev->mutex != NULL)
        pthread_mutex_destroy((pthread_mutex_t *)dev->mutex);
}

void i2c_reset(const struct i2cDevice *dev)
{
    I2C_TypeDef *i2c = (I2C_TypeDef *)dev->periph;
    int index = instanceIndex(i2c);

    if (index < 0)
        return;

    i2c->CR1 = I2C_CR1_SWRST;
    i2c->CR1 = 0;
    configure(i2c, busSpeed[index]);
}

/*
 * Wait until the bits in the mask are all set (set == true) or all clear
 * (set == false). Returns false on timeout.
 */
static bool waitFlag(const volatile uint32_t *reg, const uint32_t mask,
                     const bool set)
{
    for (int i = 0; i < FLAG_SPINS; i++) {
        if (((*reg & mask) == mask) == set)
            return true;
    }

    long long start = getTick();

    while (((*reg & mask) == mask) != set) {
        if ((getTick() - start) > FLAG_TIMEOUT_MS)
            return false;
    }

    return true;
}

/* Wait until at least one of the bits in the mask is set */
static bool waitAnyFlag(const volatile uint32_t *reg, const uint32_t mask)
{
    for (int i = 0; i < FLAG_SPINS; i++) {
        if ((*reg & mask) != 0)
            return true;
    }

    long long start = getTick();

    while ((*reg & mask) == 0) {
        if ((getTick() - start) > FLAG_TIMEOUT_MS)
            return false;
    }

    return true;
}

/*
 * Bring the peripheral back to idle after a failed transfer: release the bus
 * with a stop, clear the error flags and, if the bus still does not go idle,
 * reset the peripheral.
 * Note that a slave holding SDA low can only be released by clocking SCL:
 * that cannot be done by the peripheral and is left to application code, which
 * owns the GPIOs, followed by a call to i2c_reset().
 */
static void abortTransfer(I2C_TypeDef *i2c, const struct i2cDevice *dev)
{
    i2c->CR1 |= I2C_CR1_STOP;
    i2c->CR1 &= ~I2C_CR1_POS;
    i2c->SR1 &= ~(I2C_SR1_AF | I2C_SR1_BERR | I2C_SR1_ARLO | I2C_SR1_OVR
                  | I2C_SR1_TIMEOUT);

    if (!waitFlag(&i2c->CR1, I2C_CR1_STOP, false)
        || !waitFlag(&i2c->SR2, I2C_SR2_BUSY, false))
        i2c_reset(dev);
}

/*
 * A transfer can start if the bus is idle, or if this peripheral is already
 * the master because of a previous transfer ended without a stop.
 */
static int prepareTransfer(I2C_TypeDef *i2c, const struct i2cDevice *dev)
{
    if ((i2c->SR2 & I2C_SR2_MSL) != 0)
        return 0;

    if (!waitFlag(&i2c->SR2, I2C_SR2_BUSY, false)) {
        i2c_reset(dev);
        return -EBUSY;
    }

    return 0;
}

/*
 * Send a start (or repeated start) condition followed by the address byte.
 * On success the ADDR flag is set and has to be cleared by the caller.
 */
static int sendAddress(I2C_TypeDef *i2c, const uint8_t addrByte)
{
    i2c->CR1 |= I2C_CR1_START;
    if (!waitFlag(&i2c->SR1, I2C_SR1_SB, true))
        return -ETIMEDOUT;

    i2c->DR = addrByte;
    if (!waitAnyFlag(&i2c->SR1,
                     I2C_SR1_ADDR | I2C_SR1_AF | I2C_SR1_BERR | I2C_SR1_ARLO))
        return -ETIMEDOUT;

    uint32_t sr1 = i2c->SR1;

    if ((sr1 & I2C_SR1_AF) != 0)
        return -ENODEV;

    if ((sr1 & I2C_SR1_ADDR) == 0)
        return -EIO;

    return 0;
}

static int endTransfer(I2C_TypeDef *i2c)
{
    i2c->CR1 |= I2C_CR1_STOP;

    if (!waitFlag(&i2c->CR1, I2C_CR1_STOP, false))
        return -ETIMEDOUT;

    return 0;
}

static int receiveBytes(I2C_TypeDef *i2c, uint8_t *bytes, const size_t length,
                        const bool stop)
{
    /*
     * The way the last bytes are handled depends on the number of bytes to
     * receive, see RM0090 "Master receiver".
     */
    if (length == 1) {
        i2c->CR1 &= ~I2C_CR1_ACK;
        (void)i2c->SR2; /* Clears ADDR */

        if (stop)
            i2c->CR1 |= I2C_CR1_STOP;

        if (!waitFlag(&i2c->SR1, I2C_SR1_RXNE, true))
            return -ETIMEDOUT;

        bytes[0] = i2c->DR;
    } else if (length == 2) {
        i2c->CR1 &= ~I2C_CR1_ACK;
        i2c->CR1 |= I2C_CR1_POS;
        (void)i2c->SR2; /* Clears ADDR */

        if (!waitFlag(&i2c->SR1, I2C_SR1_BTF, true))
            return -ETIMEDOUT;

        if (stop)
            i2c->CR1 |= I2C_CR1_STOP;

        bytes[0] = i2c->DR;
        bytes[1] = i2c->DR;
        i2c->CR1 &= ~I2C_CR1_POS;
    } else {
        (void)i2c->SR2; /* Clears ADDR */

        for (size_t i = 0; i < (length - 3); i++) {
            if (!waitFlag(&i2c->SR1, I2C_SR1_RXNE, true))
                return -ETIMEDOUT;

            bytes[i] = i2c->DR;
        }

        if (!waitFlag(&i2c->SR1, I2C_SR1_BTF, true))
            return -ETIMEDOUT;

        i2c->CR1 &= ~I2C_CR1_ACK;
        bytes[length - 3] = i2c->DR;

        if (!waitFlag(&i2c->SR1, I2C_SR1_BTF, true))
            return -ETIMEDOUT;

        if (stop)
            i2c->CR1 |= I2C_CR1_STOP;

        bytes[length - 2] = i2c->DR;

        if (!waitFlag(&i2c->SR1, I2C_SR1_RXNE, true))
            return -ETIMEDOUT;

        bytes[length - 1] = i2c->DR;
    }

    if (stop && !waitFlag(&i2c->CR1, I2C_CR1_STOP, false))
        return -ETIMEDOUT;

    return 0;
}

static int i2c_readImpl(const struct i2cDevice *dev, const uint8_t addr,
                        void *data, const size_t length, const bool stop)
{
    I2C_TypeDef *i2c = (I2C_TypeDef *)dev->periph;

    if (length == 0 || data == NULL)
        return -EINVAL;

    int ret = prepareTransfer(i2c, dev);
    if (ret < 0)
        return ret;

    i2c->CR1 |= I2C_CR1_ACK;

    ret = sendAddress(i2c, (addr << 1) | 1);
    if (ret == 0)
        ret = receiveBytes(i2c, (uint8_t *)data, length, stop);

    if (ret < 0)
        abortTransfer(i2c, dev);

    return ret;
}

static int i2c_writeImpl(const struct i2cDevice *dev, const uint8_t addr,
                         const void *data, const size_t length, const bool stop)
{
    I2C_TypeDef *i2c = (I2C_TypeDef *)dev->periph;
    const uint8_t *bytes = (const uint8_t *)data;

    if (length == 0 || bytes == NULL)
        return -EINVAL;

    int ret = prepareTransfer(i2c, dev);
    if (ret < 0)
        return ret;

    ret = sendAddress(i2c, addr << 1);
    if (ret < 0) {
        abortTransfer(i2c, dev);
        return ret;
    }

    (void)i2c->SR2; /* Clears ADDR */

    for (size_t i = 0; (i < length) && (ret == 0); i++) {
        if (!waitAnyFlag(&i2c->SR1, I2C_SR1_TXE | I2C_SR1_AF))
            ret = -ETIMEDOUT;
        else if ((i2c->SR1 & I2C_SR1_AF) != 0)
            ret = -EIO; /* Data byte not acknowledged */
        else
            i2c->DR = bytes[i];
    }

    /* Wait for the last byte to be sent, it is needed before a (re)start */
    if ((ret == 0) && !waitAnyFlag(&i2c->SR1, I2C_SR1_BTF | I2C_SR1_AF))
        ret = -ETIMEDOUT;

    if ((ret == 0) && ((i2c->SR1 & I2C_SR1_AF) != 0))
        ret = -EIO;

    if ((ret == 0) && stop)
        ret = endTransfer(i2c);

    if (ret < 0)
        abortTransfer(i2c, dev);

    return ret;
}

const struct i2cApi i2cStm32_driver = {
    .read = i2c_readImpl,
    .write = i2c_writeImpl,
};
