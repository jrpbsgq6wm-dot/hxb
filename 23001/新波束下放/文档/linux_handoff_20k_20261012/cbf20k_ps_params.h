#ifndef CBF20K_PS_PARAMS_H
#define CBF20K_PS_PARAMS_H

#include <stdint.h>

/* PS7 AXI windows from design_1.bd. The CBF register block is in the high
 * 0x400 window, not at the low-window address 0x43C00000 itself. */
#define CBF20K_CBF_WINDOW_PHYS       UINT64_C(0x43C00000)
#define CBF20K_CFG_WINDOW_PHYS       UINT64_C(0x43C10000)
#define CBF20K_AXI_WINDOW_BYTES      UINT32_C(0x00010000)
#define CBF20K_HIGH_WINDOW_OFFSET    UINT32_C(0x00000400)
#define CBF20K_CBF_BASE_PHYS         UINT64_C(0x43C00400)
#define CBF20K_CFG_BASE_PHYS         UINT64_C(0x43C10400)

/* CBF register offsets are byte offsets from CBF20K_CBF_BASE_PHYS. */
#define CBF20K_REG_MAGIC             UINT32_C(0x000)
#define CBF20K_REG_VERSION            UINT32_C(0x004)
#define CBF20K_REG_BUILD_ID           UINT32_C(0x008)
#define CBF20K_REG_CONTROL            UINT32_C(0x00C)
#define CBF20K_REG_STATUS             UINT32_C(0x010)
#define CBF20K_REG_IQ_POINTS          UINT32_C(0x014) /* raw 40 kHz snapshots */
#define CBF20K_REG_ROLL_INTERVAL      UINT32_C(0x018) /* CBF effective/source cadence */
#define CBF20K_REG_HISTORY_DELAY      UINT32_C(0x01C) /* read only */
#define CBF20K_REG_INPUT_BASE         UINT32_C(0x020)
#define CBF20K_REG_INPUT_BYTES        UINT32_C(0x024) /* raw IQ bytes */
#define CBF20K_REG_INPUT_FORMAT       UINT32_C(0x02C)
#define CBF20K_REG_OUTPUT_VALID_SNAPS UINT32_C(0x030) /* read only */
#define CBF20K_REG_OUTPUT_VALID_BYTES UINT32_C(0x034) /* read only */
#define CBF20K_REG_ERROR_STATUS       UINT32_C(0x038)
#define CBF20K_REG_CURRENT_SNAPSHOT   UINT32_C(0x03C)
#define CBF20K_REG_ROLL_SIGN          UINT32_C(0x06C)

/* Legacy single-entry angle interface. Do not use this for a complete PS table. */
#define CBF20K_REG_ANGLE_INDEX        UINT32_C(0x100)
#define CBF20K_REG_ANGLE_Q29          UINT32_C(0x104)
#define CBF20K_REG_ANGLE_COMMAND      UINT32_C(0x108)
#define CBF20K_REG_ANGLE_READBACK     UINT32_C(0x10C)

/* PS final-angle, shadow-bank, whole-table interface. */
#define CBF20K_REG_ANGLE_TARGET       UINT32_C(0x140)
#define CBF20K_REG_ANGLE_VERSION      UINT32_C(0x144)
#define CBF20K_REG_ANGLE_TABLE_CMD    UINT32_C(0x148)
#define CBF20K_REG_ANGLE_TABLE_STATUS UINT32_C(0x14C)
#define CBF20K_REG_ANGLE_ACTIVE_VER   UINT32_C(0x150)
#define CBF20K_REG_ANGLE_ACTIVE_SRC   UINT32_C(0x154)
#define CBF20K_REG_ANGLE_SOURCE_MODE  UINT32_C(0x158)
#define CBF20K_REG_ANGLE_SHADOW_RDBK  UINT32_C(0x15C)
#define CBF20K_REG_ANGLE_TABLE_DATA   UINT32_C(0x160)
#define CBF20K_REG_ROLL_INTERVAL_ACT  UINT32_C(0x164) /* read only */
#define CBF20K_REG_ANGLE_WR_ERR       UINT32_C(0x168) /* write-width gate diagnostics */
#define CBF20K_WR_ERR_REJECT_SEEN     (UINT32_C(1) << 0)
#define CBF20K_WR_ERR_ZERO_STROBE     (UINT32_C(1) << 1)
#define CBF20K_WR_ERR_COUNT_SHIFT     8U
#define CBF20K_WR_ERR_COUNT_MASK      UINT32_C(0xFFFFFF00) /* saturating 24-bit count */

