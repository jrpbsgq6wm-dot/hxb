#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L

#include "cbf20k_ps_params.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/types.h>

struct cbf_mmio {
    int fd;
    void *cbf_window;
    void *cfg_window;
    volatile uint32_t *cbf;
    volatile uint32_t *cfg;
};

static uint32_t mmio_read32(volatile uint32_t *base, uint32_t byte_offset)
{
    uint32_t value;
    __sync_synchronize();
    value = base[byte_offset / sizeof(uint32_t)];
    __sync_synchronize();
    return value;
}

static void mmio_write32(volatile uint32_t *base, uint32_t byte_offset, uint32_t value)
{
    __sync_synchronize();
    base[byte_offset / sizeof(uint32_t)] = value;
    __sync_synchronize();
}

static int map_registers(struct cbf_mmio *io)
{
    memset(io, 0, sizeof(*io));
    io->fd = -1;
    io->fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (io->fd < 0) {
        perror("open /dev/mem (run with the board's required privilege)");
        return -1;
    }
    io->cbf_window = mmap(NULL, CBF20K_AXI_WINDOW_BYTES, PROT_READ | PROT_WRITE,
                          MAP_SHARED, io->fd, (off_t)CBF20K_CBF_WINDOW_PHYS);
    if (io->cbf_window == MAP_FAILED) {
        io->cbf_window = NULL;
        perror("mmap CBF AXI window");
        close(io->fd);
        io->fd = -1;
        return -1;
    }
    io->cfg_window = mmap(NULL, CBF20K_AXI_WINDOW_BYTES, PROT_READ | PROT_WRITE,
                          MAP_SHARED, io->fd, (off_t)CBF20K_CFG_WINDOW_PHYS);
    if (io->cfg_window == MAP_FAILED) {
        io->cfg_window = NULL;
        perror("mmap CFG AXI window");
        munmap(io->cbf_window, CBF20K_AXI_WINDOW_BYTES);
        close(io->fd);
        io->fd = -1;
        return -1;
    }
    io->cbf = (volatile uint32_t *)((volatile unsigned char *)io->cbf_window +
                                    CBF20K_HIGH_WINDOW_OFFSET);
    io->cfg = (volatile uint32_t *)((volatile unsigned char *)io->cfg_window +
                                    CBF20K_HIGH_WINDOW_OFFSET);
    return 0;
}

static void unmap_registers(struct cbf_mmio *io)
{
    if (io->cbf_window != NULL)
        munmap(io->cbf_window, CBF20K_AXI_WINDOW_BYTES);
    if (io->cfg_window != NULL)
        munmap(io->cfg_window, CBF20K_AXI_WINDOW_BYTES);
    if (io->fd >= 0)
        close(io->fd);
    memset(io, 0, sizeof(*io));
    io->fd = -1;
}

static int load_q29_mem(const char *path, int32_t words[CBF20K_BEAM_COUNT])
{
    FILE *fp = fopen(path, "r");
    char line[256];
    uint32_t count = 0;
    if (fp == NULL) {
        perror(path);
        return -1;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *p = line;
        char *end;
        unsigned long raw;
        int64_t signed_value;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (*p == '\0' || *p == '#' || (p[0] == '/' && p[1] == '/')) continue;
        errno = 0;
        raw = strtoul(p, &end, 16);
        if (errno != 0 || end == p || raw > UINT32_MAX) {
            fprintf(stderr, "%s: invalid 32-bit hex at row %u\n", path, count + 1);
            fclose(fp);
            return -1;
        }
        while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') ++end;
        if (*end != '\0' || count >= CBF20K_BEAM_COUNT) {
            fprintf(stderr, "%s: trailing data or more than 256 words\n", path);
            fclose(fp);
            return -1;
        }
        signed_value = (raw & UINT32_C(0x80000000))
                    ? (int64_t)raw - INT64_C(0x100000000)
                    : (int64_t)raw;
        words[count++] = (int32_t)signed_value;
    }
    if (ferror(fp)) {
        perror("read angle table");
        fclose(fp);
        return -1;
    }
    fclose(fp);
    if (count != CBF20K_BEAM_COUNT) {
        fprintf(stderr, "%s: expected 256 angles, got %u\n", path, count);
        return -1;
    }
    return 0;
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000) + (uint64_t)ts.tv_nsec / UINT64_C(1000000);
}

