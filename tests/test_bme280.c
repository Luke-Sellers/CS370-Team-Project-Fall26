/* test_bme280 -- BME280 calibration unpacking and compensation, no hardware.
 *
 * Expected values do not come from this code. B1's temperature is the
 * worked example in the BMP280 datasheet (section 3.12), whose temperature
 * formula the BME280 shares. The rest were computed in Python from the
 * BME280 datasheet's double-precision formulas (appendix 8.1); the integer
 * result must land within 1 LSB of those, noted beside each check. B8 was
 * worked by hand from the calibration register table.
 *
 * The humidity trim (H1..H6) is typical of real parts, not one chip's dump.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "bme280.h"
#include "i2c_stub.h"

static int failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                 \
        }                                                               \
    } while (0)

/* T1=27504 T2=26435 T3=-1000 (BMP280 example), pressure trim zero,
 * H1=75 at 0xA1. */
static const uint8_t cal_lo[26] = {
    0x70, 0x6B, 0x43, 0x67, 0x18, 0xFC, [25] = 75,
};
/* H2=362, H3=0, H4=313 (0xE4=0x13, low nibble of 0xE5=9), H5=0, H6=30. */
static const uint8_t cal_hi[7] = { 0x6A, 0x01, 0x00, 0x13, 0x09, 0x00, 0x1E };

/* Lay out 0xF7..0xFE: pressure skipped (0x80000), then adc_T, adc_H. */
static void pack(uint8_t raw[8], uint32_t adc_t, uint32_t adc_h)
{
    raw[0] = 0x80;
    raw[1] = 0x00;
    raw[2] = 0x00;
    raw[3] = (uint8_t)(adc_t >> 12);
    raw[4] = (uint8_t)(adc_t >> 4);
    raw[5] = (uint8_t)((adc_t & 0x0F) << 4);
    raw[6] = (uint8_t)(adc_h >> 8);
    raw[7] = (uint8_t)adc_h;
}

static void expect(const struct bme280_calib *c, uint32_t adc_t, uint32_t adc_h, int rc,
                   int32_t want_t, int32_t want_h, int line)
{
    uint8_t raw[8];
    int32_t t = -999999, h = -999999;

    pack(raw, adc_t, adc_h);
    int r = bme280_compensate(c, raw, &t, &h);
    if (r != rc || (rc == 0 && (t != want_t || h != want_h))) {
        fprintf(stderr, "FAIL %s:%d: compensate(adc_T=%lu, adc_H=%lu) = %d/%ld/%ld, want %d/%ld/%ld\n",
                __FILE__, line, (unsigned long)adc_t, (unsigned long)adc_h, r, (long)t, (long)h,
                rc, (long)want_t, (long)want_h);
        failures++;
    }
}

/* Index of the first logged write of val to reg at or after from, or -1. */
static int find_write(uint8_t reg, uint8_t val, int from)
{
    for (int i = from; i < stub.nlog; i++)
        if (stub.log[i].op == 'w' && stub.log[i].reg == reg && stub.log[i].val == val)
            return i;
    return -1;
}

#define EXPECT(adc_t, adc_h, rc, t, h) expect(&cal, adc_t, adc_h, rc, t, h, __LINE__)

