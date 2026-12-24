/*
 * NST175 I2C0 standalone temperature test.
 *
 * NST175 datasheet addresses are shown as 8-bit bus values:
 *   write 0x9c, read 0x9d
 * Linux i2c-dev ioctl() expects the 7-bit address, therefore use 0x4e.
 *
 * Build on the board/toolchain:
 *   arm-linux-gnueabihf-gcc -O2 -Wall -o nst175_test nst175_test.c
 * Run:
 *   ./nst175_test
 *   ./nst175_test /dev/i2c-0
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

#define NST175_I2C_DEVICE "/dev/i2c-0"
#define NST175_ADDR_7BIT  0x4e
#define NST175_REG_TEMP   0x00
#define NST175_REG_CONFIG 0x01
#define NST175_CONFIG_12BIT_CONTINUOUS 0x60

static int write_reg(int fd, uint8_t reg, uint8_t value)
{
    uint8_t data[2] = { reg, value };
    return (write(fd, data, sizeof(data)) == (ssize_t)sizeof(data)) ? 0 : -1;
}

static int read_reg16(int fd, uint8_t reg, uint8_t data[2])
{
    if (write(fd, &reg, 1) != 1)
        return -1;
    return (read(fd, data, 2) == 2) ? 0 : -1;
}

int main(int argc, char **argv)
{
    const char *device = (argc > 1) ? argv[1] : NST175_I2C_DEVICE;
    uint8_t data[2];
    int fd;
    int16_t raw;
    double temperature;

    fd = open(device, O_RDWR);
    if (fd < 0) {
        perror("open i2c device");
        return 1;
    }

    if (ioctl(fd, I2C_SLAVE_FORCE, NST175_ADDR_7BIT) < 0) {
        perror("select NST175 address 0x4e");
        close(fd);
        return 1;
    }

    if (write_reg(fd, NST175_REG_CONFIG, NST175_CONFIG_12BIT_CONTINUOUS) < 0) {
        perror("write NST175 config");
        close(fd);
        return 1;
    }

    usleep(100000);
    if (read_reg16(fd, NST175_REG_TEMP, data) < 0) {
        perror("read NST175 temperature");
        close(fd);
        return 1;
    }

    raw = (int16_t)(((uint16_t)data[0] << 8) | data[1]);
    temperature = (double)raw / 256.0;
    printf("NST175: bus=%s addr7=0x%02x raw=0x%02x%02x temperature=%.2f C\n",
           device, NST175_ADDR_7BIT, data[0], data[1], temperature);

    close(fd);
    return 0;
}
