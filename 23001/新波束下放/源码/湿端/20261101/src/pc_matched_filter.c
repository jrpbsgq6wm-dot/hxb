#define _POSIX_C_SOURCE 200809L   /* clock_gettime / CLOCK_MONOTONIC / nanosleep */
/*
 * pc_matched_filter.c —— PS 侧匹配滤波器系数生成
 *
 * 算法部分已与 golden/208/pc_h_q15.mem 逐字对齐（2048/2048，差值 0），
 * 该部分冻结，不要改动。
 *
 * 硬件访问全部通过 pc_init() 传入的虚拟地址；模块不持有固定物理地址、
 * 不做 mmap/munmap，映射生命周期由调用方的 UIO 层管理。
 *
 * 线程安全（评审 P0-1）：
 *   s_re/s_im 是模块级静态缓冲，gen_h_double_locked() 会改写它们。
 *   因此**整个事务（生成 + 等 idle + 写硬件）都在 g_pc_cfg_lock 内**，
 *   不是只锁硬件写入阶段。两个线程并发生成会互相把 s_re/s_im 冲掉。
 *
 *   为避免死锁，分层如下（评审建议的写法）：
 *       gen_h_double_locked()   调用者必须持锁
 *       gen_h_q15_locked()      调用者必须持锁
 *       pc_gen_h_q15()          自己加锁，内部调 locked 版本（供自检/外部用）
 *       pc_apply_config()       自己加锁，内部调 locked 版本
 */
#include "pc_matched_filter.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* 2048 点 double 复数数组，共 32 KB，放 BSS 不进栈；访问必须持 g_pc_cfg_lock */
static double s_re[PC_NFFT];
static double s_im[PC_NFFT];

/* 由 pc_init() 填入的映射地址；NULL 表示未初始化 */
static volatile uint32_t *g_pc_axil;
static volatile uint32_t *g_pc_bram;

/* 配置事务锁：保护 s_re/s_im 以及 H/flen/points 的原子提交 */
static pthread_mutex_t g_pc_cfg_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---------------- radix-2 DIT FFT（原地，无归一化，与 np.fft 一致） ---------------- */
static void fft_radix2(double *re, double *im, int n, int inverse)
{
    int i, j, k, len;

    for (i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            double tr = re[i]; re[i] = re[j]; re[j] = tr;
            double ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }

    for (len = 2; len <= n; len <<= 1) {
        double ang = 2.0 * M_PI / (double)len * (inverse ? 1.0 : -1.0);
        double wr = cos(ang);
        double wi = sin(ang);
        for (i = 0; i < n; i += len) {
            double cr = 1.0, ci = 0.0;
            for (k = 0; k < len / 2; k++) {
                int a = i + k;
                int b = i + k + len / 2;
                double xr = re[b] * cr - im[b] * ci;
                double xi = re[b] * ci + im[b] * cr;
                re[b] = re[a] - xr;
                im[b] = im[a] - xi;
                re[a] += xr;
                im[a] += xi;
                double ncr = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = ncr;
            }
        }
    }
}

/* ---------------- Q1.15 饱和（COEF_Q15_SCALE = 32768） ---------------- */
static int16_t sat_q15(double x)
{
    long v = (long)lround(x * 32768.0);   /* MATLAB: COEF_Q15_SCALE=32768 */
    if (v > 32767)  v = 32767;
    if (v < -32768) v = -32768;
    return (int16_t)v;
}

/* ---------------- 参数校验（不静默兜底） ---------------- */
static int check_args(uint32_t flen, double fs_hz, double bw_hz,
                      int chirp, int window)
{
    if (flen < PC_FLEN_MIN || flen > PC_FLEN_MAX) {
        return PC_ERR_ARG;
    }
    if (!(fs_hz > 0.0) || !(bw_hz > 0.0)) {   /* 同时挡掉 NaN */
        return PC_ERR_ARG;
    }
    /* 复基带 LFM 要求 BW < fs，否则跨 Nyquist 折叠 */
    if (bw_hz >= fs_hz) {
        return PC_ERR_ARG;
    }
    if (chirp != PC_CHIRP_UP && chirp != PC_CHIRP_DOWN) {
        return PC_ERR_ARG;
    }
    if (window != PC_WIN_RECT && window != PC_WIN_HAMMING) {
        return PC_ERR_ARG;
    }
    return PC_OK;
}

