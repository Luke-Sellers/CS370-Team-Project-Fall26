#include "bme280.h"
#include "i2c.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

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

/* Registers and values, datasheet section 5. */
#define REG_CALIB_LO   0x88 /* 0x88..0xA1 */
#define REG_CALIB_HI   0xE1 /* 0xE1..0xE7 */
#define REG_RESET      0xE0
#define REG_CTRL_HUM   0xF2
#define REG_STATUS     0xF3
#define REG_CTRL_MEAS  0xF4
#define REG_CONFIG     0xF5
#define REG_DATA       0xF7 /* 0xF7..0xFE */
#define RESET_WORD     0xB6
#define STATUS_MEASURING 0x08
#define STATUS_IM_UPDATE 0x01
#define CTRL_HUM_X1      0x01 /* humidity oversampling x1 */
#define CTRL_MEAS_FORCED 0x21 /* temperature x1, pressure skipped, forced mode */

static void sleep_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    /* EINTR (a stop signal) only shortens the wait; every wait here is
     * followed by a bounded status poll, so the result is not needed. */
    (void)nanosleep(&ts, NULL);
}

/* Wait first_ms, then poll the status register every 1 ms until mask
 * clears, at most tries reads. Returns 0, or -1 with errno set:
 * ETIMEDOUT if the bit never cleared. */
static int wait_status(int fd, uint8_t addr, uint8_t mask, long first_ms, int tries)
{
    uint8_t st;

    sleep_ms(first_ms);
    for (int i = 0; i < tries; i++) {
        if (i2c_read_reg(fd, addr, REG_STATUS, &st, 1) < 0)
            return -1;
        if (!(st & mask))
            return 0;
        sleep_ms(1);
    }
    errno = ETIMEDOUT;
    return -1;
}

/* Say why init failed and return -1, keeping errno for capture's log. */
static int init_fail(uint8_t addr, const char *what)
{
    int e = errno;
    fprintf(stderr, "bme280: %s at 0x%02x: %s\n", what, addr, strerror(e));
    errno = e;
    return -1;
}

int bme280_init(int fd, struct bme280_dev *dev, uint8_t addr)
{
    uint8_t id = 0;
    uint8_t lo[26], hi[7];
    int rc;

    dev->addr = addr;
    if (i2c_read_reg(fd, addr, BME280_REG_CHIP_ID, &id, 1) < 0)
        return init_fail(addr, "no response");
    if (id != BME280_CHIP_ID) {
        fprintf(stderr, "bme280: chip ID 0x%02x, expected 0x%02x%s\n", id, BME280_CHIP_ID,
                id == 0x58 ? " (this is a BMP280: no humidity sensor)" : "");
        errno = ENODEV;
        return -1;
    }

    /* Soft reset: a sensor plugged back in may hold any configuration.
     * The chip needs 2 ms to start, then copies its trim from NVM. */
    if (i2c_write_reg(fd, addr, REG_RESET, RESET_WORD) < 0 ||
        wait_status(fd, addr, STATUS_IM_UPDATE, 2, 10) < 0)
        return init_fail(addr, "soft reset failed");

    if (i2c_read_reg(fd, addr, REG_CALIB_LO, lo, sizeof lo) < 0 ||
        i2c_read_reg(fd, addr, REG_CALIB_HI, hi, sizeof hi) < 0)
        return init_fail(addr, "calibration read failed");
    rc = bme280_parse_calib(lo, hi, &dev->cal);
    if (rc < 0) {
        errno = -rc;
        return init_fail(addr, "calibration is all 0x00 or 0xFF");
    }

    /* config is only writable in sleep mode, where reset left the chip.
     * ctrl_hum takes effect at the next ctrl_meas write, so it goes first. */
    if (i2c_write_reg(fd, addr, REG_CONFIG, 0x00) < 0 ||
        i2c_write_reg(fd, addr, REG_CTRL_HUM, CTRL_HUM_X1) < 0 ||
        i2c_write_reg(fd, addr, REG_CTRL_MEAS, 0x00) < 0)
        return init_fail(addr, "configuration failed");
    return 0;
}

int bme280_read(int fd, const struct bme280_dev *dev, int32_t *temp_centi, int32_t *rh_centi)
{
    uint8_t raw[8];
    int32_t t, h;
    int rc;

    /* ctrl_hum on every reading too: a chip that browned out comes back
     * with humidity skipped, and this puts it back before the trigger.
     * Worst case measurement is 6.4 ms; give up after about 50 ms.
     * One burst read keeps T and H from the same measurement. */
    if (i2c_write_reg(fd, dev->addr, REG_CTRL_HUM, CTRL_HUM_X1) < 0 ||
        i2c_write_reg(fd, dev->addr, REG_CTRL_MEAS, CTRL_MEAS_FORCED) < 0 ||
        wait_status(fd, dev->addr, STATUS_MEASURING, 7, 44) < 0 ||
        i2c_read_reg(fd, dev->addr, REG_DATA, raw, sizeof raw) < 0)
        return -1;
    rc = bme280_compensate(&dev->cal, raw, &t, &h);
    if (rc < 0) {
        errno = -rc;
        return -1;
    }
    *temp_centi = t;
    *rh_centi = h;
    return 0;
}
