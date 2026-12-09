/* i2c_stub.c -- see i2c_stub.h. Never touches hardware. */
#include <errno.h>
#include <string.h>

#include "i2c_stub.h"

struct stub_bus stub;

void stub_reset(void)
{
    memset(&stub, 0, sizeof stub);
}

static void log_xfer(char op, uint8_t addr, uint8_t reg, uint8_t val, uint16_t len, int ok)
{
    if (stub.nlog < STUB_LOG_MAX)
        stub.log[stub.nlog++] = (struct stub_xfer){ op, addr, reg, val, len, ok };
}

/* Returns 0 if a device answers at addr, or -1 with errno set. */
static int address(uint8_t addr)
{
    if (stub.fail_count != 0 && addr == stub.fail_addr) {
        if (stub.fail_count > 0)
            stub.fail_count--;
        errno = stub.fail_errno;
        return -1;
    }
    if (stub.mlx_present && addr == stub.mlx_addr)
        return 0;
    errno = ENXIO; /* nobody acknowledged the address */
    return -1;
}

int i2c_open(const char *bus)
{
    (void)bus;
    return 100; /* the drivers only pass it back to us */
}

int i2c_read_reg(int fd, uint8_t addr, uint8_t reg, uint8_t *buf, uint16_t len)
{
    (void)fd;
    if (address(addr) < 0) {
        log_xfer('r', addr, reg, 0, len, 0);
        return -1;
    }
    if (len != 3) { /* RAM reads are always word + PEC */
        errno = EIO;
        log_xfer('r', addr, reg, 0, len, 0);
        return -1;
    }
    memcpy(buf, stub.mlx[reg], 3);
    if (stub.mlx_bad_pec > 0) {
        stub.mlx_bad_pec--;
        buf[2] ^= 0xFF;
    }
    log_xfer('r', addr, reg, 0, len, 1);
    return 0;
}

int i2c_write_reg(int fd, uint8_t addr, uint8_t reg, uint8_t val)
{
    (void)fd;
    if (address(addr) == 0)
        errno = EIO; /* the drivers never write to the MLX90614 */
    log_xfer('w', addr, reg, val, 1, 0);
    return -1;
}
