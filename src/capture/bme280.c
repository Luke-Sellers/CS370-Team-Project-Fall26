#include "bme280.h"
#include "i2c.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#define ADC_T_SKIPPED 0x80000 /* data registers' reset value: not measured */
#define ADC_H_SKIPPED 0x8000
#define TEMP_CENTI_MIN (-4000) /* operating range, -40..85 C */
#define TEMP_CENTI_MAX 8500

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

int bme280_parse_calib(const uint8_t lo[26], const uint8_t hi[7], struct bme280_calib *c)
{
    c->T1 = le16(&lo[0]);
    c->T2 = (int16_t)le16(&lo[2]);
    c->T3 = (int16_t)le16(&lo[4]);
    c->H1 = lo[25]; /* 0xA1 */
    c->H2 = (int16_t)le16(&hi[0]);
    c->H3 = hi[2];
    /* H4 and H5 are 12-bit signed and share 0xE5: H4 takes its low
     * nibble, H5 its high one. The signed byte carries the sign. */
    c->H4 = (int16_t)((int8_t)hi[3] * 16 | (hi[4] & 0x0F));
    c->H5 = (int16_t)((int8_t)hi[5] * 16 | (hi[4] >> 4));
    c->H6 = (int8_t)hi[6];
    if (c->T1 == 0x0000 || c->T1 == 0xFFFF)
        return -EIO;
    return 0;
}

/* The datasheet's integer compensation, carried in 64 bits: Bosch's
 * 32-bit version shifts negative values left and can overflow at the
 * edges of the raw range, both undefined in C. Right shifts of negative
 * values stay arithmetic, as the reference assumes. */
int bme280_compensate(const struct bme280_calib *c, const uint8_t raw[8], int32_t *temp_centi,
                      int32_t *rh_centi)
{
    int64_t adc_t = (int64_t)raw[3] << 12 | (int64_t)raw[4] << 4 | raw[5] >> 4;
    int64_t adc_h = (int64_t)raw[6] << 8 | raw[7];
    int64_t d, v1, v2, t_fine, t, v;

    if (adc_t == ADC_T_SKIPPED || adc_h == ADC_H_SKIPPED)
        return -ENODATA;

    v1 = (((adc_t >> 3) - (int64_t)c->T1 * 2) * c->T2) >> 11;
    d = (adc_t >> 4) - c->T1;
    v2 = (((d * d) >> 12) * c->T3) >> 14;
    t_fine = v1 + v2;
    t = (t_fine * 5 + 128) >> 8;
    if (t < TEMP_CENTI_MIN || t > TEMP_CENTI_MAX)
        return -ERANGE;

    v = t_fine - 76800;
    v = ((adc_h * 16384 - (int64_t)c->H4 * 1048576 - (int64_t)c->H5 * v + 16384) >> 15) *
        (((((((v * c->H6) >> 10) * (((v * c->H3) >> 11) + 32768)) >> 10) + 2097152) * c->H2 +
          8192) >> 14);
    v -= ((((v >> 15) * (v >> 15)) >> 7) * c->H1) >> 4;
    if (v < 0)
        v = 0;
    if (v > 419430400)
        v = 419430400;
    v >>= 12; /* %RH in Q22.10 */

    *temp_centi = (int32_t)t;
    *rh_centi = (int32_t)((v * 100 + 512) >> 10);
    return 0;
}

int bme280_init(int fd, struct bme280_dev *dev, uint8_t addr)
{
    uint8_t id = 0;

    dev->addr = addr;
    if (i2c_read_reg(fd, addr, BME280_REG_CHIP_ID, &id, 1) < 0) {
        fprintf(stderr, "bme280: no response at 0x%02x: %s\n", addr, strerror(errno));
        return -1;
    }
    if (id != BME280_CHIP_ID) {
        fprintf(stderr, "bme280: chip ID 0x%02x, expected 0x%02x%s\n", id, BME280_CHIP_ID,
                id == 0x58 ? " (this is a BMP280: no humidity sensor)" : "");
        errno = ENODEV;
        return -1;
    }

    /* TODO(next step): read calibration 0x88..0xA1 and 0xE1..0xE7,
     * write ctrl_hum (0xF2) BEFORE ctrl_meas (0xF4). */
    return 0;
}

int bme280_read(int fd, const struct bme280_dev *dev, int32_t *temp_centi, int32_t *rh_centi)
{
    (void)fd;
    (void)dev;
    (void)temp_centi;
    (void)rh_centi;
    /* TODO(next step): trigger a measurement, read raw 0xF7..0xFE,
     * apply the Bosch integer compensation formulas. */
    errno = ENOSYS;
    return -1;
}
