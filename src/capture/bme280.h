/* bme280.h -- Bosch BME280: air temperature and humidity. */
#ifndef MOLDWATCH_BME280_H
#define MOLDWATCH_BME280_H

#include <stdint.h>

#define BME280_ADDR        0x76 /* 0x77 if your board's SDO pin is pulled high */
#define BME280_REG_CHIP_ID 0xD0
#define BME280_CHIP_ID     0x60 /* 0x58 means it is really a BMP280: no humidity */

/* Factory trimming, read once at init. Pressure trim is not kept. */
struct bme280_calib {
    uint16_t T1;
    int16_t  T2, T3;
    uint8_t  H1, H3;
    int16_t  H2, H4, H5;
    int8_t   H6;
};

struct bme280_dev {
    uint8_t addr;
    struct bme280_calib cal;
};

/* Pure: unpack calibration from registers 0x88..0xA1 (lo, 26 bytes) and
 * 0xE1..0xE7 (hi, 7 bytes). Returns 0, or -EIO if dig_T1 is 0x0000 or
 * 0xFFFF: the bus read back all zeros or all ones, not a real trim. */
int bme280_parse_calib(const uint8_t lo[26], const uint8_t hi[7], struct bme280_calib *c);

/* Pure: data registers 0xF7..0xFE (raw, 8 bytes) to temperature in 0.01 C
 * and humidity in 0.01 %RH, by the datasheet's integer compensation.
 * Returns 0, or a negative errno: -ENODATA a "not measured" marker (the
 * chip lost its configuration), -ERANGE temperature outside -40..85 C. */
int bme280_compensate(const struct bme280_calib *c, const uint8_t raw[8], int32_t *temp_centi,
                      int32_t *rh_centi);

/* Check the chip ID, soft-reset, read calibration and configure the
 * sensor for forced mode. Returns 0, or -1 with errno set and a message
 * on stderr. */
int bme280_init(int fd, struct bme280_dev *dev, uint8_t addr);

/* One reading: temperature in 0.01 C, humidity in 0.01 %RH.
 * Returns 0, or -1 with errno set. */
int bme280_read(int fd, const struct bme280_dev *dev, int32_t *temp_centi, int32_t *rh_centi);

#endif
