#include "beam.h"
#include <limits.h>

#define WORDS (SIZE_OF_ONE_PING_SENSOR / sizeof(int))
#define MAGIC 0xddddddddU
static int slots[5][100][WORDS];
static int failures;

static void record(int sensor, unsigned slot, unsigned int frame, unsigned int ms, int valid)
{
    slots[sensor][slot][0] = valid ? MAGIC : 0;
    slots[sensor][slot][1] = frame;
    slots[sensor][slot][2] = ms / 1000U;
    slots[sensor][slot][3] = (ms % 1000U) * 100000U;
    slots[sensor][slot][63] = 0x1100 + (int)slot;
}

static unsigned int read_word(const unsigned char *src)
{
    unsigned int word;
    memcpy(&word, src, sizeof(word));
    return word;
}

static void check(const char *name, int stream, unsigned int ping, const int *accepted, unsigned int n)
{
    unsigned int lead = 2 * SIZE_OF_ONE_PING_SENSOR;
    unsigned int base = stream ? 0 : SONAR_DATA_OFFSET + 12;
    unsigned int count_offset = base + SIZE_OF_SENSOR_FIRST + 2 * SIZE_OF_LONG + lead;
    const unsigned char *out = ddr_sonar_data + count_offset + SIZE_OF_LONG;
    unsigned int i, count, last_ms = 0;
    int rollback = 0, valid;
    ptr_fpga_frame_first->FrameNumber = ping;
    ptr_send_to_upper_package_first->SonarDataLength = 12;
    memset(ddr_sonar_data, 0x5a, 28000);
    /* 使用生产组包函数，同时验证姿态条数、字节内容、后续 SVT 位置和段长度。 */
    if (stream)
        copy_sensor_data_from_pingpang_buf_streaming(slots[0][0], slots[1][0], slots[2][0], slots[3][0], slots[4][0]);
    else
        copy_sensor_data_from_pingpang_buf(slots[0][0], slots[1][0], slots[2][0], slots[3][0], slots[4][0]);
    count = read_word(ddr_sonar_data + count_offset);
    valid = count == n && sensor4_num == (int)n &&
        (read_word(ddr_sonar_data + base) == SIZE_OF_SENSOR_WITHOUT_SENSOR_DATA + (n + 3) * SIZE_OF_ONE_PING_SENSOR) &&
        (read_word(out + n * SIZE_OF_ONE_PING_SENSOR) == 1) &&
        !memcmp(out + n * SIZE_OF_ONE_PING_SENSOR + SIZE_OF_LONG, slots[4][0], SIZE_OF_ONE_PING_SENSOR);
    for (i = 0; i < count && i < 100; ++i) {
        const unsigned char *rec = out + i * SIZE_OF_ONE_PING_SENSOR;
        unsigned int ms = 1000U * read_word(rec+8) + read_word(rec+12) / 100000U;
        if (i && ms < last_ms) {
            if (!rollback) rollback = (int)ms - (int)last_ms;
        }
        last_ms = ms;
        if (i < n && memcmp(rec, slots[3][accepted[i]], SIZE_OF_ONE_PING_SENSOR)) valid = 0;
    }
    printf("%s path=%s %s: count=%u expected=%u first_rollback_ms=%d\n",
           valid && !rollback ? "PASS" : "FAIL", stream ? "8001" : "8000/8002/8003", name, count, n, rollback);
    failures += !valid || rollback;
}

static void init(unsigned int ping)
{
    memset(slots, 0, sizeof(slots));
    record(0, 0, ping - 1, 3000, 1);
    record(2, 0, ping - 1, 3000, 1);
    record(4, 0, ping - 1, 3000, 1);
}

int main(void)
{
    const int seven[] = {0,1,2,3,4,5,6};
    const int tail[] = {7,8,9};
    const int sparse[] = {0,1,2,3,4,5,6,10,11,12};
    const int at_end[] = {99};
    int stream, i;
    for (stream = 0; stream <= 1; ++stream) {
        init(121);
        for (i = 0; i < 7; ++i) record(3, i, 120, 2538067 + i * 10, 1);
        for (i = 7; i < 10; ++i) record(3, i, 118, 2537937 + (i-7) * 10, 1);
        check("normal_bank_reuse", stream, 121, seven, 7);
        for (i = 10; i < 13; ++i) record(3, i, 120, 2538137 + (i-10) * 10, 1);
        check("same_frame_after_stale_holes", stream, 121, sparse, 10);
        init(119);
        for (i = 0; i < 7; ++i) record(3, i, 120, 2538067 + i * 10, 1);
        for (i = 7; i < 10; ++i) record(3, i, 118, 2537937 + (i-7) * 10, 1);
        check("bank_ahead_of_header_by_two", stream, 119, tail, 3);
        init(121);
        record(3, 0, 120, 2000, 0);
        record(3, 1, 118, 2010, 1);
        record(3, 2, 122, 2020, 1);
        check("no_matching_motion", stream, 121, NULL, 0);
        init(0);
        record(3, 98, UINT_MAX, 3000, 0);
        record(3, 99, UINT_MAX, 3010, 1);
        check("last_slot_and_frame_wrap", stream, 0, at_end, 1);
    }
    return failures ? 1 : 0;
}
