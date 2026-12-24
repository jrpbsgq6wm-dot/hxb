/*
 * 20261221 安路 FPGA BIN 下载测试（PS 侧直接写入 DDR 并启动 PL 升级）
 *
 * 流程：
 *   1. 读取指定的安路 BIN 文件，写入 UIO 映射的 DDR 缓冲区 0x27002000（1MB）；
 *   2. 写 PL 更新寄存器的 BIN_DDR_ADDR、BIN_SIZE；
 *   3. 写 CONTROL 启动升级，按 10ms 间隔轮询 STATUS；
 *   4. 检查 DONE/ERROR/BUSY/BYTES_DONE 并打印结果；可选查询 VERSION。
 *
 * 用法：
 *   ./anlu_update_test <anlu_bin_file> [--verify] [--query-version]
 *                       [--timeout-ms N] [--query-timeout-ms N]
 *
 * 前提：
 *   - system.dtb 已加入 bin_buf_1m@27002000 和 pl_update_reg@43c10000 两个 UIO 节点；
 *   - 通过 /sys/class/uio/uioN/maps/map0/addr 自动识别 UIO 设备，不依赖 /dev/uioN 编号；
 *   - 当前 PL RTL/目标板最大 BIN 为 0x60000（384KiB）。
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define UPDATE_BIN_PHYS             0x27002000u
#define UPDATE_BIN_REGION_SIZE      0x100000u
#define PL_UPDATE_MAX_BIN           0x60000u
#define PL_UPDATE_REG_PHYS          0x43C10000u
#define PL_UPDATE_REG_SIZE          0x10000u

struct pl_update_regs {
    volatile uint32_t control;      /* 0x00 */
    volatile uint32_t bin_ddr_addr; /* 0x04 */
    volatile uint32_t bin_size;     /* 0x08 */
    volatile uint32_t status;       /* 0x0C */
    volatile uint32_t error_code;   /* 0x10 */
    volatile uint32_t bytes_done;   /* 0x14 */
    volatile uint32_t version;      /* 0x18 */
};

#define PL_CTRL_START               0x1u
#define PL_CTRL_VERIFY              0x2u
#define PL_CTRL_QUERY_VERSION       0x4u

#define PL_STAT_BUSY                0x1u
#define PL_STAT_DONE                0x2u
#define PL_STAT_ERROR               0x4u

enum wait_result {
    WAIT_DONE = 0,
    WAIT_ERROR,
    WAIT_TIMEOUT
};

static uint64_t now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        perror("clock_gettime");
        exit(1);
    }
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void memory_barrier(void)
{
#if defined(__aarch64__)
    __asm__ __volatile__("dsb sy" ::: "memory");
#elif defined(__ARM_ARCH) && (__ARM_ARCH >= 7)
    __asm__ __volatile__("dsb sy" ::: "memory");
#else
    /* 32 位工具链未指定 -march=armv7-a 时也要能编译通过。 */
    __sync_synchronize();
#endif
}

static int read_sysfs_hex(const char *path, unsigned long long *value)
{
    FILE *fp;
    char buf[64];
    char *end = NULL;
    unsigned long long v;

    fp = fopen(path, "r");
    if (fp == NULL)
        return -1;
    if (fgets(buf, sizeof(buf), fp) == NULL) {
        fclose(fp);
        return -1;
    }
    fclose(fp);

    errno = 0;
    v = strtoull(buf, &end, 0);
    if (errno != 0 || end == buf)
        return -1;
    *value = v;
    return 0;
}

static int find_uio_by_phys(unsigned long long phys,
                            char *dev_path, size_t dev_path_size,
                            unsigned long long *map_size)
{
    DIR *dir;
    struct dirent *de;

    dir = opendir("/sys/class/uio");
    if (dir == NULL) {
        perror("opendir /sys/class/uio");
        return -1;
    }

    while ((de = readdir(dir)) != NULL) {
        char path[512];
        unsigned long long addr = 0;
        unsigned long long size = 0;

        if (strncmp(de->d_name, "uio", 3) != 0 || de->d_name[3] == '\0')
            continue;

        snprintf(path, sizeof(path), "/sys/class/uio/%s/maps/map0/addr", de->d_name);
        if (read_sysfs_hex(path, &addr) != 0 || addr != phys)
            continue;

        snprintf(path, sizeof(path), "/sys/class/uio/%s/maps/map0/size", de->d_name);
        if (read_sysfs_hex(path, &size) != 0)
            continue;

        snprintf(dev_path, dev_path_size, "/dev/%s", de->d_name);
        *map_size = size;
        printf("[UIO] %s: phys=0x%llx size=0x%llx\n", dev_path, addr, size);
        closedir(dir);
        return 0;
    }

    closedir(dir);
    return -1;
}

