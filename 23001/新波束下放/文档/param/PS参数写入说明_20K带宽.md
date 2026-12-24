# PS 端波束形成参数文件 · 写入说明（20 kHz 带宽）

> 版本：2026-10-12 ｜ 适用比特流：**BUILD_ID `0x140`**（20 kHz IQ 二抽一，功能与 `0x139` 逐位一致）
> 本目录 5 个文件 = 经过 **0x139/0x140 上板验证**的那一套（与板端 `/home/root/p2666/` 逐字节一致，md5 见 §1）
> 结论先行：**这 5 个文件与 40 kHz 时代完全相同，20 kHz 带宽不需要换参数文件**（依据见 §6）；随带宽变的是**寄存器域**，不是文件。

---

## 1. 文件清单（本目录）

| 文件 | 大小 | md5 | 项数 / 格式 | 写入到 PL 的哪张表 | 含义 |
|---|---|---|---|---|---|
| `sinc11.mem` | 11,776 | `0242be555d9ff9a0f2a2dbfe48088939` | 256 行 × 44 hex（176 bit，写进 6×32 bit 槽） | SINC 系数表（CFG `0x0C`+） | 分数延迟插值核（延迟的亚采样部分） |
| `full_apod_q15.mem` | 1,248 | `ef4ba5bcacb468c3828cc4368c7c7efc` | **208** 行 × 4 hex（Q15 有符号） | 全阵加权表（CFG `0x2C`） | 全阵 208 通道幅度加权 |
| `sub_apod_q15.mem` | 288 | `436fbea58074f7c7e7120fe6292af09a` | **48** 行 × 4 hex（Q15 有符号） | 子阵加权表（CFG `0x38`） | 子阵 48 路幅度加权 |
| `beam_angle_q29.mem` | 2,560 | `746ec8e425406b35945ace94dee06a31` | **256** 行 × 8 hex（Q3.29 有符号弧度） | 波束角基础表（CBF `0x100`/`0x104` 或 PS 通道 `0x160`） | **波束导向角基础表**（首项 `dbb27886` = −65.000000°，末项 +65.000000°，步长 0.509804°/beam） |
| `rolls0.bin` | 10,668 | `285fe50a620c83707e8416331937d543` | **2,667 × u32**（Q3.29，二进制小端） | 横摇序列表（CFG `0x00`） | 每个 IQ 点的横摇序列；**本文件内容全 0**（= 不做横摇补偿） |

**这 5 个就是 PS 需要提供的全部波束形成输入。** 每个 (beam, roll, channel) 的 θ_eff、sin、τ、整数/分数延迟、复权，全部由 **PL 的 `cbf256_param_gen`** 在帧内实时算出来并写进 `cbf256_param_bank`，PS 不参与：

> `cbf256_param_gen.sv:30-31`（RTL 原文）：**"PS 只写 256 点 BeamAngle 基础表（Q3.29）与 roll 序列（Q3.29），PL 对每个 (beam, roll, channel) 生成 θ_eff = BeamAngle[b] + RollSign·roll[k]"**

---

## 2. PS 什么时候写入（三个时机，别混）

| 时机 | 该写什么 | 说明 |
|---|---|---|
| **① 上电 / 初始化一次** | `sinc11.mem`、`full_apod_q15.mem`、`sub_apod_q15.mem` | **静态标定数据**：插值核与孔径加权不随帧变化。写完即可，不需要每帧重写 |
| **② 每次开帧前** | `beam_angle_q29.mem`（角度表）、`rolls0.bin`（横摇序列）＋ CBF 配置寄存器 | 角度表**换角度/换扫描方式**时必须重写；roll 序列随本帧横摇数据更新（本工程该文件全 0） |
| **③ 帧进行中（可选）** | 只可能是**角度表**（且必须走 PS 新通道） | `0x158=1` 后用 `0x160` 写 shadow + `0x148=1` 提交，可在指定源点边界原子生效；**rolls 不能帧内换**（帧起已锁存） |

