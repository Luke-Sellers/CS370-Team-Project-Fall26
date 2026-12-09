/* test_sensor_faults -- both drivers on one scripted bus, one check per
 * row of the failure-mode table: each fault becomes -1 with a distinct
 * errno, never a value, and the sensor comes back once the fault clears.
 * capture.c turns the -1 into a READ_ERR record and keeps running.
 *
 * Bytes on the stub are the known-good vectors from test_mlx90614.c
 * (datasheet example and Python CRC) and test_bme280.c (BMP280 example).
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "bme280.h"
#include "i2c_stub.h"
#include "mlx90614.h"

static int failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                 \
        }                                                               \
    } while (0)

enum { FD = 100, MLX = 0x5A, BME = 0x76 };

static const uint8_t cal_lo[26] = { 0x70, 0x6B, 0x43, 0x67, 0x18, 0xFC, [25] = 75 };
static const uint8_t cal_hi[7] = { 0x6A, 0x01, 0x00, 0x13, 0x09, 0x00, 0x1E };

static const uint8_t tobj_ok[3] = { 0xD2, 0x3A, 0x30 };   /* 28.01 C */
static const uint8_t ta_ok[3] = { 0xF7, 0x3A, 0xC9 };     /* 28.75 C */
static const uint8_t tobj_flag[3] = { 0xD2, 0xBA, 0xB9 }; /* error flag, good PEC */
static const uint8_t tobj_low[3] = { 0xAC, 0x27, 0x17 };  /* -70.03 C, good PEC */
static const uint8_t ta_flag[3] = { 0xF7, 0xBA, 0x40 };   /* Ta error flag, good PEC */

static struct mlx90614_dev mlx;
static struct bme280_dev bme;

/* Both sensors healthy and initialised; empty log. */
static void healthy_bus(void)
{
    stub_reset();
    stub.mlx_present = 1;
    stub.mlx_addr = MLX;
    memcpy(stub.mlx[MLX90614_REG_TOBJ], tobj_ok, 3);
    memcpy(stub.mlx[MLX90614_REG_TA], ta_ok, 3);
    stub_bme_power_on(BME, cal_lo, cal_hi);
    stub.bme_adc_t = 519888;
    stub.bme_adc_h = 30000;
    CHECK(mlx90614_init(FD, &mlx, MLX) == 0);
    CHECK(bme280_init(FD, &bme, BME) == 0);
    stub.nlog = 0;
}

/* Read the MLX; on failure the outputs must be untouched. Returns errno
 * on failure, 0 on success with the M2/M3 values checked. */
static int mlx_read(int line)
{
    int32_t obj = -1234, amb = -1234;

    errno = 0;
    if (mlx90614_read(FD, &mlx, &obj, &amb) < 0) {
        if (obj != -1234 || amb != -1234) {
            fprintf(stderr, "FAIL %s:%d: failed read wrote its outputs\n", __FILE__, line);
            failures++;
        }
        return errno;
    }
    if (obj != 2801 || amb != 2875) {
        fprintf(stderr, "FAIL %s:%d: read %ld/%ld\n", __FILE__, line, (long)obj, (long)amb);
        failures++;
    }
    return 0;
}

static int bme_read(int line)
{
    int32_t t = -1234, h = -1234;

    errno = 0;
    if (bme280_read(FD, &bme, &t, &h) < 0) {
        if (t != -1234 || h != -1234) {
            fprintf(stderr, "FAIL %s:%d: failed read wrote its outputs\n", __FILE__, line);
            failures++;
        }
        return errno;
    }
    if (t != 2508 || h != 5588) {
        fprintf(stderr, "FAIL %s:%d: read %ld/%ld\n", __FILE__, line, (long)t, (long)h);
        failures++;
    }
    return 0;
}

#define MLX_READ() mlx_read(__LINE__)
#define BME_READ() bme_read(__LINE__)

static long elapsed_ms(const struct timespec *a)
{
    struct timespec b;
    clock_gettime(CLOCK_MONOTONIC, &b);
    return (b.tv_sec - a->tv_sec) * 1000L + (b.tv_nsec - a->tv_nsec) / 1000000L;
}

