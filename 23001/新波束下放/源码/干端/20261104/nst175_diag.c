/*
 * NST175 diagnostic reader.
 *
 * Linux i2c-dev uses a 7-bit address.  The sensor bus addresses 0x9c/0x9d
 * therefore correspond to address 0x4e here.
 *
 * This program deliberately prints the raw register bytes and several
 * candidate conversions.  It is intended to determine whether the problem
 * is the I2C transaction/register pointer or only the temperature formula.
 *
 * Build on the target:
 *   arm-linux-gnueabihf-gcc -O2 -Wall -Wextra -o ns175_diag ns175_diag.c
 * Run:
 *   ./ns175_diag [/dev/i2c-0]
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef I2C_SLAVE_FORCE
#define I2C_SLAVE_FORCE 0x0706
#endif

#define NST175_DEVICE       "/dev/i2c-0"
#define NST175_ADDR_7BIT    0x4e
#define REG_TEMPERATURE     0x00
#define REG_CONFIGURATION   0x01
#define REG_PRODUCT_ID      0x07
#define CONFIG_CONTINUOUS   0x60

static int read_bytes(int fd, uint8_t reg, uint8_t *buf, size_t len)
{
    if (write(fd, &reg, 1) != 1)
        return -1;
    if (read(fd, buf, len) != (ssize_t)len)
        return -1;
    return 0;
}

static int write_byte(int fd, uint8_t reg, uint8_t value)
{
    uint8_t msg[2] = {reg, value};
    return (write(fd, msg, sizeof(msg)) == (ssize_t)sizeof(msg)) ? 0 : -1;
}

static void print_temperature(uint8_t msb, uint8_t lsb)
{
    uint16_t raw_u16 = ((uint16_t)msb << 8) | lsb;
    int16_t raw_s16 = (int16_t)raw_u16;
    int16_t code12 = (int16_t)(raw_s16 >> 4);

    printf("temperature_raw=[0x%02X 0x%02X] raw_u16=0x%04X raw_s16=%d\n",
           msb, lsb, raw_u16, raw_s16);
    printf("  candidate_signed16_div256 = %.6f C\n", (double)raw_s16 / 256.0);
    printf("  candidate_12bit_0.0625   = %.6f C (raw>>4=%d)\n",
           (double)code12 * 0.0625, code12);
    printf("  candidate_signed16_div128 = %.6f C\n",
           (double)raw_s16 / 128.0);
}

int main(int argc, char **argv)
{
    const char *device = (argc > 1) ? argv[1] : NST175_DEVICE;
    uint8_t id = 0;
    uint8_t config = 0;
    uint8_t temp[2] = {0, 0};
    int fd = open(device, O_RDWR);

    if (fd < 0) {
        perror("open i2c device");
        return 1;
    }
    if (ioctl(fd, I2C_SLAVE_FORCE, NST175_ADDR_7BIT) < 0) {
        perror("select NST175 address");
        close(fd);
        return 1;
    }

    printf("NST175 diagnostic started\n");
    printf("device=%s addr7=0x%02X write=0x%02X read=0x%02X\n",
           device, NST175_ADDR_7BIT, NST175_ADDR_7BIT << 1,
           (NST175_ADDR_7BIT << 1) | 1);

    if (read_bytes(fd, REG_PRODUCT_ID, &id, 1) < 0)
        perror("read product id");
    else
        printf("product_id: 0x%02X\n", id);

    if (write_byte(fd, REG_CONFIGURATION, CONFIG_CONTINUOUS) < 0)
        perror("write configuration");
    usleep(100000);

    if (read_bytes(fd, REG_CONFIGURATION, &config, 1) < 0)
        perror("read configuration");
    else
        printf("configuration: 0x%02X\n", config);

    for (int sample = 0; sample < 10; ++sample) {
        if (read_bytes(fd, REG_TEMPERATURE, temp, sizeof(temp)) < 0) {
            perror("read temperature");
            close(fd);
            return 1;
        }
        printf("sample %d:\n", sample + 1);
        print_temperature(temp[0], temp[1]);
        usleep(500000);
    }

    close(fd);
    return 0;
}
