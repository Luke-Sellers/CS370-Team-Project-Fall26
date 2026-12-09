#include "mlx90614.h"

#include <errno.h>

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

int mlx90614_init(int fd, struct mlx90614_dev *dev, uint8_t addr)
{
    (void)fd;
    dev->addr = addr;
    /* TODO(next step): read MLX90614_REG_TA once to confirm the sensor
     * answers, and check the PEC byte. */
    return 0;
}

int mlx90614_read(int fd, const struct mlx90614_dev *dev, int32_t *obj_centi, int32_t *amb_centi)
{
    (void)fd;
    (void)dev;
    (void)obj_centi;
    (void)amb_centi;
    /* TODO(next step): read 3 bytes (LSB, MSB, PEC) from 0x07 and 0x06,
     * verify PEC, convert raw * 0.02 K to 0.01 C as (raw * 2 - 27315). */
    errno = ENOSYS;
    return -1;
}
