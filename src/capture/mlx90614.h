/* mlx90614.h -- Melexis MLX90614: non-contact (infrared) temperature. */
#ifndef MOLDWATCH_MLX90614_H
#define MOLDWATCH_MLX90614_H

#include <stddef.h>
#include <stdint.h>

#define MLX90614_ADDR     0x5A
#define MLX90614_REG_TA   0x06 /* the sensor's own temperature */
#define MLX90614_REG_TOBJ 0x07 /* the object it points at: the ceiling */

struct mlx90614_dev {
    uint8_t addr;
};

/* Pure: SMBus PEC, CRC-8 with polynomial 0x07 and initial value 0. */
uint8_t mlx90614_pec(const uint8_t *buf, size_t n);

/* Pure: check one RAM word read from register reg of the device at addr,
 * given as received [LSB, MSB, PEC], and convert it to 0.01 C.
 * Returns 0, or a negative errno: -EBADMSG PEC mismatch, -EIO error flag
 * (bit 15) set, -ERANGE outside the datasheet's range for that register. */
int mlx90614_decode(uint8_t addr, uint8_t reg, const uint8_t raw[3], int32_t *centi);

/* Returns 0, or -1 with errno set and a message on stderr. */
int mlx90614_init(int fd, struct mlx90614_dev *dev, uint8_t addr);

/* One reading: object and ambient temperature, both in 0.01 C.
 * Returns 0, or -1 with errno set. */
int mlx90614_read(int fd, const struct mlx90614_dev *dev, int32_t *obj_centi, int32_t *amb_centi);

#endif
