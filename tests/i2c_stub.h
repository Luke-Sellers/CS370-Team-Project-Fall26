/* i2c_stub.h -- a scripted I2C bus that replaces src/capture/i2c.c in
 * driver tests. Tests set up devices and faults in `stub`, call the
 * driver, then inspect stub.log. */
#ifndef MOLDWATCH_I2C_STUB_H
#define MOLDWATCH_I2C_STUB_H

#include <stdint.h>

#include "i2c.h"

enum { STUB_LOG_MAX = 512 };

struct stub_xfer {
    char op; /* 'r' read, 'w' write */
    uint8_t addr, reg, val; /* val: the byte written */
    uint16_t len;           /* bytes read */
    int ok;
};

struct stub_bus {
    /* BME280: a 256-byte register file, reads auto-increment. Writing
     * 0xB6 to 0xE0 resets it. A forced-mode write to 0xF4 measures
     * bme_adc_t/bme_adc_h at once, skipping humidity unless ctrl_hum
     * (0xF2) was already set, as the chip does. */
    int bme_present;
    uint8_t bme_addr;
    uint8_t bme[256];
    uint32_t bme_adc_t, bme_adc_h;
    int bme_stuck_measuring; /* status bit 3 never clears */
    int bme_stuck_im_update; /* status bit 0 never clears */

    /* MLX90614: each RAM register reads back as [LSB, MSB, PEC]. */
    int mlx_present;
    uint8_t mlx_addr;
    uint8_t mlx[256][3];
    int mlx_bad_pec; /* corrupt the PEC byte of this many next reads */

    /* Fault: the next fail_count transfers to fail_addr fail with
     * fail_errno, as the kernel would report a NACK or timeout.
     * fail_count < 0 fails them forever. */
    uint8_t fail_addr;
    int fail_count;
    int fail_errno;
    /* SDA held low: every transfer to every address times out. */
    int bus_stuck;

    struct stub_xfer log[STUB_LOG_MAX];
    int nlog;
};

extern struct stub_bus stub;

/* No devices, no faults, empty log. */
void stub_reset(void);

/* A BME280 at addr, freshly powered: chip ID 0x60, this trim at
 * 0x88..0xA1 and 0xE1..0xE7, every other register at its reset value.
 * Calling it again simulates a power blip: the trim survives, the
 * configuration does not. */
void stub_bme_power_on(uint8_t addr, const uint8_t lo[26], const uint8_t hi[7]);

#endif
