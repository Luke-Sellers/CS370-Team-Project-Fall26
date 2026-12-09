/* test_mlx90614 -- the MLX90614 PEC and RAM-word decoding, no hardware.
 *
 * Expected values do not come from this code. M1 is the published
 * CRC-8/SMBUS check value (reveng CRC catalogue). M2 is the read-word
 * example in the MLX90614 datasheet's SMBus section. Every other PEC
 * here was computed by a separate bit-serial CRC-8 in Python over
 * [addr<<1, reg, addr<<1|1, LSB, MSB], and every temperature by hand
 * as raw * 0.02 K - 273.15.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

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

/* Decode raw and expect rc; on success also expect want. */
static void expect(uint8_t addr, uint8_t reg, uint8_t lsb, uint8_t msb, uint8_t pec, int rc,
                   int32_t want, int line)
{
    const uint8_t raw[3] = { lsb, msb, pec };
    int32_t got = -999999;
    int r = mlx90614_decode(addr, reg, raw, &got);

    if (r != rc || (rc == 0 && got != want)) {
        fprintf(stderr, "FAIL %s:%d: decode(0x%02x, 0x%02x, %02x %02x %02x) = %d/%ld, want %d/%ld\n",
                __FILE__, line, addr, reg, lsb, msb, pec, r, (long)got, rc, (long)want);
        failures++;
    }
}

#define EXPECT(addr, reg, lsb, msb, pec, rc, want) expect(addr, reg, lsb, msb, pec, rc, want, __LINE__)

int main(void)
{
    /* M1: CRC-8/SMBUS check value, and the empty message. */
    const uint8_t check[] = "123456789";
    CHECK(mlx90614_pec(check, 9) == 0xF4);
    CHECK(mlx90614_pec(check, 0) == 0x00);

    /* M2: datasheet example. Tobj1 0x3AD2 = 301.16 K = 28.01 C, PEC 0x30. */
    const uint8_t frame[] = { 0xB4, 0x07, 0xB5, 0xD2, 0x3A };
    CHECK(mlx90614_pec(frame, sizeof frame) == 0x30);
    EXPECT(0x5A, MLX90614_REG_TOBJ, 0xD2, 0x3A, 0x30, 0, 2801);

    /* M3: Ta 0x3AF7 = 301.90 K = 28.75 C. */
    EXPECT(0x5A, MLX90614_REG_TA, 0xF7, 0x3A, 0xC9, 0, 2875);

    /* M4: Tobj range ends 0x27AD (-70.01 C) and 0x7FFF (382.19 C); one
     * step below the range is rejected even with a good PEC. */
    EXPECT(0x5A, MLX90614_REG_TOBJ, 0xAD, 0x27, 0x02, 0, -7001);
    EXPECT(0x5A, MLX90614_REG_TOBJ, 0xFF, 0x7F, 0xAB, 0, 38219);
    EXPECT(0x5A, MLX90614_REG_TOBJ, 0xAC, 0x27, 0x17, -ERANGE, 0);
    /* Ta outside the -40..125 C operating range: -40.01 C and 125.01 C. */
    EXPECT(0x5A, MLX90614_REG_TA, 0x89, 0x2D, 0xD8, -ERANGE, 0);
    EXPECT(0x5A, MLX90614_REG_TA, 0xC4, 0x4D, 0x4D, -ERANGE, 0);

    /* M5: corruption is rejected, never converted. */
    EXPECT(0x5A, MLX90614_REG_TOBJ, 0xD2, 0x3A, 0x31, -EBADMSG, 0); /* PEC byte flipped */
    EXPECT(0x5A, MLX90614_REG_TOBJ, 0xD3, 0x3A, 0x30, -EBADMSG, 0); /* data bit flipped */
    EXPECT(0x5B, MLX90614_REG_TOBJ, 0xD2, 0x3A, 0x30, -EBADMSG, 0); /* PEC covers the address */
    EXPECT(0x5A, MLX90614_REG_TA, 0xD2, 0x3A, 0x30, -EBADMSG, 0);   /* ... and the register */
    EXPECT(0x5A, MLX90614_REG_TOBJ, 0xD2, 0xBA, 0xB9, -EIO, 0);     /* error flag, good PEC */

    /* Port, against the stub: a healthy sensor at 0x5A showing the M2
     * and M3 words. */
    {
        struct mlx90614_dev dev;
        int32_t obj = 0, amb = 0;

        stub_reset();
        stub.mlx_present = 1;
        stub.mlx_addr = 0x5A;
        memcpy(stub.mlx[MLX90614_REG_TOBJ], (uint8_t[3]){ 0xD2, 0x3A, 0x30 }, 3);
        memcpy(stub.mlx[MLX90614_REG_TA], (uint8_t[3]){ 0xF7, 0x3A, 0xC9 }, 3);

        CHECK(mlx90614_init(100, &dev, 0x5A) == 0);
        CHECK(dev.addr == 0x5A);
        /* Init proves the sensor answers with a checked word. */
        CHECK(stub.nlog == 1 && stub.log[0].op == 'r' && stub.log[0].reg == MLX90614_REG_TA &&
              stub.log[0].len == 3);

        stub.nlog = 0;
        CHECK(mlx90614_read(100, &dev, &obj, &amb) == 0);
        CHECK(obj == 2801 && amb == 2875);
        CHECK(stub.nlog == 2 && stub.log[0].reg == MLX90614_REG_TOBJ &&
              stub.log[1].reg == MLX90614_REG_TA);
    }

    /* Nothing at the address: init fails with the kernel's NACK errno. */
    {
        struct mlx90614_dev dev;

        stub_reset();
        errno = 0;
        CHECK(mlx90614_init(100, &dev, 0x5A) == -1 && errno == ENXIO);
    }

    if (failures == 0)
        printf("test_mlx90614: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