**实测耗时（板上 Python + mmap，单次访问 ≈35 µs）**：

| 文件 | 每项写次数 | 项数 | 总访问数 | 估算耗时 |
|---|---|---|---|---|
| `rolls0.bin` | 3（WDATA/ADDR/WE） | 2,667 | 8,001 | **≈0.28 s** ← 最慢 |
| `sinc11.mem` | 8（6×COEFF + ADDR + WE） | 256 | 2,048 | ≈72 ms |
| `full_apod_q15.mem` | 3 | 208 | 624 | ≈22 ms |
| `sub_apod_q15.mem` | 3 | 48 | 144 | ≈5 ms |
| `beam_angle_q29.mem`（legacy 口） | 3（INDEX/Q29/COMMAND） | 256 | 768 | ≈27 ms |
| **合计（5 类全装）** | | | **11,585** | **≈0.41 s** |

⇒ **建议**：①的三件只在初始化写一次（省 ~0.1 s/帧）；②的两件每帧写（省不掉）；当前板测脚本 `b1_run_20k.py` 是**每帧把 5 类一起重装**（安全但慢），这在生产流程里应改成"静态件只装一次"。
⚠️ 若 `rolls0.bin` 全 0 且 `0x6C ROLL_SIGN=0`，**理论上可整段跳过 rolls 装载**（省 0.28 s），但**没做过 A/B**（BRAM 上电内容是否等价于全 0 未验证）——要用先做一次对照实验。

---

## 3. 如何写入（寄存器级）

### 3.1 两个窗口基址（**最容易错**）

CBF AXI-Lite 从端经 `s231_axil_window_mux` 重映射：

```
前端 0x43C0_0000 + [0x000..0x3FF]  →  legacy(test_2020/Linux) 映射   ← 写这里是静默写错地方
前端 0x43C0_0000 + [0x400..]       →  当前 MBF 映射
```

| 用途 | 绝对基址 | 说明 |
|---|---|---|
| **参数装载窗（CFG）** | **`0x43C1_0400`** | 本文件 5 个文件的装载口都在这里（= 窗口 `0x43C1_0000` + `0x400`） |
| **CBF 寄存器窗** | **`0x43C0_0400`** | 角度表 legacy 口（`0x100/0x104/0x108`）与 PS 通道（`0x140`–`0x168`）在这里 |

板端访问：`uio` 设备名含 `cbf` 的那个（本板实测 `uio7 = uio_fpga_cbf`），**用 mmap**（`/dev/mem` 的 `pread/pwrite` 对 `≥0x2000_0000` 会 `EINVAL`），只读探测用 `O_RDONLY`。

### 3.2 参数装载口寄存器（CFG `0x43C1_0400` + 偏移）

| 偏移 | 名称 | 写什么 |
|---|---|---|
| `0x00` | `ROLL_WDATA` | 横摇表数据（u32，Q3.29） |
| `0x04` | `ROLL_ADDR` | 横摇表地址（**每项都要写，无自增**） |
| `0x08` | `ROLL_WE` | 写 1 提交一项 |
| `0x0C`/`0x10`/`0x14`/`0x18`/`0x1C`/`0x20` | `SINC_COEFF0..5` | 一项 sinc 系数的 6 个 32-bit 字（小端：[0] 最低字） |
| `0x24` / `0x28` | `SINC_ADDR` / `SINC_WE` | sinc 表地址 / 提交 |
| `0x2C` / `0x30` / `0x34` | `FULL_COEFF` / `FULL_ADDR` / `FULL_WE` | 全阵加权（Q15，取低 16 bit） |
| `0x38` / `0x3C` / `0x40` | `SUB_COEFF` / `SUB_ADDR` / `SUB_WE` | 子阵加权 |

### 3.3 角度表的**两套写口**（同一份物理存储！）

