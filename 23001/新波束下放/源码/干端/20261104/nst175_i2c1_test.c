/* NST175 test on I2C1: bus write address 0x98/read address 0x99 => 7-bit 0x4c. */
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef I2C_SLAVE_FORCE
#define I2C_SLAVE_FORCE 0x0706
#endif

#define DEVICE       "/dev/i2c-1"
#define ADDRESS_7BIT 0x4c
#define REG_TEMP     0x00
#define REG_CONFIG   0x01
#define REG_PRODUCT  0x07

static int read_bytes(int fd, uint8_t reg, uint8_t *data, size_t len)
{
    if (write(fd, &reg, 1) != 1)
        return -1;
    return read(fd, data, len) == (ssize_t)len ? 0 : -1;
}

static int write_byte(int fd, uint8_t reg, uint8_t value)
{
    uint8_t msg[2] = {reg, value};
    return write(fd, msg, sizeof(msg)) == (ssize_t)sizeof(msg) ? 0 : -1;
}

int main(void)
{
    int fd = open(DEVICE, O_RDWR);
    uint8_t id = 0, config = 0, temp[2] = {0};
    int16_t raw;

    if (fd < 0) { perror("open /dev/i2c-1"); return 1; }
    if (ioctl(fd, I2C_SLAVE_FORCE, ADDRESS_7BIT) < 0) {
        perror("select NST175 at 0x4c"); close(fd); return 1;
    }

    printf("NST175 I2C1 test started\n");
    printf("device=%s addr7=0x%02X write=0x%02X read=0x%02X\n",
           DEVICE, ADDRESS_7BIT, ADDRESS_7BIT << 1,
           (ADDRESS_7BIT << 1) | 1);

    if (read_bytes(fd, REG_PRODUCT, &id, 1) < 0)
        perror("read product id");
    else
        printf("product_id=0x%02X\n", id);

    /* Keep the sensor in continuous conversion mode if the register supports it. */
    if (write_byte(fd, REG_CONFIG, 0x60) < 0)
        perror("write config");
    usleep(100000);

    if (read_bytes(fd, REG_CONFIG, &config, 1) < 0)
        perror("read config");
    else
        printf("config=0x%02X\n", config);

    for (int i = 0; i < 10; ++i) {
        if (read_bytes(fd, REG_TEMP, temp, 2) < 0) {
            perror("read temperature");
            break;
        }
        raw = (int16_t)(((uint16_t)temp[0] << 8) | temp[1]);
        printf("temperature_raw=[0x%02X 0x%02X] raw=0x%04X signed16/256=%.6f C\n",
               temp[0], temp[1], (uint16_t)raw, (double)raw / 256.0);
        usleep(500000);
    }

    close(fd);
    return 0;
}
