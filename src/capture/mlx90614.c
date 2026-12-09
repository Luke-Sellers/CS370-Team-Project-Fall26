#include "mlx90614.h"
#include "i2c.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

/* Datasheet ranges. Tobj1: raw 0x27AD..0x7FFF, -70.01..382.19 C.
 * Ta: the -40..125 C operating range, in 0.01 C. */
#define TOBJ_RAW_MIN 0x27AD
#define TA_CENTI_MIN (-4000)
#define TA_CENTI_MAX 12500

uint8_t mlx90614_pec(const uint8_t *buf, size_t n)
{
    uint8_t crc = 0;

    for (size_t i = 0; i < n; i++) {
        crc ^= buf[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
    }
    return crc;
}

int mlx90614_decode(uint8_t addr, uint8_t reg, const uint8_t raw[3], int32_t *centi)
{
    /* The PEC covers the whole read: address+W, command, address+R, data. */
    const uint8_t frame[5] = { (uint8_t)(addr << 1), reg, (uint8_t)((addr << 1) | 1), raw[0], raw[1] };
    uint16_t word = (uint16_t)(raw[0] | (raw[1] << 8));
    int32_t c;

    if (mlx90614_pec(frame, sizeof frame) != raw[2])
        return -EBADMSG;
    if (word & 0x8000u)
        return -EIO;
    c = (int32_t)word * 2 - 27315; /* raw * 0.02 K, in 0.01 C */
    if (reg == MLX90614_REG_TOBJ ? word < TOBJ_RAW_MIN : (c < TA_CENTI_MIN || c > TA_CENTI_MAX))
        return -ERANGE;
    *centi = c;
    return 0;
}

/* Read and decode one RAM word. A PEC mismatch is most likely noise on
 * the wire, so it gets one immediate second read; anything else is
 * reported at once. Returns 0, or -1 with errno set. */
static int read_word(int fd, uint8_t addr, uint8_t reg, int32_t *centi)
{
    uint8_t raw[3];
    int rc = -EBADMSG;

    for (int attempt = 0; attempt < 2 && rc == -EBADMSG; attempt++) {
        if (i2c_read_reg(fd, addr, reg, raw, sizeof raw) < 0)
            return -1;
        rc = mlx90614_decode(addr, reg, raw, centi);
    }
    if (rc < 0) {
        errno = -rc;
        return -1;
    }
    return 0;
}

int mlx90614_init(int fd, struct mlx90614_dev *dev, uint8_t addr)
{
    int32_t ta;

    dev->addr = addr;
    if (read_word(fd, addr, MLX90614_REG_TA, &ta) < 0) {
        int e = errno; /* the caller logs it; fprintf may change it */
        fprintf(stderr, "mlx90614: no valid reading at 0x%02x: %s\n", addr, strerror(e));
        errno = e;
        return -1;
    }
    return 0;
}

int mlx90614_read(int fd, const struct mlx90614_dev *dev, int32_t *obj_centi, int32_t *amb_centi)
{
    int32_t obj, amb;

    if (read_word(fd, dev->addr, MLX90614_REG_TOBJ, &obj) < 0 ||
        read_word(fd, dev->addr, MLX90614_REG_TA, &amb) < 0)
        return -1;
    *obj_centi = obj;
    *amb_centi = amb;
    return 0;
}