> `cbf256_axil_regs.sv:19`：角度 word 的**唯一物理存储**在 `cbf256_param_gen` 的两个 bank；`axil_regs` 只维护索引与命令。

**(a) legacy 三寄存器口**（CBF 窗）：

```
for idx, word in enumerate(angles):        # 256 项
    write(CBF + 0x100, idx)
    write(CBF + 0x104, word & 0xFFFFFFFF)  # Q3.29 补码
    write(CBF + 0x108, 1)                  # 单字提交
```

**(b) PS 终角表通道**（CBF 窗，支持帧内换表 + 版本/状态/双 bank）：

```
write(CBF + 0x158, 1)          # ★ 必须在装载之前！（见 §5 第 7 条）
write(CBF + 0x144, version)    # 版本号（≠ 当前 active 版本）
write(CBF + 0x140, target)     # 生效源点（有效点域；初始表写 0 且 CBF 空闲）
write(CBF + 0x100, 0)          # 顺序写口从 0 开始
for word in angles: write(CBF + 0x160, word)   # 256 次，内部地址自增 mod 256
# 逐字回读校验（抽样或全量，读 shadow）：写 0x100=idx → 读 0x15C
write(CBF + 0x148, 1)          # 提交（一次事务只提交一次）
# 轮询 0x14C/0x154/0x150 直到生效；出错用 0x148=4 清粘滞标志
```

⚠️ **两套口写的是同一份数据**：在 `0x158=1`（PS 模式）时写 legacy 口（`0x108`）会被 **静默改道进 shadow bank**、不报任何错 ⇒ **装载前必须先写 `0x158`**（这条我在 0x139/0x140 板测上踩过，见 §5 第 7 条）。

### 3.4 顺序契约

```
LOAD_ORDER = ["sinc", "full_apod", "sub_apod", "angles", "rolls"]
```
（`board_server.py:72`，注释明确"与上位机 `protocol.py` 的 `LOAD_ORDER` 一致"）
上位机把 5 个文件按此顺序**拼接成裸字节流**、并附**长度表**下发；板端按长度表切片后逐项写。**顺序或长度错 ⇒ 静默错位**（装载口没有"写满/写完"回读）。

---

## 4. 参考代码（可直接改用）

