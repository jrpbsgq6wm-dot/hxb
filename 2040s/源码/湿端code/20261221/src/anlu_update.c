/*
 * 安路 FPGA BIN 升级流程（主程序同步调用版本）
 *
 * 流程：
 *   显控 <<UP  ->  anlu_update_run()
 *   1. 从当前 TCP 连接对端（显控）的 TFTP 服务器下载固定文件 anlogic.bin 到 /tmp/anlogic.bin
 *   2. 检查文件大小 1..0x60000，读入 UIO 映射的 DDR 0x27002000（1MB）
 *   3. 写 BIN_DDR_ADDR、BIN_SIZE，最后写 CONTROL=0x3（启动 + 逐页回读校验）
 *   4. 每 10ms 轮询 STATUS，最长 180 秒；成功需 DONE=1、ERROR=0、BUSY=0、BYTES_DONE==文件大小
 *
 * 该函数会阻塞调用线程（主程序的 TCP 接收线程），升级期间不处理其他命令。
 */

#define _GNU_SOURCE
#include "beam.h"
#include "anlu_update.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ANLU_TFTP_REMOTE_FILE       "anlogic.bin"
#define ANLU_TFTP_LOCAL_FILE        "/tmp/anlogic.bin"
#define ANLU_UPDATE_TIMEOUT_MS      180000u
#define ANLU_QUERY_VERSION_TIMEOUT_MS 10000u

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
    __sync_synchronize();
#endif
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

static int update_hardware_ready(void)
{
    if (anlu_update_bin_mem.mem_ptr == NULL ||
        anlu_update_bin_mem.mem_ptr == MAP_FAILED ||
        anlu_update_bin_mem.mem_size < ANLU_UPDATE_BIN_MEM_SIZE ||
        anlu_update_reg_mem.mem_ptr == NULL ||
        anlu_update_reg_mem.mem_ptr == MAP_FAILED ||
        anlu_update_reg_mem.mem_size < PL_UPDATE_REG_MEM_SIZE)
    {
        fprintf(stderr, "[ANLU] update UIO mapping unavailable; check system.dtb and reboot\n");
        return -1;
    }
    return 0;
}

static enum wait_result wait_for_done(struct pl_update_regs *regs,
                                      uint32_t timeout_ms,
                                      uint32_t *error_code,
                                      uint32_t *bytes_done)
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
            printf("[ANLU] t=%llu ms STATUS=0x%08x [%s%s%s] ERROR_CODE=0x%02x BYTES_DONE=%u\n",
                   (unsigned long long)(now - start), st,
                   (st & PL_STAT_BUSY) ? "BUSY " : "",
                   (st & PL_STAT_DONE) ? "DONE " : "",
                   (st & PL_STAT_ERROR) ? "ERROR " : "",
                   ec, done);
            last_status = st;
            last_print = now;
        }

        if (st & PL_STAT_ERROR) {
            fprintf(stderr, "[ANLU] ERROR_CODE=0x%02x (%s), BYTES_DONE=%u\n",
                    ec, pl_error_string(ec), done);
            if (error_code != NULL)
                *error_code = ec;
            if (bytes_done != NULL)
                *bytes_done = done;
            return WAIT_ERROR;
        }
        if ((st & PL_STAT_DONE) && !(st & PL_STAT_BUSY)) {
            if (error_code != NULL)
                *error_code = 0;
            if (bytes_done != NULL)
                *bytes_done = done;
            return WAIT_DONE;
        }
        if (now - start >= timeout_ms) {
            fprintf(stderr, "[ANLU] timeout after %llu ms (last STATUS=0x%08x, BYTES_DONE=%u)\n",
                    (unsigned long long)timeout_ms, st, done);
            if (error_code != NULL)
                *error_code = ec;
            if (bytes_done != NULL)
                *bytes_done = done;
            return WAIT_TIMEOUT;
        }
        usleep(10000);
    }
}