/* 生成 H（double）。调用者必须已持有 g_pc_cfg_lock。 */
static int gen_h_double_locked(uint32_t flen, double fs_hz, double bw_hz,
                               int chirp, int window)
{
    uint32_t n;
    double duration, k_rate, half_t;
    int rc;

    memset(s_re, 0, sizeof(s_re));
    memset(s_im, 0, sizeof(s_im));

    rc = check_args(flen, fs_hz, bw_hz, chirp, window);
    if (rc != PC_OK) {
        return rc;
    }

    duration = (double)flen / fs_hz;
    k_rate = (chirp == PC_CHIRP_DOWN ? -1.0 : 1.0) * bw_hz / duration;
    /* ʱ������У�ʹɨƵ��Χ�ϸ����� -bw/2 ~ +bw/2����Խ Nyquist��
     * ԭ�� t �� 0 ��ʼ���������� 0.5*bw*t �������������Ƶ� -bw/2��
     * up chirp ʱƵ���ܵ� -1.5*bw �������bw=20kHz ʱ -30kHz > Nyquist 20.12kHz����
     * ʵ����ǰ��һ���� 0.0067���޺� 0.9369�� */
    half_t = 0.5 * (double)(flen - 1) / fs_hz;

    for (n = 0; n < flen; n++) {
        double t = (double)n / fs_hz - half_t;
        double w, phase, tx_re, tx_im;
        uint32_t m;

        /* np.hamming(N) = 0.54 - 0.46*cos(2*pi*n/(N-1)) */
        if (window == PC_WIN_HAMMING) {
            if (flen == 1) {
                w = 1.0;
            } else {
                w = 0.54 - 0.46 * cos(2.0 * M_PI * (double)n / (double)(flen - 1));
            }
        } else {
            w = 1.0;
        }

        /*
         * MATLAB/Python 黄金都是 exp(-1j*2*pi*(...))，这个负号不能丢：
         *   tx       = exp(-j*phi)
         *   conj(tx) = exp(+j*phi)
         * 写成 exp(+j*phi) 相当于提前取了共轭，再 conj(reverse()) 之后
         * 不构成逆变换，FFT 频谱会整体错位（峰值从 bin 2 跑到 bin 1636）。
         */
        /* ��׼���� LFM��ֻ��ƽ��������� 0�� */
        phase  = -M_PI * k_rate * t * t;
        tx_re  = w * cos(phase);
        tx_im  = w * sin(phase);

        /* h[m] = conj(tx[flen-1-m]) / flen */
        m = flen - 1u - n;
        s_re[m] =  tx_re / (double)flen;
        s_im[m] = -tx_im / (double)flen;
    }

    fft_radix2(s_re, s_im, PC_NFFT, 0);
    return PC_OK;
}

/* 量化打包。调用者必须已持有 g_pc_cfg_lock。 */
static void pack_q15_locked(uint32_t *out)
{
    int i;
    for (i = 0; i < (int)PC_NFFT; i++) {
        int16_t q_re = sat_q15(s_re[i]);
        int16_t q_im = sat_q15(s_im[i]);
        out[i] = ((uint32_t)(uint16_t)q_im << 16) | (uint32_t)(uint16_t)q_re;
    }
}

/* 生成 + 打包。调用者必须已持有 g_pc_cfg_lock。 */
static int gen_h_q15_locked(uint32_t flen, double fs_hz, double bw_hz,
                            int chirp, int window, uint32_t *out)
{
    int rc = gen_h_double_locked(flen, fs_hz, bw_hz, chirp, window);
    if (rc != PC_OK) {
        return rc;
    }
    pack_q15_locked(out);
    return PC_OK;
}

/* ---------------- 时间辅助（CLOCK_MONOTONIC 真实 deadline） ---------------- */
static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void sleep_ms(int ms)
{
    struct timespec req;
    if (ms <= 0) {
        return;
    }
    req.tv_sec  = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&req, &req) != 0 && errno == EINTR) {
        /* 被信号打断就继续睡剩余时间 */
    }
}

/* ---------------- 公共接口 ---------------- */
int pc_init(void *axil_base, void *bram_base)
{
    pthread_mutex_lock(&g_pc_cfg_lock);
    if (axil_base == 0 || bram_base == 0) {
        g_pc_axil = 0;
        g_pc_bram = 0;
        pthread_mutex_unlock(&g_pc_cfg_lock);
        return PC_ERR_ARG;
    }
    g_pc_axil = (volatile uint32_t *)axil_base;
    g_pc_bram = (volatile uint32_t *)bram_base;
    pthread_mutex_unlock(&g_pc_cfg_lock);
    return PC_OK;
}

int pc_gen_h_q15(uint32_t flen, double fs_hz, double bw_hz,
                 int chirp, int window, uint32_t *out)
{
    int rc;

    if (out == 0) {
        return PC_ERR_ARG;
    }

    pthread_mutex_lock(&g_pc_cfg_lock);
    rc = gen_h_q15_locked(flen, fs_hz, bw_hz, chirp, window, out);
    pthread_mutex_unlock(&g_pc_cfg_lock);

    return rc;
}

