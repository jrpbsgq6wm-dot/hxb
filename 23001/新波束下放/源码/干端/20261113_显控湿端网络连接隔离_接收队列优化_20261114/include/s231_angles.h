#ifndef S231_ANGLES_H
#define S231_ANGLES_H

/* PL角度表与DSP波束角度数组都固定为256项。 */
#define S231_ANGLE_BEAMS 256U

/* 只保存本次计算需要的显控参数，调用方须在配置锁内生成该快照。 */
typedef struct
{
    unsigned int beam_num; /* 显控Beam_Num。 */
    unsigned char beam_type; /* 显控Beam_Type：0等角，非0等距。 */
    unsigned char roll_stability; /* 显控Roll_stability：0关，1开。 */
    float start_angle_deg; /* 显控Start_Angle，单位度。 */
    float finish_angle_deg; /* 显控Finish_Angle，单位度。 */
} S231_ANGLE_CONFIG;

/* IsometricMode的缓存：四个划分参数不变时复用同一张基础角度表。 */
typedef struct
{
    int valid; /* 非零表示基础角度已成功计算。 */
    S231_ANGLE_CONFIG config; /* 上次使用的波束划分参数。 */
    float open_angle_deg; /* 扇区开角的绝对值，单位度。 */
    float doa_control_rad[S231_ANGLE_BEAMS]; /* 基础角度，单位弧度。 */
} S231_ANGLE_STATE;

/* PreParaSet所需的两张结果表；两者均为float弧度，不是Q3.29。 */
typedef struct
{
    float doa2array_rad[S231_ANGLE_BEAMS]; /* 下一帧提交给PL的逐束角度。 */
    float doa2horizon_rad[S231_ANGLE_BEAMS]; /* 下一帧写入Frame扩展区的逐束角度。 */
} S231_ANGLE_RESULT;

/*
 * 第一步：根据当前显控配置生成或复用DOAControl[256]基础角度表。
 * 该接口只处理角度划分，不读取TOA、不读取Frame姿态，也不生成最终双表。
 */
int S231_PrepareBeamDoaControl(S231_ANGLE_STATE *state,
                               const S231_ANGLE_CONFIG *config);

/*
 * 第二步：按照DSP原始ippsAdd_32f/ippSub_32f的参数顺序组合两张最终角度表。
 * real_roll_deg为PS根据TOA和Frame姿态计算得到的256个度值；输出仍为弧度float。
 */
int S231_CombineBeamDoaTables(const S231_ANGLE_STATE *state,
                              const S231_ANGLE_CONFIG *config,
                              const float real_roll_deg[S231_ANGLE_BEAMS],
                              S231_ANGLE_RESULT *result);

/* 兼容旧调用点：依次执行“生成DOAControl”和“组合最终双表”。 */
int S231_PreParaSetAngles(S231_ANGLE_STATE *state,
                         const S231_ANGLE_CONFIG *config,
                         const float real_roll_deg[S231_ANGLE_BEAMS],
                         S231_ANGLE_RESULT *result);

#endif
