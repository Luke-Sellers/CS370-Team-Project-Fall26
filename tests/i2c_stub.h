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

    struct stub_xfer log[STUB_LOG_MAX];
    int nlog;
};

extern struct stub_bus stub;

/* No devices, no faults, empty log. */
void stub_reset(void);

#endif