int main(void)
{
    struct timespec t0;

    /* NACK (unplugged): reported at once, no retry inside the driver;
     * the next sample works when the sensor is back. */
    healthy_bus();
    stub.fail_addr = MLX;
    stub.fail_count = 1;
    stub.fail_errno = ENXIO;
    CHECK(MLX_READ() == ENXIO);
    CHECK(stub.nlog == 1);
    CHECK(MLX_READ() == 0);

    healthy_bus();
    stub.fail_addr = BME;
    stub.fail_count = 1;
    stub.fail_errno = EREMOTEIO; /* what i2c-bcm2835 reports for a NACK */
    CHECK(BME_READ() == EREMOTEIO);
    CHECK(stub.nlog == 1);
    CHECK(BME_READ() == 0);

    /* Bus timeout on one transfer. */
    healthy_bus();
    stub.fail_addr = MLX;
    stub.fail_count = 1;
    stub.fail_errno = ETIMEDOUT;
    CHECK(MLX_READ() == ETIMEDOUT);
    CHECK(MLX_READ() == 0);

    /* Bad PEC once: retried, and the reading is good. */
    healthy_bus();
    stub.mlx_bad_pec = 1;
    CHECK(MLX_READ() == 0);
    CHECK(stub.nlog == 3 && stub.log[0].reg == MLX90614_REG_TOBJ &&
          stub.log[1].reg == MLX90614_REG_TOBJ && stub.log[2].reg == MLX90614_REG_TA);

    /* Bad PEC twice in a row: EBADMSG, after exactly one retry. */
    healthy_bus();
    stub.mlx_bad_pec = 2;
    CHECK(MLX_READ() == EBADMSG);
    CHECK(stub.nlog == 2);
    CHECK(MLX_READ() == 0);

    /* Error flag: EIO, not retried (the word arrived intact). */
    healthy_bus();
    memcpy(stub.mlx[MLX90614_REG_TOBJ], tobj_flag, 3);
    CHECK(MLX_READ() == EIO);
    CHECK(stub.nlog == 1);

    /* Out of range: ERANGE. */
    healthy_bus();
    memcpy(stub.mlx[MLX90614_REG_TOBJ], tobj_low, 3);
    CHECK(MLX_READ() == ERANGE);

    /* Ta flagged while Tobj is good: the record has one validity bit, so
     * the whole reading fails and nothing is written. */
    healthy_bus();
    memcpy(stub.mlx[MLX90614_REG_TA], ta_flag, 3);
    CHECK(MLX_READ() == EIO);
    CHECK(stub.nlog == 2);

    /* BME measuring bit stuck: ETIMEDOUT within the ~50 ms bound. */
    healthy_bus();
    stub.bme_stuck_measuring = 1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    CHECK(BME_READ() == ETIMEDOUT);
    CHECK(elapsed_ms(&t0) < 500);
    stub.bme_stuck_measuring = 0;
    CHECK(BME_READ() == 0);

    /* BME stuck copying its trim after reset: init fails, bounded. */
    healthy_bus();
    stub.bme_stuck_im_update = 1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    errno = 0;
    CHECK(bme280_init(FD, &bme, BME) == -1 && errno == ETIMEDOUT);
    CHECK(elapsed_ms(&t0) < 500);

    /* BME brown-out mid-run (configuration lost, trim kept): the next
     * read rewrites ctrl_hum before triggering, so it is already good. */
    healthy_bus();
    stub_bme_power_on(BME, cal_lo, cal_hi);
    CHECK(BME_READ() == 0);

    /* The chip reports a channel as not measured: ENODATA, and capture's
     * re-init plus the next read recover. */
    healthy_bus();
    stub.bme_adc_h = 0x8000;
    CHECK(BME_READ() == ENODATA);
    stub.bme_adc_h = 30000;
    CHECK(bme280_init(FD, &bme, BME) == 0);
    CHECK(BME_READ() == 0);

    /* Calibration reads back all 0x00 or all 0xFF: EIO at init. */
    {
        uint8_t blank[26];
        for (int fill = 0x00; fill <= 0xFF; fill += 0xFF) {
            healthy_bus();
            memset(blank, fill, sizeof blank);
            memcpy(&stub.bme[0x88], blank, sizeof blank);
            errno = 0;
            CHECK(bme280_init(FD, &bme, BME) == -1 && errno == EIO);
        }
    }

    /* A BMP280 in the BME280's place: ENODEV. */
    healthy_bus();
    stub.bme[0xD0] = 0x58;
    errno = 0;
    CHECK(bme280_init(FD, &bme, BME) == -1 && errno == ENODEV);

    /* The MLX90614 gone for good does not touch the BME280 on the same
     * bus: losing it degrades the product, never stops it. */
    healthy_bus();
    stub.fail_addr = MLX;
    stub.fail_count = -1;
    stub.fail_errno = ENXIO;
    for (int i = 0; i < 5; i++) {
        CHECK(MLX_READ() == ENXIO);
        CHECK(BME_READ() == 0);
    }

    /* Stuck bus: both sensors time out; when it is released, re-init
     * (as capture does after a failure) brings both back. */
    healthy_bus();
    stub.bus_stuck = 1;
    CHECK(MLX_READ() == ETIMEDOUT);
    CHECK(BME_READ() == ETIMEDOUT);
    errno = 0;
    CHECK(mlx90614_init(FD, &mlx, MLX) == -1 && errno == ETIMEDOUT);
    errno = 0;
    CHECK(bme280_init(FD, &bme, BME) == -1 && errno == ETIMEDOUT);
    stub.bus_stuck = 0;
    CHECK(mlx90614_init(FD, &mlx, MLX) == 0 && MLX_READ() == 0);
    CHECK(bme280_init(FD, &bme, BME) == 0 && BME_READ() == 0);

    if (failures == 0)
        printf("test_sensor_faults: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