static void *map_uio(const char *dev_path, size_t length)
{
    int fd;
    void *ptr;

    fd = open(dev_path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", dev_path, strerror(errno));
        return MAP_FAILED;
    }

    ptr = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED)
        fprintf(stderr, "mmap %s (%zu bytes): %s\n", dev_path, length, strerror(errno));
    close(fd);
    return ptr;
}

static int load_bin_file(const char *path, unsigned char *dst,
                         size_t max_len, size_t *out_len)
{
    struct stat st;
    int fd;
    size_t len, total = 0;

    if (stat(path, &st) != 0) {
        fprintf(stderr, "stat %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "%s is not a regular file\n", path);
        return -1;
    }
    if (st.st_size <= 0) {
        fprintf(stderr, "bin file is empty: %s\n", path);
        return -1;
    }
    if ((uint64_t)st.st_size > (uint64_t)max_len) {
        fprintf(stderr, "bin file too large: %lld bytes (max 0x%x = %u bytes)\n",
                (long long)st.st_size, (unsigned)max_len, (unsigned)max_len);
        return -1;
    }

    len = (size_t)st.st_size;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", path, strerror(errno));
        return -1;
    }

    while (total < len) {
        ssize_t n = read(fd, dst + total, len - total);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "read %s: %s\n", path, strerror(errno));
            close(fd);
            return -1;
        }
        if (n == 0) {
            fprintf(stderr, "short read: %s\n", path);
            close(fd);
            return -1;
        }
        total += (size_t)n;
    }

    close(fd);
    *out_len = len;
    return 0;
}

static const char *pl_error_string(uint32_t code)
{
    switch (code & 0xffu) {
    case 0x10: return "BIN length invalid or DDR address not 16-byte aligned";
    case 0x11: return "aborted";
    case 0x12: return "wait target UART ACK timeout";
    case 0x13: return "HP0 AXI read error";
    case 0x14: return "readback verify timeout";
    case 0x15: return "readback verify mismatch";
    case 0x16: return "version query timeout";
    case 0x17: return "PL DDR AXI read timeout";
    default:   return "PL/target board error";
    }
}

static enum wait_result wait_for_done(struct pl_update_regs *regs,
                                      uint64_t timeout_ms)
{
    uint64_t start = now_ms();
    uint64_t last_print = 0;
    uint32_t last_status = 0;

    for (;;) {
        uint32_t st = regs->status;
        uint32_t ec = regs->error_code & 0xffu;
        uint32_t done = regs->bytes_done;
        uint64_t now = now_ms();

        if (st != last_status || now - last_print >= 1000) {
            printf("[PL] t=%llu ms STATUS=0x%08x [%s%s%s] ERROR_CODE=0x%02x BYTES_DONE=%u\n",
                   (unsigned long long)(now - start), st,
                   (st & PL_STAT_BUSY) ? "BUSY " : "",
                   (st & PL_STAT_DONE) ? "DONE " : "",
                   (st & PL_STAT_ERROR) ? "ERROR " : "",
                   ec, done);
            last_status = st;
            last_print = now;
        }

        if (st & PL_STAT_ERROR) {
            fprintf(stderr, "[PL] ERROR_CODE=0x%02x (%s), BYTES_DONE=%u\n",
                    ec, pl_error_string(ec), done);
            return WAIT_ERROR;
        }
        if ((st & PL_STAT_DONE) && !(st & PL_STAT_BUSY))
            return WAIT_DONE;
        if (now - start >= timeout_ms) {
            fprintf(stderr, "[PL] timeout after %llu ms (last STATUS=0x%08x, BYTES_DONE=%u)\n",
                    (unsigned long long)timeout_ms, st, done);
            return WAIT_TIMEOUT;
        }
        usleep(10000);
    }
}