static int download_bin_via_tftp(int sock_fd)
{
    struct sockaddr_in peer;
    socklen_t peer_len = sizeof(peer);
    char server_ip[INET_ADDRSTRLEN];
    char cmd[256];
    int n;
    int rc;

    memset(&peer, 0, sizeof(peer));
    if (getpeername(sock_fd, (struct sockaddr *)&peer, &peer_len) != 0) {
        fprintf(stderr, "[ANLU] getpeername failed: %s\n", strerror(errno));
        return -1;
    }
    if (peer.sin_family != AF_INET ||
        inet_ntop(AF_INET, &peer.sin_addr, server_ip, sizeof(server_ip)) == NULL) {
        fprintf(stderr, "[ANLU] invalid 显控 peer address\n");
        return -1;
    }

    /* 先删除旧文件，防止 TFTP 下载失败时误用上一次的 BIN。 */
    if (unlink(ANLU_TFTP_LOCAL_FILE) != 0 && errno != ENOENT) {
        fprintf(stderr, "[ANLU] unlink %s failed: %s\n",
                ANLU_TFTP_LOCAL_FILE, strerror(errno));
        return -1;
    }

    n = snprintf(cmd, sizeof(cmd), "tftp -g -r %s -l %s %s",
                 ANLU_TFTP_REMOTE_FILE, ANLU_TFTP_LOCAL_FILE, server_ip);
    if (n < 0 || (size_t)n >= sizeof(cmd)) {
        fprintf(stderr, "[ANLU] tftp command too long\n");
        return -1;
    }

    printf("[ANLU] %s\n", cmd);
    rc = system(cmd);
    if (rc == -1) {
        perror("[ANLU] system(tftp)");
        return -1;
    }
    if (!WIFEXITED(rc) || WEXITSTATUS(rc) != 0) {
        fprintf(stderr,
                "[ANLU] TFTP download failed (status=0x%x); check tftp client, 显控 TFTP server and %s\n",
                (unsigned)rc, ANLU_TFTP_REMOTE_FILE);
        return -1;
    }
    return 0;
}

static int load_bin_to_ddr(size_t *out_size)
{
    struct stat st;
    unsigned char *dst;
    int fd;
    size_t len, total = 0;

    if (stat(ANLU_TFTP_LOCAL_FILE, &st) != 0) {
        fprintf(stderr, "[ANLU] stat %s: %s\n", ANLU_TFTP_LOCAL_FILE, strerror(errno));
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "[ANLU] %s is not a regular file\n", ANLU_TFTP_LOCAL_FILE);
        return -1;
    }
    if (st.st_size <= 0 || (uint64_t)st.st_size > ANLU_UPDATE_BIN_MAX_SIZE) {
        fprintf(stderr, "[ANLU] invalid BIN size: %lld bytes (allowed 1..%u)\n",
                (long long)st.st_size, (unsigned)ANLU_UPDATE_BIN_MAX_SIZE);
        return -1;
    }

    len = (size_t)st.st_size;
    dst = (unsigned char *)anlu_update_bin_mem.mem_ptr;
    fd = open(ANLU_TFTP_LOCAL_FILE, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "[ANLU] open %s: %s\n", ANLU_TFTP_LOCAL_FILE, strerror(errno));
        return -1;
    }
    while (total < len) {
        ssize_t nr = read(fd, dst + total, len - total);
        if (nr < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "[ANLU] read %s: %s\n", ANLU_TFTP_LOCAL_FILE, strerror(errno));
            close(fd);
            return -1;
        }
        if (nr == 0) {
            fprintf(stderr, "[ANLU] short read from %s\n", ANLU_TFTP_LOCAL_FILE);
            close(fd);
            return -1;
        }
        total += (size_t)nr;
    }
    close(fd);
    *out_size = len;
    return 0;
}