static void sleep_ms(unsigned int ms)
{
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000U);
    req.tv_nsec = (long)(ms % 1000U) * 1000000L;
    while (nanosleep(&req, &req) != 0 && errno == EINTR) { }
}

/* Configure only the 20 kHz frame-count contract. INPUT_BASE / FRAME_ID and
 * START remain owned by the application's existing frame-launch code. */
static int configure_20k_counts(struct cbf_mmio *io, uint32_t interval)
{
    uint32_t status = mmio_read32(io->cbf, CBF20K_REG_STATUS);
    if (status & CBF20K_STATUS_BUSY) {
        fprintf(stderr, "cannot change 20 kHz frame config while CBF is busy\n");
        return -1;
    }
    mmio_write32(io->cbf, CBF20K_REG_IQ_POINTS, CBF20K_RAW_SNAPSHOTS);
    mmio_write32(io->cbf, CBF20K_REG_INPUT_BYTES, CBF20K_RAW_INPUT_BYTES);
    mmio_write32(io->cbf, CBF20K_REG_ROLL_INTERVAL, interval);
    if (mmio_read32(io->cbf, CBF20K_REG_IQ_POINTS) != CBF20K_RAW_SNAPSHOTS ||
        mmio_read32(io->cbf, CBF20K_REG_INPUT_BYTES) != CBF20K_RAW_INPUT_BYTES ||
        mmio_read32(io->cbf, CBF20K_REG_ROLL_INTERVAL) != interval) {
        fprintf(stderr, "20 kHz config readback mismatch\n");
        return -1;
    }
    return 0;
}

static int verify_table_words(struct cbf_mmio *io, uint32_t readback_offset,
                              const int32_t words[CBF20K_BEAM_COUNT])
{
    uint32_t i;
    for (i = 0; i < CBF20K_BEAM_COUNT; ++i) {
        uint32_t got;
        mmio_write32(io->cbf, CBF20K_REG_ANGLE_INDEX, i);
        got = mmio_read32(io->cbf, readback_offset);
        if (got != (uint32_t)words[i]) {
            fprintf(stderr, "angle[%u] mismatch: got=%08" PRIX32 " expected=%08" PRIX32 "\n",
                    i, got, (uint32_t)words[i]);
            return -1;
        }
    }
    return 0;
}

/* target_source=0: initial table; CBF must be idle and this must complete
 * before START. target_source>0: live update at the next accepted cadence
 * boundary; target/interval must use the hardware's effective/source index. */