static int query_target_version(struct pl_update_regs *regs, uint32_t timeout_ms)
{
    enum wait_result wr;

    printf("[PL] querying version (target board must be reset before querying)\n");
    regs->control = PL_CTRL_QUERY_VERSION;
    memory_barrier();
    usleep(10000);      /* 等 PL 清掉上一次的 DONE/ERROR 状态 */
    wr = wait_for_done(regs, timeout_ms);
    if (wr == WAIT_DONE) {
        uint32_t v = regs->version;
        printf("[PL] VERSION=0x%08x (major=%u minor=%u patch=%u)\n",
               v, (v >> 16) & 0xffu, (v >> 8) & 0xffu, v & 0xffu);
        return 0;
    }
    fprintf(stderr, "[PL] version query failed (wait result %d)\n", (int)wr);
    return -1;
}

static int parse_timeout(const char *s, uint32_t *out)
{
    char *end = NULL;
    unsigned long v;

    errno = 0;
    v = strtoul(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0' || v == 0 || v > 3600000UL)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

static void usage(const char *prog)
{
    printf("Usage: %s <anlu_bin_file> [options]\n"
           "       %s --query-only [--query-timeout-ms ms]\n"
           "  --verify, -v             CONTROL=0x3 (start + per-page readback verify)\n"
           "  --query-version, -q      After DONE, send CONTROL=0x4 and read VERSION\n"
           "                           (reset the target board before querying)\n"
           "  --query-only, -Q         Only query VERSION (CONTROL=0x4), no BIN/update\n"
           "  --timeout-ms <ms>        PL update timeout, default 180000\n"
           "  --query-timeout-ms <ms>  version query timeout, default 10000\n"
           "  --help, -h               show this help\n",
           prog, prog);
}

int main(int argc, char **argv)
{
    static const struct option long_options[] = {
        {"verify",             no_argument,       NULL, 'v'},
        {"query-version",      no_argument,       NULL, 'q'},
        {"query-only",         no_argument,       NULL, 'Q'},
        {"timeout-ms",         required_argument, NULL, 't'},
        {"query-timeout-ms",   required_argument, NULL, 'T'},
        {"help",               no_argument,       NULL, 'h'},
        {NULL, 0, NULL, 0}
    };
    const char *bin_path = NULL;
    int verify = 0;
    int query_version = 0;
    int query_only = 0;
    uint32_t timeout_ms = 180000;
    uint32_t query_timeout_ms = 10000;
    char bin_dev[512];
    char reg_dev[512];
    unsigned long long bin_map_size = 0;
    unsigned long long reg_map_size = 0;
    void *bin_ptr = MAP_FAILED;
    void *reg_ptr = MAP_FAILED;
    struct pl_update_regs *regs;
    size_t file_size = 0;
    uint32_t status;
    uint32_t control;
    enum wait_result wr;
    int c;
    int ret = 1;

    setvbuf(stdout, NULL, _IONBF, 0);

    while ((c = getopt_long(argc, argv, "vqQt:T:h", long_options, NULL)) != -1) {
        switch (c) {
        case 'v':
            verify = 1;
            break;
        case 'q':
            query_version = 1;
            break;
        case 'Q':
            query_only = 1;
            break;
        case 't':
            if (parse_timeout(optarg, &timeout_ms) != 0) {
                fprintf(stderr, "invalid --timeout-ms: %s\n", optarg);
                return 2;
            }
            break;
        case 'T':
            if (parse_timeout(optarg, &query_timeout_ms) != 0) {
                fprintf(stderr, "invalid --query-timeout-ms: %s\n", optarg);
                return 2;
            }
            break;
        case 'h':
            usage(argv[0]);
            return 0;
        default:
            usage(argv[0]);
            return 2;
        }
    }

    if (query_only) {
        if (optind != argc) {
            usage(argv[0]);
            return 2;
        }
    } else {
        if (optind != argc - 1) {
            usage(argv[0]);
            return 2;
        }
        bin_path = argv[optind];
    }

    if (!query_only) {
        if (find_uio_by_phys(UPDATE_BIN_PHYS, bin_dev, sizeof(bin_dev), &bin_map_size) != 0) {
            fprintf(stderr,
                    "cannot find UIO mapping for BIN buffer phys 0x%08x\n"
                    "check that system.dtb contains bin_buf_1m@27002000 and reboot\n",
                    UPDATE_BIN_PHYS);
            return 2;
        }
        if (bin_map_size < UPDATE_BIN_REGION_SIZE) {
            fprintf(stderr, "BIN buffer UIO size 0x%llx < expected 0x%x\n",
                    bin_map_size, UPDATE_BIN_REGION_SIZE);
            return 2;
        }
    }

    if (find_uio_by_phys(PL_UPDATE_REG_PHYS, reg_dev, sizeof(reg_dev), &reg_map_size) != 0) {
        fprintf(stderr,
                "cannot find UIO mapping for PL update registers phys 0x%08x\n"
                "check that system.dtb contains pl_update_reg@43c10000 and reboot\n",
                PL_UPDATE_REG_PHYS);
        return 2;
    }
    if (reg_map_size < PL_UPDATE_REG_SIZE) {
        fprintf(stderr, "PL update register UIO size 0x%llx < expected 0x%x\n",
                reg_map_size, PL_UPDATE_REG_SIZE);
        return 2;
    }

    if (!query_only) {
        bin_ptr = map_uio(bin_dev, (size_t)bin_map_size);
        if (bin_ptr == MAP_FAILED)
            return 2;
    }
    reg_ptr = map_uio(reg_dev, (size_t)reg_map_size);
    if (reg_ptr == MAP_FAILED) {
        if (bin_ptr != MAP_FAILED)
            munmap(bin_ptr, (size_t)bin_map_size);
        return 2;
    }
    regs = (struct pl_update_regs *)reg_ptr;

    status = regs->status;
    printf("[PL] initial STATUS=0x%08x [%s%s%s] ERROR_CODE=0x%02x BYTES_DONE=%u VERSION=0x%08x\n",
           status,
           (status & PL_STAT_BUSY) ? "BUSY " : "",
           (status & PL_STAT_DONE) ? "DONE " : "",
           (status & PL_STAT_ERROR) ? "ERROR " : "",
           regs->error_code & 0xffu, regs->bytes_done, regs->version);

    if (status & PL_STAT_BUSY) {
        fprintf(stderr, "[PL] busy, refusing to start another update (BYTES_DONE=%u)\n",
                regs->bytes_done);
        ret = 4;
        goto out;
    }

    if (query_only) {
        ret = (query_target_version(regs, query_timeout_ms) == 0) ? 0 : 8;
        goto out;
    }

    if (load_bin_file(bin_path, (unsigned char *)bin_ptr, PL_UPDATE_MAX_BIN, &file_size) != 0) {
        ret = 3;
        goto out;
    }
    printf("[BIN] loaded %zu bytes from %s into physical 0x%08x\n",
           file_size, bin_path, UPDATE_BIN_PHYS);

    /* UIO 物理映射在 uio_pdrv_genirq 下是 non-cached，写完后加屏障再触发 PL。 */
    memory_barrier();
    regs->bin_ddr_addr = UPDATE_BIN_PHYS;
    regs->bin_size = (uint32_t)file_size;
    memory_barrier();
    printf("[PL] BIN_DDR_ADDR=0x%08x BIN_SIZE=%u (readback 0x%08x/%u)\n",
           UPDATE_BIN_PHYS, (unsigned)file_size,
           regs->bin_ddr_addr, regs->bin_size);

    control = PL_CTRL_START | (verify ? PL_CTRL_VERIFY : 0);
    regs->control = control;
    memory_barrier();
    printf("[PL] CONTROL=0x%x written\n", control);
    usleep(10000);      /* 等 PL 清掉上一次的 DONE/ERROR 状态 */

    wr = wait_for_done(regs, timeout_ms);
    if (wr == WAIT_DONE) {
        uint32_t bytes_done = regs->bytes_done;

        status = regs->status;
        printf("[PL] update finished: STATUS=0x%08x BYTES_DONE=%u file_size=%u\n",
               status, bytes_done, (unsigned)file_size);
        if (bytes_done != (uint32_t)file_size) {
            fprintf(stderr, "[PL] FAIL: BYTES_DONE != file_size\n");
            ret = 7;
            goto out;
        }

        if (query_version) {
            ret = (query_target_version(regs, query_timeout_ms) == 0) ? 0 : 8;
        } else {
            ret = 0;
        }
    } else if (wr == WAIT_ERROR) {
        ret = 5;
    } else {
        ret = 6;
    }

out:
    if (reg_ptr != MAP_FAILED)
        munmap(reg_ptr, (size_t)reg_map_size);
    if (bin_ptr != MAP_FAILED)
        munmap(bin_ptr, (size_t)bin_map_size);
    return ret;
}