int anlu_update_run(int sock_fd)
{
    struct pl_update_regs *regs;
    uint32_t status;
    uint32_t error_code = 0;
    uint32_t bytes_done = 0;
    enum wait_result wr;
    size_t file_size = 0;

    if (update_hardware_ready() != 0)
        return -1;

    regs = (struct pl_update_regs *)anlu_update_reg_mem.mem_ptr;
    status = regs->status;
    printf("[ANLU] initial STATUS=0x%08x [%s%s%s] ERROR_CODE=0x%02x BYTES_DONE=%u\n",
           status,
           (status & PL_STAT_BUSY) ? "BUSY " : "",
           (status & PL_STAT_DONE) ? "DONE " : "",
           (status & PL_STAT_ERROR) ? "ERROR " : "",
           regs->error_code & 0xffu, regs->bytes_done);

    if (status & PL_STAT_BUSY) {
        fprintf(stderr, "[ANLU] PL is busy, refusing to start update\n");
        return -1;
    }

    if (download_bin_via_tftp(sock_fd) != 0)
        return -1;
    if (load_bin_to_ddr(&file_size) != 0)
        return -1;
    printf("[ANLU] loaded %zu bytes into physical 0x%08x\n",
           file_size, ANLU_UPDATE_BIN_BASEADDR);

    /* UIO 物理映射为 non-cached，写完 BIN 后加屏障再触发 PL。 */
    memory_barrier();
    regs->bin_ddr_addr = ANLU_UPDATE_BIN_BASEADDR;
    regs->bin_size = (uint32_t)file_size;
    memory_barrier();
    printf("[ANLU] BIN_DDR_ADDR=0x%08x BIN_SIZE=%u (readback 0x%08x/%u)\n",
           ANLU_UPDATE_BIN_BASEADDR, (unsigned)file_size,
           regs->bin_ddr_addr, regs->bin_size);

    regs->control = PL_CTRL_START | PL_CTRL_VERIFY;
    memory_barrier();
    printf("[ANLU] CONTROL=0x3 written\n");
    usleep(10000);      /* 等 PL 清掉上一次的 DONE/ERROR 状态 */

    wr = wait_for_done(regs, ANLU_UPDATE_TIMEOUT_MS, &error_code, &bytes_done);
    if (wr == WAIT_DONE) {
        if (bytes_done != (uint32_t)file_size) {
            fprintf(stderr, "[ANLU] FAIL: BYTES_DONE=%u != file_size=%u\n",
                    bytes_done, (unsigned)file_size);
            return -1;
        }
        printf("[ANLU] update success: BYTES_DONE=%u\n", bytes_done);
        return 0;
    }

    if (wr == WAIT_ERROR)
        fprintf(stderr, "[ANLU] PL update failed, ERROR_CODE=0x%02x\n", error_code);
    else
        fprintf(stderr, "[ANLU] PL update timeout\n");
    return -1;
}

int anlu_update_query_version(uint32_t *version)
{
    struct pl_update_regs *regs;
    uint32_t status;
    uint32_t error_code = 0;
    uint32_t bytes_done = 0;
    enum wait_result wr;

    if (version == NULL)
        return -1;
    *version = 0;

    if (update_hardware_ready() != 0)
        return -1;

    regs = (struct pl_update_regs *)anlu_update_reg_mem.mem_ptr;
    status = regs->status;
    if (status & PL_STAT_BUSY) {
        fprintf(stderr, "[ANLU] PL is busy, cannot query version now\n");
        return -1;
    }

    printf("[ANLU] querying target version (target board must be reset before query)\n");
    regs->control = PL_CTRL_QUERY_VERSION;
    memory_barrier();
    usleep(10000);      /* 等 PL 清掉上一次的 DONE/ERROR 状态 */

    wr = wait_for_done(regs, ANLU_QUERY_VERSION_TIMEOUT_MS, &error_code, &bytes_done);
    if (wr != WAIT_DONE) {
        fprintf(stderr, "[ANLU] version query failed (result=%d, ERROR_CODE=0x%02x)\n",
                (int)wr, error_code);
        return -1;
    }

    *version = regs->version;
    printf("[ANLU] VERSION=0x%08x (major=%u minor=%u patch=%u)\n",
           *version,
           (*version >> 16) & 0xffu, (*version >> 8) & 0xffu, *version & 0xffu);
    return 0;
}