static int write_final_angle_table(struct cbf_mmio *io,
                                   const int32_t words[CBF20K_BEAM_COUNT],
                                   uint32_t expected_build_id,
                                   uint32_t target_source,
                                   uint32_t version,
                                   uint32_t expected_interval,
                                   unsigned int timeout_ms)
{
    uint32_t status = mmio_read32(io->cbf, CBF20K_REG_STATUS);
    uint32_t build = mmio_read32(io->cbf, CBF20K_REG_BUILD_ID);
    uint32_t table_status = mmio_read32(io->cbf, CBF20K_REG_ANGLE_TABLE_STATUS);
    uint32_t active_source = mmio_read32(io->cbf, CBF20K_REG_ANGLE_ACTIVE_SRC);
    uint32_t active_version = mmio_read32(io->cbf, CBF20K_REG_ANGLE_ACTIVE_VER);
    uint32_t current_snapshot = mmio_read32(io->cbf, CBF20K_REG_CURRENT_SNAPSHOT);
    uint32_t history = mmio_read32(io->cbf, CBF20K_REG_HISTORY_DELAY);
    uint32_t current_source = current_snapshot > history ? current_snapshot - history : 0;
    uint32_t cadence = mmio_read32(io->cbf, CBF20K_REG_ROLL_INTERVAL_ACT);
    uint32_t i;
    uint64_t deadline;

    /* Hard gate before the first write: BUILD_ID / state / sticky errors. */
    if (build != expected_build_id) {
        fprintf(stderr, "BUILD_ID mismatch: got=0x%08" PRIX32 " expected=0x%08" PRIX32 "\n",
                build, expected_build_id);
        return -1;
    }
    if (mmio_read32(io->cbf, CBF20K_REG_ERROR_STATUS) != 0) {
        fprintf(stderr, "CBF ERROR_STATUS is nonzero; stop and diagnose before writing\n");
        return -1;
    }
    if ((target_source == 0 && (status & CBF20K_STATUS_BUSY)) ||
        (target_source != 0 && !(status & CBF20K_STATUS_BUSY))) {
        fprintf(stderr, "target=0 requires idle CBF; live target requires running CBF\n");
        return -1;
    }
    if (table_status & CBF20K_TABLE_COMMIT_PENDING) {
        fprintf(stderr, "an angle-table commit is already pending; do not overwrite/replay\n");
        return -1;
    }
    if (table_status & CBF20K_TABLE_ERROR_MASK) {
        fprintf(stderr, "ANGLE_TABLE_STATUS error=0x%08" PRIX32
                        " code=%" PRIu32 "; inspect, then clear detail flags with CMD=4\n",
                table_status, (table_status >> 8) & 0xFFU);
        return -1;
    }
    if (version == 0 || version <= active_version) {
        fprintf(stderr, "version must be nonzero and greater than active version (%" PRIu32 ")\n",
                active_version);
        return -1;
    }
    if (!(table_status & CBF20K_TABLE_SHADOW_WRITABLE)) {
        fprintf(stderr, "shadow table is not writable\n");
        return -1;
    }
    if (target_source == 0) {
        if (expected_interval == 0) {
            fprintf(stderr, "initial 20 kHz config requires a nonzero roll interval\n");
            return -1;
        }
    } else {
        uint64_t expected_target;
        if (!(table_status & CBF20K_TABLE_ACTIVE_VALID) ||
            !(mmio_read32(io->cbf, CBF20K_REG_ANGLE_SOURCE_MODE) & 1U)) {
            fprintf(stderr, "live update requires an active table and PS final-angle mode\n");
            return -1;
        }
        if (cadence == 0) cadence = mmio_read32(io->cbf, CBF20K_REG_ROLL_INTERVAL);
        if (cadence != expected_interval) {
            fprintf(stderr, "cadence mismatch: hardware=%" PRIu32 " caller=%" PRIu32 "\n",
                    cadence, expected_interval);
            return -1;
        }
        expected_target = (uint64_t)active_source + cadence;
        if (expected_target > UINT32_MAX || target_source != (uint32_t)expected_target) {
            fprintf(stderr, "target must be ACTIVE_SOURCE + cadence = %" PRIu64 " (got %" PRIu32 ")\n",
                    expected_target, target_source);
            return -1;
        }
        if (target_source <= current_source) {
            fprintf(stderr, "target is already reached/passed: target=%" PRIu32 " current_source=%" PRIu32 "\n",
                    target_source, current_source);
            return -1;
        }
    }

    /* Enter PS-final-angle mode only while idle; final table values already
     * include PS-side angle/roll selection, so effective PL roll is exactly 0. */
    if (target_source == 0 &&
        !(mmio_read32(io->cbf, CBF20K_REG_ANGLE_SOURCE_MODE) & 1U)) {
        mmio_write32(io->cbf, CBF20K_REG_ANGLE_SOURCE_MODE, CBF20K_ANGLE_SOURCE_PS_FINAL);
        if (!(mmio_read32(io->cbf, CBF20K_REG_ANGLE_SOURCE_MODE) & 1U)) {
            fprintf(stderr, "failed to select PS final-angle mode\n");
            return -1;
        }
    }
    mmio_write32(io->cbf, CBF20K_REG_ROLL_SIGN, 0);
    mmio_write32(io->cfg, CBF20K_CFG_REG_ROLL_Q29, 0);
    mmio_write32(io->cfg, CBF20K_CFG_REG_ROLL_SOURCE, target_source);

    mmio_write32(io->cbf, CBF20K_REG_ANGLE_TARGET, target_source);
    mmio_write32(io->cbf, CBF20K_REG_ANGLE_VERSION, version);
    mmio_write32(io->cbf, CBF20K_REG_ANGLE_INDEX, 0);
    for (i = 0; i < CBF20K_BEAM_COUNT; ++i)
        mmio_write32(io->cbf, CBF20K_REG_ANGLE_TABLE_DATA, (uint32_t)words[i]);

    /* Verify every shadow word before the one-shot commit. */
    if (verify_table_words(io, CBF20K_REG_ANGLE_SHADOW_RDBK, words) != 0)
        return -1;
    if (mmio_read32(io->cbf, CBF20K_REG_ERROR_STATUS) != 0) {
        fprintf(stderr, "CBF error appeared during shadow write/readback; commit withheld\n");
        return -1;
    }

    /* Commit is W1P. Never retry this write after a timeout; first inspect ACK/status. */
    mmio_write32(io->cbf, CBF20K_REG_ANGLE_TABLE_CMD, CBF20K_TABLE_CMD_COMMIT);
    deadline = monotonic_ms() + timeout_ms;
    for (;;) {
        uint32_t ts = mmio_read32(io->cbf, CBF20K_REG_ANGLE_TABLE_STATUS);
        uint32_t src = mmio_read32(io->cbf, CBF20K_REG_ANGLE_ACTIVE_SRC);
        uint32_t ver = mmio_read32(io->cbf, CBF20K_REG_ANGLE_ACTIVE_VER);
        if (ts & CBF20K_TABLE_ERROR_MASK) {
            fprintf(stderr, "table commit rejected: status=0x%08" PRIX32
                            " code=%" PRIu32 "\n", ts, (ts >> 8) & 0xFFU);
            return -1;
        }
        if (mmio_read32(io->cbf, CBF20K_REG_ERROR_STATUS) != 0) {
            fprintf(stderr, "CBF ERROR_STATUS became nonzero during commit\n");
            return -1;
        }
        if (src == target_source && ver == version && (ts & CBF20K_TABLE_PARAMS_READY))
            break;
        if (monotonic_ms() >= deadline) {
            fprintf(stderr, "table activation timeout: target=%" PRIu32 " version=%" PRIu32
                            " active=%" PRIu32 "/%" PRIu32 " status=0x%08" PRIX32
                            "; do not replay COMMIT\n", target_source, version, src, ver, ts);
            return -1;
        }
        sleep_ms(1);
    }

    /* Initial table is committed while idle: safely verify the active BRAM too.
     * For live updates the full shadow readback above plus active source/version
     * acknowledgement avoids extra PS reads of the active bank during streaming. */
    if (target_source == 0 &&
        verify_table_words(io, CBF20K_REG_ANGLE_READBACK, words) != 0)
        return -1;

    printf("ANGLE_TABLE_PASS target=%" PRIu32 " version=%" PRIu32 " words=256 status=0x%08"
           PRIX32 "\n", target_source, version,
           mmio_read32(io->cbf, CBF20K_REG_ANGLE_TABLE_STATUS));
    return 0;
}

