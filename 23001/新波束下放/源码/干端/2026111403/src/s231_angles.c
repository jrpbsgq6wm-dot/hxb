#include "s231_angles.h"

#include <math.h> /* tanf、atanf、fabsf、isfinite用于波束角度计算和输入校验。 */
#include <string.h> /* memcpy用于在配置未变化时复用完整的基础角度表。 */

#define S231_DEG_TO_RAD 0.017453292519943295f /* 将显控角度和PS计算的Roll从度转换为弧度。 */

/*
 * 只移植DSP IsometricMode()生成DOAControl的部分；不清除PS已有的TOA历史。
 * DSP原始代码直接使用：fA_st=显控Start_Angle，fA_ed=显控Finish_Angle。
 * 因此数组索引0对应Start_Angle，索引255对应Finish_Angle。
 */
static int S231_IsometricMode(S231_ANGLE_STATE *state, const S231_ANGLE_CONFIG *config)
{
    float next[S231_ANGLE_BEAMS]; /* 先在局部数组完成计算和校验，失败时不破坏旧表。 */
    float start_rad; /* DSP fA_st对应的起始角，单位弧度。 */
    float end_rad; /* DSP fA_ed对应的终止角，单位弧度。 */
    float step; /* 等角时为弧度步长，等距时为单位深度的横向步长。 */
    unsigned int i; /* 当前波束的索引。 */

    if ((state == NULL) || (config == NULL) ||
        (config->beam_num != S231_ANGLE_BEAMS) ||
        !isfinite(config->start_angle_deg) ||
        !isfinite(config->finish_angle_deg)) /* PL接口固定256项，角度也必须是有限数。 */
    {
        return -1; /* 配置不合法时保持已有基础角度。 */
    }

    if ((state->valid != 0) &&
        (state->config.beam_num == config->beam_num) &&
        (state->config.beam_type == config->beam_type) &&
        (state->config.start_angle_deg == config->start_angle_deg) &&
        (state->config.finish_angle_deg == config->finish_angle_deg)) /* 四个划分参数未变时不重复计算。 */
    {
        return 0; /* 下方组合DOA时直接使用上次的doa_control_rad。 */
    }

    start_rad = config->start_angle_deg * S231_DEG_TO_RAD; /* 对应DSP的fBeamAngleS=fA_st。 */
    end_rad = config->finish_angle_deg * S231_DEG_TO_RAD; /* 对应DSP的fBeamAngleE=fA_ed。 */

    if (config->beam_type == 0U) /* 等角模式：每束取对应角度区间的中心。 */
    {
        step = (end_rad - start_rad) / (float)S231_ANGLE_BEAMS; /* 保留起止方向，不取绝对值。 */
        for (i = 0U; i < S231_ANGLE_BEAMS; ++i) /* 生成256个基础角度。 */
        {
            next[i] = start_rad + step * ((float)i + 0.5f); /* 输出单位始终为弧度。 */
        }
    }
    else /* 等距模式：在单位深度平面上等分横向位置，再反算角度。 */
    {
        float x_start; /* 单位深度下起始角对应的横向位置。 */
        float x_end; /* 单位深度下终止角对应的横向位置。 */

        if ((fabsf(config->start_angle_deg) >= 90.0f) ||
            (fabsf(config->finish_angle_deg) >= 90.0f)) /* 避免tan在正负90度附近无定义。 */
        {
            return -1; /* 等距模式无法处理跨越切线奇点的角度配置。 */
        }

        x_start = tanf(start_rad); /* 单位深度为1，横向位置即tan(起始角)。 */
        x_end = tanf(end_rad); /* 取结束角在同一平面的横向位置。 */
        step = fabsf(x_end - x_start) / (float)S231_ANGLE_BEAMS; /* 与DSP fAcrossDistance=fabs(tan(E)-tan(S))一致。 */
        for (i = 0U; i < S231_ANGLE_BEAMS; ++i) /* 将每个横向区间中心反算为波束角。 */
        {
            next[i] = atanf(x_start + step * ((float)i + 0.5f)); /* 输出单位为弧度。 */
        }
    }

    for (i = 0U; i < S231_ANGLE_BEAMS; ++i) /* 提交缓存前检查整张表。 */
    {
        if (!isfinite(next[i])) /* 非有限角度不能进入后续PL Q3.29编码。 */
        {
            return -1; /* 保留上一次有效缓存。 */
        }
    }

    memcpy(state->doa_control_rad, next, sizeof(next)); /* 一次更新完整的256个基础角度。 */
    state->config = *config; /* 保存四个划分参数，供下一帧判断是否重算。 */
    state->open_angle_deg = fabsf(config->start_angle_deg - config->finish_angle_deg); /* 保留DSP fOpenAngle的角度制绝对值。 */
    state->valid = 1; /* 完整基础表校验通过后才标记有效。 */
    return 0; /* DOAControl构造成功。 */
}

/* 生成或复用当前显控配置对应的DOAControl[256]基础角度表。 */
int S231_PrepareBeamDoaControl(S231_ANGLE_STATE *state,
                               const S231_ANGLE_CONFIG *config)
{
    /* IsometricMode内部会在配置不变时复用缓存，在配置变化时重算完整256项。 */
    return S231_IsometricMode(state, config);
}

