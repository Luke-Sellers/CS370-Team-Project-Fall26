/* i2c_stub.c -- stands in for src/capture/i2c.c in tests, so the sensor
 * drivers link without hardware. For now every transfer NACKs. */
#include <errno.h>

#include "i2c.h"

int i2c_open(const char *bus)
{
    (void)bus;
    errno = ENXIO;
    return -1;
}

int i2c_read_reg(int fd, uint8_t addr, uint8_t reg, uint8_t *buf, uint16_t len)
{
    (void)fd;
    (void)addr;
    (void)reg;
    (void)buf;
    (void)len;
    errno = ENXIO;
    return -1;
}

int i2c_write_reg(int fd, uint8_t addr, uint8_t reg, uint8_t val)
{
    (void)fd;
    (void)addr;
    (void)reg;
    (void)val;
    errno = ENXIO;
    return -1;
}