static int parse_u32(const char *text, uint32_t *out)
{
    char *end;
    unsigned long long value;
    errno = 0;
    value = strtoull(text, &end, 0);
    if (errno != 0 || end == text || *end != '\0' || value > UINT32_MAX) return -1;
    *out = (uint32_t)value;
    return 0;
}

int main(int argc, char **argv)
{
    struct cbf_mmio io;
    int32_t angles[CBF20K_BEAM_COUNT];
    uint32_t build_id, target, version, interval;
    int rc = EXIT_FAILURE;
    if (argc != 6 || parse_u32(argv[2], &build_id) || parse_u32(argv[3], &target) ||
        parse_u32(argv[4], &version) || parse_u32(argv[5], &interval)) {
        fprintf(stderr, "usage: %s ANGLES_Q29.mem EXPECTED_BUILD_ID TARGET_SOURCE VERSION ROLL_INTERVAL\n"
                        "example initial: %s reference_production_angles_0x139_q29.mem 0x139 0 1 100\n",
                argv[0], argv[0]);
        return EXIT_FAILURE;
    }
    if (load_q29_mem(argv[1], angles) != 0 || map_registers(&io) != 0)
        return EXIT_FAILURE;

    if (mmio_read32(io.cbf, CBF20K_REG_BUILD_ID) != build_id) {
        fprintf(stderr, "BUILD_ID mismatch before writes: hardware=0x%08" PRIX32
                        " requested=0x%08" PRIX32 "\n",
                mmio_read32(io.cbf, CBF20K_REG_BUILD_ID), build_id);
        goto done;
    }
    if (target == 0) {
        if (configure_20k_counts(&io, interval) != 0) goto done;
        printf("20K_CONFIG raw_points=%u raw_bytes=%u effective_points=%u interval=%u\n",
               CBF20K_RAW_SNAPSHOTS, CBF20K_RAW_INPUT_BYTES,
               CBF20K_EFFECTIVE_SNAPSHOTS, interval);
    }
    if (write_final_angle_table(&io, angles, build_id, target, version,
                                interval, 5000) == 0)
        rc = EXIT_SUCCESS;
done:
    unmap_registers(&io);
    return rc;
}