/*
 * 函数名称：S231_CombineBeamDoaTables
 * 功能说明：
 *   对应DSP PreParaSet()中生成DOA2Array和DOA2Horizon的部分。
 *   dry_to_upper()已经根据NREAD中的TOA和Frame姿态数据计算出
 *   real_roll_deg[]，本函数只负责将256项基础DOAControl与逐束
 *   RealRoll组合成DOA2Array和DOA2Horizon。
 *
 * 固定约定：
 *   1. PL角度寄存器和Frame角度区固定使用256项；
 *   2. 输入 real_roll_deg 至少包含前256项；
 *   3. 输出单位为float弧度，尚未转换为Q3.29；
 *   4. 两张表在本地临时变量中完整计算，全部通过校验后才返回。
 *
 * Roll_stability对应DSP原始代码的实际运算：
 *   - 1：DOA2Horizon = DOAControl；
 *        DOA2Array   = DOA2Horizon + RealRoll；
 *   - 0：DOA2Array   = DOAControl；
 *        DOA2Horizon = RealRoll - DOA2Array。
 *
 * 注意：
 *   原始DSP代码的ippsSub_32f(pfRealRoll, DOA2Array, DOA2Horizon, N)
 *   明确表示“第一个输入减第二个输入”，因此稳定关闭时必须保持
 *   RealRoll - DOA2Array的顺序。
 */
int S231_CombineBeamDoaTables(const S231_ANGLE_STATE *state,
                              const S231_ANGLE_CONFIG *config,
                              const float real_roll_deg[S231_ANGLE_BEAMS],
                              S231_ANGLE_RESULT *result)
{
    S231_ANGLE_RESULT next; /* 先在本地形成完整双表，失败时不发布半张结果。 */
    unsigned int i; /* 波束索引。 */

    if ((state == NULL) || (config == NULL) || (real_roll_deg == NULL) ||
        (state->valid == 0) || (result == NULL) || (config->roll_stability > 1U)) /* 必须先成功生成DOAControl。 */
    {
        return -1; /* 拒绝无效参数或未准备好的基础表。 */
    }

    if ((state->config.beam_num != config->beam_num) ||
        (state->config.beam_type != config->beam_type) ||
        (state->config.start_angle_deg != config->start_angle_deg) ||
        (state->config.finish_angle_deg != config->finish_angle_deg)) /* 防止基础表与当前配置错配。 */
    {
        return -1; /* 调用者应先重新生成DOAControl。 */
    }

    for (i = 0U; i < S231_ANGLE_BEAMS; ++i) /* 每束独立进行横摇稳定计算。 */
    {
        float base_rad = state->doa_control_rad[i]; /* 取本束基础角度，单位弧度。 */
        float roll_rad; /* 取本束TOA同步横摇并转换为弧度。 */

        if (!isfinite(real_roll_deg[i])) /* 异常Roll不能传入PL角度表或Frame。 */
        {
            return -1; /* 保留调用者的上一份双表。 */
        }
        roll_rad = real_roll_deg[i] * S231_DEG_TO_RAD; /* 当前PS的Roll结果按度解释，统一为弧度。 */

        if (config->roll_stability == 1U) /* DSP稳定开启：Horizon保持基础角，Array加上逐束横摇。 */
        {
            next.doa2horizon_rad[i] = base_rad; /* 对应DSP：DOA2Horizon[i] = DOAControl[i]。 */
            next.doa2array_rad[i] = base_rad + roll_rad; /* 对应DSP ippsAdd：DOA2Array[i] = Horizon[i] + RealRoll[i]。 */
        }
        else /* DSP稳定关闭：Array保持基础角，Horizon按原始减法顺序计算。 */
        {
            next.doa2array_rad[i] = base_rad; /* 对应DSP：DOA2Array[i] = DOAControl[i]。 */
            next.doa2horizon_rad[i] = roll_rad - base_rad; /* 对应DSP ippsSub：DOA2Horizon[i] = RealRoll[i] - DOA2Array[i]。 */
        }

        if (!isfinite(next.doa2array_rad[i]) || !isfinite(next.doa2horizon_rad[i])) /* 检查加减运算结果。 */
        {
            return -1; /* 不允许发布NaN或无穷大的角度。 */
        }
    }

    *result = next; /* 两张256项弧度表同时完成后，再一次交给调用方发布。 */
    return 0; /* PreParaSet需要的两张DOA表已经构造完毕。 */
}

/* 兼容旧调用点：严格按“基础表准备 -> 最终双表组合”的顺序执行。 */
int S231_PreParaSetAngles(S231_ANGLE_STATE *state,
                         const S231_ANGLE_CONFIG *config,
                         const float real_roll_deg[S231_ANGLE_BEAMS],
                         S231_ANGLE_RESULT *result)
{
    /* 先生成DOAControl，再按照DSP原始加减顺序组合最终两张表。 */
    if (S231_PrepareBeamDoaControl(state, config) != 0)
    {
        return -1;
    }
    return S231_CombineBeamDoaTables(state, config, real_roll_deg, result);
}