int main(void)
{
    struct bme280_calib cal;

    CHECK(bme280_parse_calib(cal_lo, cal_hi, &cal) == 0);
    CHECK(cal.T1 == 27504 && cal.T2 == 26435 && cal.T3 == -1000);
    CHECK(cal.H1 == 75 && cal.H2 == 362 && cal.H3 == 0);
    CHECK(cal.H4 == 313 && cal.H5 == 0 && cal.H6 == 30);

    /* B1 + B4, B5: t_fine 128422, T 25.08 C (datasheet), then RH. */
    EXPECT(519888, 30000, 0, 2508, 5588); /* double: 25.0825 C, 55.8768 % */
    EXPECT(519888, 36000, 0, 2508, 8907); /* double: 89.0727 % */
    /* B2 + B6: below zero, t_fine -40245. */
    EXPECT(415148, 30000, 0, -786, 5179); /* double: -7.8588 C, 51.7898 % */
    EXPECT(415148, 36000, 0, -786, 8259); /* double: 82.5880 % */
    /* B3. */
    EXPECT(600000, 30000, 0, 5011, 5898); /* double: 50.1098 C, 58.9785 % */
    EXPECT(600000, 36000, 0, 5011, 9399); /* double: 93.9911 % */
    /* B7: humidity below the sensor's floor clamps to 0, never negative. */
    EXPECT(519888, 20000, 0, 2508, 0);

    /* The B1 bytes exactly as the chip sends them: 0x7E 0xED 0x00. */
    {
        const uint8_t raw[8] = { 0x80, 0x00, 0x00, 0x7E, 0xED, 0x00, 0x75, 0x30 };
        int32_t t = 0, h = 0;
        CHECK(bme280_compensate(&cal, raw, &t, &h) == 0 && t == 2508 && h == 5588);
    }

    /* "Not measured" markers: the chip was reset and lost ctrl_hum or
     * ctrl_meas. Reported, never converted. */
    EXPECT(0x80000, 30000, -ENODATA, 0, 0);
    EXPECT(519888, 0x8000, -ENODATA, 0, 0);

    /* B8: dig_H4 and dig_H5 are 12-bit signed, split across a shared
     * nibble byte. 0xE4=0xFF 0xE5=0x0F -> H4 = -16 | 15 = -1;
     * 0xE6=0x80, high nibble of 0xE5=0 -> H5 = -128 * 16 = -2048. */
    {
        const uint8_t hi[7] = { 0x00, 0x80, 0xFF, 0xFF, 0x0F, 0x80, 0x9C };
        struct bme280_calib c;
        CHECK(bme280_parse_calib(cal_lo, hi, &c) == 0);
        CHECK(c.H4 == -1 && c.H5 == -2048);
        CHECK(c.H2 == -32768 && c.H3 == 0xFF && c.H6 == -100);
    }
    /* Nibbles the other way round: H4 low nibble 0, H5 low nibble 0xF. */
    {
        const uint8_t hi[7] = { 0, 0, 0, 0x7F, 0xF0, 0x7F, 0 };
        struct bme280_calib c;
        CHECK(bme280_parse_calib(cal_lo, hi, &c) == 0);
        CHECK(c.H4 == 2032 && c.H5 == 2047);
    }

    /* A bus reading all zeros or all ones is not a calibration. */
    {
        uint8_t lo[26];
        struct bme280_calib c;
        memset(lo, 0x00, sizeof lo);
        CHECK(bme280_parse_calib(lo, cal_hi, &c) == -EIO);
        memset(lo, 0xFF, sizeof lo);
        CHECK(bme280_parse_calib(lo, cal_hi, &c) == -EIO);
    }

    /* Whole raw range under hostile trim: must never be undefined
     * behaviour (make asan runs this under UBSan), and must either
     * report -ERANGE or give values inside the sensor's range. */
    {
        const uint8_t hi[7] = { 0xFF, 0x7F, 0xFF, 0x80, 0x00, 0x80, 0x7F };
        struct bme280_calib c[2] = { cal, cal };
        int bad = 0;
        CHECK(bme280_parse_calib(cal_lo, hi, &c[1]) == 0);
        c[1].T2 = INT16_MIN;
        c[1].T3 = INT16_MIN;
        for (int k = 0; k < 2; k++) {
            for (uint32_t adc_t = 0; adc_t <= 0xFFFFF; adc_t += 0x3FF) {
                for (uint32_t adc_h = 0; adc_h <= 0xFFFF; adc_h += 0xFFF) {
                    uint8_t raw[8];
                    int32_t t, h;
                    if (adc_t == 0x80000 || adc_h == 0x8000)
                        continue;
                    pack(raw, adc_t, adc_h);
                    int r = bme280_compensate(&c[k], raw, &t, &h);
                    if (r == 0 ? (t < -4000 || t > 8500 || h < 0 || h > 10000) : r != -ERANGE)
                        bad++;
                }
            }
        }
        CHECK(bad == 0);
    }

    /* Port, against the stub: a healthy BME280 at 0x76 with the trim
     * above, measuring the B1/B4 raw values. */
    {
        struct bme280_dev dev;
        int32_t t = 0, h = 0;

        stub_reset();
        stub_bme_power_on(0x76, cal_lo, cal_hi);
        stub.bme_adc_t = 519888;
        stub.bme_adc_h = 30000;

        CHECK(bme280_init(100, &dev, 0x76) == 0);
        CHECK(dev.addr == 0x76 && dev.cal.T1 == 27504 && dev.cal.H4 == 313);
        /* Soft reset first; config while asleep; ctrl_hum before ctrl_meas. */
        int rst = find_write(0xE0, 0xB6, 0);
        int cfg = find_write(0xF5, 0x00, 0);
        int hum = find_write(0xF2, 0x01, 0);
        int meas = find_write(0xF4, 0x00, 0);
        CHECK(rst >= 0 && cfg > rst && hum > rst && meas > hum);

        stub.nlog = 0;
        CHECK(bme280_read(100, &dev, &t, &h) == 0);
        CHECK(t == 2508 && h == 5588);
        hum = find_write(0xF2, 0x01, 0);
        meas = find_write(0xF4, 0x21, 0); /* T x1, P skipped, forced */
        CHECK(hum >= 0 && meas > hum);
        /* The data comes from one 8-byte burst, after the trigger. */
        CHECK(stub.nlog > 0 && stub.log[stub.nlog - 1].op == 'r' &&
              stub.log[stub.nlog - 1].reg == 0xF7 && stub.log[stub.nlog - 1].len == 8 &&
              stub.nlog - 1 > meas);
        for (int i = 0; i < stub.nlog; i++)
            CHECK(stub.log[i].ok);

        /* A second reading after the scene changes: B2/B6. */
        stub.bme_adc_t = 415148;
        stub.bme_adc_h = 36000;
        CHECK(bme280_read(100, &dev, &t, &h) == 0);
        CHECK(t == -786 && h == 8259);
    }

    /* Nothing at the address: init fails with the kernel's NACK errno. */
    {
        struct bme280_dev dev;

        stub_reset();
        errno = 0;
        CHECK(bme280_init(100, &dev, 0x76) == -1 && errno == ENXIO);
    }

    if (failures == 0)
        printf("test_bme280: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