```python
import mmap, os, struct

WIN = 0x43C00000
CFG = 0x43C10400           # 参数装载窗（= 0x43C10000 + 0x400）
CBF = 0x43C00400           # CBF 寄存器窗

# CFG 装载口
ROLL_WDATA, ROLL_ADDR, ROLL_WE = 0x00, 0x04, 0x08
SINC_COEFF0, SINC_ADDR, SINC_WE = 0x0C, 0x24, 0x28
FULL_COEFF, FULL_ADDR, FULL_WE = 0x2C, 0x30, 0x34
SUB_COEFF,  SUB_ADDR,  SUB_WE  = 0x38, 0x3C, 0x40
# CBF 角度口
ANG_INDEX, ANG_Q29, ANG_CMD = 0x100, 0x104, 0x108
ANG_MODE, ANG_RB0, ANG_RB1   = 0x158, 0x10C, 0x15C

class Win:
    def __init__(self, dev="/dev/uio7", span=0x20000, base=WIN):
        self.fd = os.open(dev, os.O_RDWR | os.O_SYNC)
        self.m = mmap.mmap(self.fd, span, mmap.MAP_SHARED,
                           mmap.PROT_READ | mmap.PROT_WRITE)
        self.base = base
    def w(self, addr, v): struct.pack_into("<I", self.m, addr - self.base, v & 0xFFFFFFFF)
    def r(self, addr):    return struct.unpack_from("<I", self.m, addr - self.base)[0]

def load_sinc(win, path, limit=256):
    lines = [l.strip() for l in open(path) if l.strip()]
    for idx, ln in enumerate(lines[:limit]):
        v = int(ln, 16)
        for j in range(6):                      # 6 个 32-bit 字，小端
            win.w(CFG + SINC_COEFF0 + 4 * j, (v >> (32 * j)) & 0xFFFFFFFF)
        win.w(CFG + SINC_ADDR, idx); win.w(CFG + SINC_WE, 1)
    return min(len(lines), limit)

def load_apod(win, path, coeff, addr, we, limit):
    lines = [l.strip() for l in open(path) if l.strip()]
    for idx, ln in enumerate(lines[:limit]):
        win.w(CFG + coeff, int(ln, 16) & 0xFFFF)   # Q15 取低 16 bit
        win.w(CFG + addr, idx); win.w(CFG + we, 1)
    return min(len(lines), limit)

def load_rolls(win, path):
    data = open(path, "rb").read()
    n = len(data) // 4
    for i in range(n):
        win.w(CFG + ROLL_WDATA, struct.unpack_from("<I", data, 4 * i)[0])
        win.w(CFG + ROLL_ADDR, i); win.w(CFG + ROLL_WE, 1)
    return n

def load_angles_legacy(win, path, limit=256):
    """⚠️ legacy 口：调用前必须已确认 0x158 == 0（否则会静默落进 shadow bank）。"""
    assert (win.r(CBF + ANG_MODE) & 1) == 0, "必须先把 0x158 写 0 再走 legacy 装载"
    lines = [l.strip() for l in open(path) if l.strip()]
    for idx, ln in enumerate(lines[:limit]):
        win.w(CBF + ANG_INDEX, idx)
        win.w(CBF + ANG_Q29, int(ln, 16) & 0xFFFFFFFF)
        win.w(CBF + ANG_CMD, 1)
    # 自检：读 **active bank**（0x10C）逐字比对；读 0x104 会拿到恒 0 的写侧影子寄存器
    exp = [int(l, 16) & 0xFFFFFFFF for l in lines[:limit]]
    bad = []
    for idx, e in enumerate(exp):
        win.w(CBF + ANG_INDEX, idx)
        if win.r(CBF + ANG_RB0) != e:
            bad.append(idx)
    return {"loaded": len(exp), "mismatch": bad}

LOAD_ORDER = ["sinc", "full_apod", "sub_apod", "angles", "rolls"]

def load_params(win, paths, build_id_expected=0x140):
    # ★ 硬门禁：任何寄存器写之前
    bid = win.r(CBF + 0x08)
    if bid != build_id_expected:
        raise SystemExit("BUILD_ID=0x%08X ≠ 期望 0x%08X，拒绝写任何寄存器" % (bid, build_id_expected))
    r = {}
    r["sinc"]      = load_sinc(win, paths["sinc"])
    r["full_apod"] = load_apod(win, paths["full_apod"], FULL_COEFF, FULL_ADDR, FULL_WE, 208)
    r["sub_apod"]  = load_apod(win, paths["sub_apod"],  SUB_COEFF,  SUB_ADDR,  SUB_WE,  48)
    r["angles"]    = load_angles_legacy(win, paths["angles"])
    r["rolls"]     = load_rolls(win, paths["rolls"])
    return r

if __name__ == "__main__":
    d = r"C:\Users\91347\Desktop\param"
    win = Win()
    print(load_params(win, {k: os.path.join(d, f) for k, f in {
        "sinc": "sinc11.mem", "full_apod": "full_apod_q15.mem",
        "sub_apod": "sub_apod_q15.mem", "angles": "beam_angle_q29.mem",
        "rolls": "rolls0.bin"}.items()}))
```

> 板端可直接用现成的 `board_server.load_params(files, data)`（本工程板端库），它按 `LOAD_ORDER` 走同一套寄存器动作；本目录代码是**不依赖该库的自包含版本**。

---

## 5. 硬门禁与踩坑（每条都有实测依据）

