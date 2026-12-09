/* i2c_stub.c -- see i2c_stub.h. Never touches hardware. */
#include <errno.h>
#include <string.h>

#include "i2c_stub.h"

struct stub_bus stub;

void stub_reset(void)
{
    memset(&stub, 0, sizeof stub);
}

/* Registers 0xF2..0xFE after power-on or soft reset. */
static void bme_reset_regs(void)
{
    static const uint8_t reset[13] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00,
                                       0x80, 0x00, 0x00, 0x80, 0x00 };
    memcpy(&stub.bme[0xF2], reset, sizeof reset);
}

void stub_bme_power_on(uint8_t addr, const uint8_t lo[26], const uint8_t hi[7])
{
    stub.bme_present = 1;
    stub.bme_addr = addr;
    stub.bme[0xD0] = 0x60;
    memcpy(&stub.bme[0x88], lo, 26);
    memcpy(&stub.bme[0xE1], hi, 7);
    bme_reset_regs();
}

/* A forced measurement: temperature unless osrs_t is 0, humidity unless
 * ctrl_hum's osrs_h is 0; skipped channels read their reset value. */
static void bme_measure(uint8_t ctrl_meas)
{
    uint32_t t = (ctrl_meas >> 5) ? stub.bme_adc_t : 0x80000;
    uint32_t h = (stub.bme[0xF2] & 0x07) ? stub.bme_adc_h : 0x8000;

    stub.bme[0xFA] = (uint8_t)(t >> 12);
    stub.bme[0xFB] = (uint8_t)(t >> 4);
    stub.bme[0xFC] = (uint8_t)((t & 0x0F) << 4);
    stub.bme[0xFD] = (uint8_t)(h >> 8);
    stub.bme[0xFE] = (uint8_t)h;
}

static void log_xfer(char op, uint8_t addr, uint8_t reg, uint8_t val, uint16_t len, int ok)
{
    if (stub.nlog < STUB_LOG_MAX)
        stub.log[stub.nlog++] = (struct stub_xfer){ op, addr, reg, val, len, ok };
}

/* Returns 0 if a device answers at addr, or -1 with errno set. */
static int address(uint8_t addr)
{
    if (stub.bus_stuck) {
        errno = ETIMEDOUT;
        return -1;
    }
    if (stub.fail_count != 0 && addr == stub.fail_addr) {
        if (stub.fail_count > 0)
            stub.fail_count--;
        errno = stub.fail_errno;
        return -1;
    }
    if (stub.bme_present && addr == stub.bme_addr)
        return 0;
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
    if (stub.bme_present && addr == stub.bme_addr) {
        if (reg + len > 256) {
            errno = EIO;
            log_xfer('r', addr, reg, 0, len, 0);
            return -1;
        }
        stub.bme[0xF3] = (uint8_t)((stub.bme_stuck_measuring ? 0x08 : 0) |
                                   (stub.bme_stuck_im_update ? 0x01 : 0));
        memcpy(buf, &stub.bme[reg], len);
        log_xfer('r', addr, reg, 0, len, 1);
        return 0;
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
    if (address(addr) < 0) {
        log_xfer('w', addr, reg, val, 1, 0);
        return -1;
    }
    if (!(stub.bme_present && addr == stub.bme_addr)) {
        errno = EIO; /* the drivers never write to the MLX90614 */
        log_xfer('w', addr, reg, val, 1, 0);
        return -1;
    }
    if (reg == 0xE0) {
        if (val == 0xB6)
            bme_reset_regs();
    } else if (reg == 0xF4 && (val & 0x03) != 0) {
        bme_measure(val);
        stub.bme[0xF4] = (uint8_t)(val & ~0x03); /* forced mode ends in sleep */
    } else {
        stub.bme[reg] = val;
    }
    log_xfer('w', addr, reg, val, 1, 1);
    return 0;
}