/* W2/CFG window registers; byte offsets from CBF20K_CFG_BASE_PHYS. */
#define CBF20K_CFG_REG_ROLL_Q29       UINT32_C(0x044)
#define CBF20K_CFG_REG_ROLL_SOURCE    UINT32_C(0x048)
#define CBF20K_CFG_REG_ROLL_PUSH      UINT32_C(0x04C) /* legacy; final-angle mode must not pulse */

#define CBF20K_STATUS_BUSY            (UINT32_C(1) << 0)
#define CBF20K_ANGLE_SOURCE_PS_FINAL  UINT32_C(1)

#define CBF20K_TABLE_ACTIVE_VALID     (UINT32_C(1) << 0)
#define CBF20K_TABLE_SHADOW_WRITABLE  (UINT32_C(1) << 1)
#define CBF20K_TABLE_COMMIT_PENDING   (UINT32_C(1) << 2)
#define CBF20K_TABLE_PARAMS_READY     (UINT32_C(1) << 3)
#define CBF20K_TABLE_LATE             (UINT32_C(1) << 4)
#define CBF20K_TABLE_INCOMPLETE       (UINT32_C(1) << 5)
#define CBF20K_TABLE_BAD_TARGET       (UINT32_C(1) << 6)
#define CBF20K_TABLE_CMD_REJECTED     (UINT32_C(1) << 7)
#define CBF20K_TABLE_ERROR_MASK       (CBF20K_TABLE_LATE | CBF20K_TABLE_INCOMPLETE | \
                                       CBF20K_TABLE_BAD_TARGET | CBF20K_TABLE_CMD_REJECTED)

#define CBF20K_TABLE_CMD_COMMIT       (UINT32_C(1) << 0) /* W1P; exactly once */
#define CBF20K_TABLE_CMD_ABORT        (UINT32_C(1) << 1) /* W1P; pre-commit only */
#define CBF20K_TABLE_CMD_CLEAR_ERRORS (UINT32_C(1) << 2) /* W1P; angle-table detail flags */

/* 20 kHz mode is decimated inside PL: Linux still supplies the 40 kHz raw frame. */
#define CBF20K_RAW_IQ_HZ              UINT32_C(40000)
#define CBF20K_EFFECTIVE_IQ_HZ        UINT32_C(20000)
#define CBF20K_RAW_SNAPSHOTS          UINT32_C(2666)
#define CBF20K_EFFECTIVE_SNAPSHOTS    UINT32_C(1333)
#define CBF20K_RAW_SNAPSHOT_BYTES     UINT32_C(832)
#define CBF20K_RAW_INPUT_BYTES        UINT32_C(2218112)
#define CBF20K_HISTORY_DELAY          UINT32_C(10)
#define CBF20K_VALID_OUTPUT_SNAPSHOTS UINT32_C(1323)
#define CBF20K_BEAM_COUNT             UINT32_C(256)
#define CBF20K_RECORD_COUNT            UINT32_C(338688)
#define CBF20K_DEFAULT_INTERVAL_20K   UINT32_C(100) /* nominal 200 raw points / 5 ms */
#define CBF20K_Q29_SCALE              536870912.0 /* 2^29; radians */

#endif /* CBF20K_PS_PARAMS_H */