uint32_t pc_get_status(void)
{
    if (g_pc_axil == 0) {
        return 0u;
    }
    return g_pc_axil[PC_OFF_WSTATUS >> 2];
}

int pc_is_idle(void)
{
    if (g_pc_axil == 0) {
        return 0;   /* 未初始化当作忙，避免误写 BRAM */
    }
    return (g_pc_axil[PC_OFF_WSTATUS >> 2] & PC_ST_BUSY) == 0u;
}

int pc_wait_idle(int timeout_ms)
{
    long long deadline;

    if (g_pc_axil == 0) {
        return PC_ERR_NOINIT;
    }
    if (timeout_ms <= 0) {
        timeout_ms = 1;
    }

    deadline = now_ms() + (long long)timeout_ms;
    for (;;) {
        if (pc_is_idle()) {
            return PC_OK;
        }
        if (now_ms() >= deadline) {
            return PC_ERR_IDLE;
        }
        sleep_ms(1);
    }
}

/* 把 words 写进硬件。调用者必须已持锁且已确认 idle。 */
static void write_hw_locked(const uint32_t *words, uint32_t flen,
                            uint32_t points, int write_params)
{
    int i;

    for (i = 0; i < (int)PC_NFFT; i++) {
        g_pc_bram[i] = words[i];
    }
    if (write_params) {
        g_pc_axil[PC_OFF_FLEN >> 2]   = flen;
        g_pc_axil[PC_OFF_POINTS >> 2] = points;
    }
    __sync_synchronize();
}

int pc_apply_config(uint32_t points, uint32_t flen,
                    double fs_hz, double bw_hz,
                    int chirp, int window)
{
    static uint32_t words[PC_COEF_WORDS];
    int rc;

    if (g_pc_axil == 0 || g_pc_bram == 0) {
        return PC_ERR_NOINIT;
    }
    /* points 范围（奇数合法，不做偶数检查） */
    if (points < PC_POINTS_MIN || points > PC_POINTS_MAX) {
        return PC_ERR_ARG;
    }
    if (flen < PC_FLEN_MIN || flen > PC_FLEN_MAX) {
        return PC_ERR_ARG;
    }

    /*
     * 整个事务加锁，不只是硬件写入阶段（评审 P0-1）：
     * gen_h_q15_locked 会改写模块级 s_re/s_im，两个线程并发生成会串。
     */
    pthread_mutex_lock(&g_pc_cfg_lock);

    /* ① 生成 H（纯 CPU，不碰硬件） */
    rc = gen_h_q15_locked(flen, fs_hz, bw_hz, chirp, window, words);
    if (rc != PC_OK) {
        goto out;
    }

    /* ② 生成完成才等 idle；等到了立刻写，中间没有耗时操作 */
    rc = pc_wait_idle(500);
    if (rc != PC_OK) {
        goto out;
    }

    /* ③ H + flen + points 一起提交 */
    write_hw_locked(words, flen, points, 1);

out:
    pthread_mutex_unlock(&g_pc_cfg_lock);
    return rc;
}

int pc_load_matched_filter(uint32_t flen, double fs_hz, double bw_hz,
                           int chirp, int window)
{
    static uint32_t words[PC_COEF_WORDS];
    int rc;

    if (g_pc_axil == 0 || g_pc_bram == 0) {
        return PC_ERR_NOINIT;
    }
    if (flen < PC_FLEN_MIN || flen > PC_FLEN_MAX) {
        return PC_ERR_ARG;
    }

    pthread_mutex_lock(&g_pc_cfg_lock);

    rc = gen_h_q15_locked(flen, fs_hz, bw_hz, chirp, window, words);
    if (rc != PC_OK) {
        goto out;
    }
    rc = pc_wait_idle(500);
    if (rc != PC_OK) {
        goto out;
    }
    write_hw_locked(words, 0, 0, 0);

out:
    pthread_mutex_unlock(&g_pc_cfg_lock);
    return rc;
}

int pc_debug_set_flen_unsafe(uint32_t flen)
{
    if (g_pc_axil == 0) {
        return PC_ERR_NOINIT;
    }
    if (flen < PC_FLEN_MIN || flen > PC_FLEN_MAX) {
        return PC_ERR_ARG;
    }
    g_pc_axil[PC_OFF_FLEN >> 2] = flen;
    return PC_OK;
}

int pc_debug_set_points_unsafe(uint32_t points)
{
    if (g_pc_axil == 0) {
        return PC_ERR_NOINIT;
    }
    if (points < PC_POINTS_MIN || points > PC_POINTS_MAX) {
        return PC_ERR_ARG;
    }
    g_pc_axil[PC_OFF_POINTS >> 2] = points;
    return PC_OK;
}