1. **BUILD_ID 硬门禁必须早于"所有"寄存器写**（不是大部分）：本项目踩过"门禁前还留着一处写"。门禁值 = `0x140`（`CBF + 0x08`，MAGIC = `0x43424633`）。
2. **窗口 `0x400` 偏移**：CFG 是 `0x43C1_0400`，不是 `0x43C1_0000`；写错落进 legacy 映射、**静默无效**。
3. **UIO 不能硬编码编号**：本板 CBF = `uio7`；`uio0` 是 DDR（会把 DDR 数据当寄存器写）。映射长度按 `maps/map0/size`；只读探测用 `O_RDONLY`（对 fd 写会解除中断屏蔽）。
4. **`LOAD_ORDER` 是跨主机契约**：顺序/长度错 ⇒ 静默错位（装载口无"写满"回读）。上位机 `protocol.py` 与板端 `board_server.py` 必须一致。
5. **写满无检测 + W2 静默丢写窗口**（踩坑 88）：PS 必须**自己计数**，并用镜像口（W4 窗 `read_mirror`）或逐项回读核对；不能以"我写了 N 次"证明表项生效。
6. **角度表两套口指向同一存储**：legacy（`0x108`）与 PS 通道（`0x160`+`0x148`）改的是同一份数据；混用时注意模式位。
7. **装载前必须先写 `0x158`（本工程踩过的静默错帧）**：`0x158=1` 时写 legacy 单字提交（`0x108`）会被 RTL **改道进 shadow bank**、不报任何错（`0x14C`/`0x168` 都干净）⇒ 角度表没生效、本帧仍用上一张表。**板测指纹**：换通道后第一帧内容变、第二帧自愈。正确顺序：**先 `0x158`，再装表**，并加"读 `0x10C`（active bank）逐字自检"。
8. **`rolls` 装载最慢**（≈0.28 s / 8,001 次访问）⇒ 别放在帧内或时间敏感路径上。
9. **写完的最终自检**（建议固化到流程里）：
   - `beam_angle_q29.mem` → 读 `CBF+0x10C`（active bank）逐字比对（**不要读 `0x104`**，那是写侧影子寄存器、实测恒 0）；
   - 其余 4 张表 → 读镜像口与源文件比对；
   - 帧级旁证：首帧 `0x94 LAST94 = 8,165,632`、`0x34 = 8,165,394`、`0x30 = 1323`、`0x68 = 0`，且**源↔回读逐字节 `d=0`**。

---

## 6. 20 kHz 带宽专项说明

### 6.1 结论：**参数文件不需要换**

按内容对全仓库做去重后发现，这 5 个文件**各只有一份内容**，且 40 kHz 时代与 20 kHz 时代**共用同一份**：

| 文件 | 唯一内容 md5 | 仓库内副本数 | 覆盖的目录（示例） |
|---|---|---|---|
| `beam_angle_q29.mem` | `746ec8e42540` | **50** | 40K 时代 `params_0x123_20260915/`、`sim/fast_params_correct_20260901/`；20K 板端 `docs/evidence/0x139_iq20k_board_20261012/board/` |
| `sinc11.mem` | `0242be555d9f` | **50** | 同上 |
| `full_apod_q15.mem` | `ef4ba5bcacb4` | **49** | 同上（另有 1 份**不同内容**的 `917fdc4f…` 在 `sim/modelsim_core_2666_perf_20260902/params_0deg/`，**非本次使用**） |
| `sub_apod_q15.mem` | `436fbea58074` | **49** | 同上（另有 1 份不同内容 `33512c61…`） |
| `rolls0.bin` | `285fe50a620c` | **5** | 板端 + 各取证目录（**内容全 0**） |

板端实测 md5（`/home/root/p2666/`，20K 验证当时）与本目录**逐字节一致**：

```
a685b27247ca951500046258c2945b7b  /home/root/p2666/input_iq.bin      （2,218,112 B，另放）
0242be555d9ff9a0f2a2dbfe48088939  /home/root/p2666/sinc11.mem
ef4ba5bcacb468c3828cc4368c7c7efc  /home/root/p2666/full_apod_q15.mem
436fbea58074f7c7e7120fe6292af09a  /home/root/p2666/sub_apod_q15.mem
746ec8e425406b35945ace94dee06a31  /home/root/p2666/beam_angle_q29.mem
285fe50a620c83707e8416331937d543  /home/root/p2666/rolls0.bin
```

跑帧时脚本还会**在帧内自证**角度表：`PARAM_LOAD_DONE md5_angles=746ec8e425406b35945ace94dee06a31`。

### 6.2 为什么角度表与带宽无关（物理解释）

波束导向角由**阵元间距 d 与波长 λ** 决定：`sinθ = k·λ/d`，而 `λ = c / f_carrier`（本工程 `c = 1500 m/s`、载频 `400 kHz` ⇒ **λ = 3.75 mm**）。**载频与阵型不变 ⇒ λ 不变 ⇒ 导向角表不变**。IQ 的**调制带宽**（20 kHz vs 40 kHz）改变的是采样/处理节奏，不是导向矢量。

### 6.3 随 20 kHz 变的是**寄存器域**（不是文件）

| 项 | 20 kHz（本版） | 说明 |
|---|---|---|
| `0x14 IQ_POINTS` | **2666**（raw，不变） | 输入点数仍是 raw 2666 |
| `0x24 INPUT_BYTES` | **2,218,112**（不变） | 输入 IQ 文件与 40K 相同 |
| CBF 内部有效点 | **1333**（= ceil(2666/2)），记录 1323 | 抽取在 CBF 之前 |
| `0x18 ROLL_INTERVAL` / `0x140` 目标 / `0x154` | **有效点域** | 别沿用 40K 的 raw 号（差 2 倍） |
| 帧长 / `0x94` | 8,165,394 / **8,165,632** | 记录 338,688 条 × 24 B |

### 6.4 三个待复核项（**别当成已解决**）

1. **`sinc11.mem` 是否应按"抽取后 Nyquist（20 kHz）"重新设计**：当前板端用的就是与 40K 相同的核，数值对账（与参考模型 ρ≈1.000）也是在这份核上通过的。若后续带宽指标收紧，需要复算插值核。
2. **`sinc11.mem` 与模型内置 `_sinc_lut()` 逐项不一致**（abs diff 63,496）——**来历未查清**（既有悬项，与本文件是否 20K 最优无关，但影响可复现性）。
3. **`rolls0.bin` 全 0 ⇒ 跳过装载是否等价**（未做 A/B）。

---

## 7. 复现步骤（板端）

```bash
# 0) 本目录 5 个文件推到板端工作目录（跑帧脚本按裸文件名读）
#    板上既有目录：/home/root/p2666/      （5 个文件 + input_iq.bin 都在这里）
scp sinc11.mem full_apod_q15.mem sub_apod_q15.mem beam_angle_q29.mem rolls0.bin \
    root@<board>:/home/root/p2666/

# 1) 身份只读检查（不动任何寄存器）
#    BUILD_ID 必须 = 0x140；MAGIC = 0x43424633
python3 b0_ro_identity.py            # 本工程板端脚本

# 2) 跑一帧（脚本内部按 LOAD_ORDER 装载 5 类参数）
#    参数：<帧数> <BUILD_ID> <角色> <roll间隔(有效点)> <角度模式(0=legacy,1=PS)>
python3 b1_run_20k.py 1 0x140 legacy 1334 0
```

> 期望：`PARAM_FILES sinc=11776 full_apod=1248 sub_apod=288 angles=2560 rolls=10668`、
> `PARAM_LOAD_DONE md5_angles=746ec8e425406b35945ace94dee06a31`，
> 帧 md5 = **`55a87c9e0afe6634f8d2befe690877ca`**（legacy 通道、roll 间隔 1334、生产角度表）。
