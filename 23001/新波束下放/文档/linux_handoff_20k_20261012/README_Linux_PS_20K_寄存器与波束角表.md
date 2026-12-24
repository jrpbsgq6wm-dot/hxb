# 20 kHz 模式：Linux/PS 寄存器配置与波束角表写入交接

> 日期：2026-10-12
> 适用：0x139 已完成板级功能/数值对账的 20 kHz IQ 二抽一基线；0x140 在该功能基线上完成时序收敛。
> **0x140 已通过 post-route timing/DRC/bus-skew gates；尚未做上板测试。**
> 代码范围：本文**先给出如何改造现有 Linux C 程序**，并按 `D:\Prj_2026\23001\linux\20260916` 中核对到的 `fpga_init.h` / `beam_down.c` / `fpga_init.c` 函数和调用顺序逐项说明；包内独立 C 文件只是可选 smoke-test，不是迁移前提。角度生成算法仍由 PS/Linux 业务代码负责，本文不会凭 `Beam_Num`、起止角或单个横摇值编造 256 项最终角表。若同事手里的 Linux 分支不同，先对照函数语义与寄存器映射，不要直接套行号。

## 先回答：20 kHz 下 PS 端要不要改 

**要改配置/帧协议口径，但不是把原始 IQ 在 PS 侧减半，也不是把角度值除以 2。** 0x139 的实测基线已经把早期计划草案里“PS 把 `IQ_POINTS` 写 1333”的说法纠正了：

- Linux 仍提供 **40 kHz 原始 IQ**：`2666` 个 raw snapshot，`2,218,112` 字节；寄存器 `0x14=2666`、`0x24=2218112`。`0x14` 是 reader 的 raw 点数，不是 PL 二抽一后的点数。
- PL 在 CBF 前 phase-0 二抽一，使用 raw 行 `0,2,...,2664`，内部得到 `1333` 个 20 kHz effective snapshot。**不要在 PS 先抽一遍，也不要把 `0x14` 改成 1333。**
- 20 kHz 的输出有效 snapshot 是 `1323=1333-10`，帧有 `338,688` 条记录；帧元数据的有效采样率为 `20,000 Hz`。Linux/DSP 的帧解析器要确认该字段按 effective rate 解读。
- PS 输出的 256 个最终波束角仍为 **signed Q3.29 radians**，角度列表、beam 顺序、量化规则不因 40→20 kHz 而缩放。0x139 数值对账用的生产表与真 20 kHz RTL-exact 模型一致。
- `ROLL_INTERVAL`/`ANGLE_TARGET_SOURCE` 按当前 CBF effective/source 坐标调度；若要保持原先约 5 ms 的名义周期，200 个 40 kHz raw 点对应 100 个 20 kHz effective 点。但这只是名义 cadence：0x139 板测当前写表 harness 的“256 写 + 256 逐项 shadow 回读 + commit”耗时约 **34.7 ms**，短目标曾迟到被拒。见下文实时性限制，不要按 5 ms 更新表却不测最坏耗时。
- 20 kHz 的 K 值/载波相位计算已在 PL 侧切换（`K20=100215904` 参考值、phase shift `<<<7`），不是 Linux 用角度寄存器设置的参数。Linux 不需要也不应再对角表或 K 做二次缩放。

### 0x139 实测口径 vs 20K 配置

| 项目 | Linux 写入/处理 | 20 kHz PL/帧结果 | 备注 |
|---|---:|---:|---|
| `0x14 IQ_POINTS` | **2666 raw** | 内部 effective 1333 | 保持 raw 口径 |
| `0x24 INPUT_BYTES` | **2,218,112** | phase-0 每隔一行读 | `832 B/raw snapshot` |
| `0x20 INPUT_BASE` | 应用传入的 IQ DDR 地址 | 0x139 验收地址 `0x3C000000` | 生产地址继续由应用分配/沿用，勿无条件硬编码验收地址 |
| `0x18 ROLL_INTERVAL` | PS angle table 模式的 cadence | 单位为 CBF effective/source 坐标；100 点名义等于 5 ms | 实际刷新周期受写表耗时约束；查 `0x164` active 值 |
| `0x1C HISTORY_DELAY` | 只读 | 10 | 不要改成 5 |
| `0x158 ANGLE_SOURCE_MODE` | PS 最终角模式写 1 | 读取回 1 | 仅在 CBF idle、无 pending commit 时切换 |
| 256 个角值 | PS 生成后逐项写表 | CBF 参数发生器消费最终 Q3.29 | 原值/顺序不变，不乘 0.5 |
| 元数据采样率 | 帧交付/解析时核对 | 20,000 Hz effective | 原始 IQ 仍为 40,000 Hz；两者不可混用 |
| 帧输出 | PS/DSP 按协议解析 | 1323 snapshots / 338688 records / `0x34=8,165,394` B | 0x139 实测基线 |

> **重要纠正：** `docs/superpowers/plans/2026-10-11-iq-40k-to-20k-decimate2-before-cbf.md` 较早段落曾写过 `IQ_POINTS=1333`；后续 0x139 板测基线和实际 reader 契约明确为 **`IQ_POINTS=2666 raw`、PL 内部派生 1333**。Linux 按本文和 `docs/20K基线口径_20261012.md` 的实测口径实现。

## 波束角写入：旧方法与当前方法

| 对比项 | 旧 legacy 单角写口 | 当前 PS final-angle 整表写口 |
|---|---|---|
| 目的 | 通过 `0x100 INDEX`、`0x104 Q29`、`0x108 COMMAND` 更新单个 beam 角；RTL 兼容口会把 legacy 单项写广播到两张角表 bank | Linux/PS 给出一整张“已经完成选角/横摇补偿”的最终 256 项角表；PL 不再替 PS 做 256 波束选角 |
| 数据量/原子性 | 逐 beam 单项事务；不能代表一张完整新表已经原子生效 | 256 项写到 inactive/shadow bank，逐项读回校验，最后一次 W1P commit；active 表只在合法边界切换 |
| 主要寄存器 | `0x100/0x104/0x108/0x10C` | `0x140..0x164`，数据窗口 `0x160`，shadow readback `0x15C`；初始 active readback `0x10C` |
| 横摇 | 旧 PL 路径可能把角度与 roll 相加 | PS 提供最终角；PS-final-angle 模式下 PL 强制有效 roll=0，PS 也把 roll Q29/sign 写 0 |
| 20 kHz 对角度的影响 | — | 表值仍是同一组 signed Q3.29 radians；只调整 CBF/source cadence，不缩放 angle |

**当前应用不要把 `0x104 + 0x108` 当成新版“整表提交”。** 新版的数据写地址是 `0x160`，commit 是 `0x148 bit0`。`0x148` 的 bit0/1/2 分别是 commit/abort/clear-detail-flags 的 W1P 命令；每笔命令只写一个 bit。`0x108` 是 legacy 单角口，不是整表 commit。

## 寄存器地址与数据格式

寄存器宏地址均为相对 CBF 高窗口的**字节偏移**：

- CBF high window base：`0x43C00400`。BD 的 `0x43C00000` 是窗口起点，`+0x400` 才进入当前 CBF 寄存器窗；**不要写 `0x43C001xx` 低窗**。
- CFG/W2 high window base：`0x43C10400`。
- 例：角表 `INDEX=0x100` 的物理地址为 `0x43C00500`；`ANGLE_TABLE_DATA=0x160` 为 `0x43C00560`；`CFG ROLL_Q29=0x44` 为 `0x43C10444`。
- 打开 `/dev/mem` 后使用 `mmap`，不要对 `/dev/mem` 用 `pread/pwrite` 做 MMIO。包内 C 程序分别映射 `0x43C00000` 和 `0x43C10000` 两个 64 KiB 窗口，并在各自映射中加 `0x400`。
- MMIO 必须按 32-bit 对齐访问。角度在 C 中为 `int32_t`；表文件每行 8 位 hex 表示原始 32-bit two's complement。若从弧度 double 量化，算法侧规则为 `round(angle_rad * 2^29)`；**不能传 IEEE-754 float 位型，也不能传度数**。

| CBF offset | R/W | 名称/用途 |
|---:|:---:|---|
| `0x008` | R | `BUILD_ID`；所有写之前先做硬门禁 |
| `0x010` | R | `STATUS.bit0=BUSY` |
| `0x014` | RW | `IQ_POINTS=2666` raw |
| `0x018` | RW | `ROLL_INTERVAL`，PS scheduler cadence |
| `0x01C` | R | `HISTORY_DELAY=10` |
| `0x024` | RW | `INPUT_BYTES=2218112` raw |
| `0x038` | R/W1C | 全局 `ERROR_STATUS`；非 0 时先停下诊断 |
| `0x03C` | R | 当前 snapshot 计数 |
| `0x06C` | RW | `ROLL_SIGN`；final-angle mode 写 0 |
| `0x100` | RW | 角表 index；也用于选择 readback 项 |
| `0x104` | legacy | 单角 Q29 写口；新版整表流程不使用 |
| `0x108` | legacy W1P | 单角 command；新版整表流程不使用 |
| `0x10C` | R | active table readback |
| `0x140` | RW | `ANGLE_TARGET_SOURCE` |
| `0x144` | RW | `ANGLE_TABLE_VERSION`；非 0 且递增 |
| `0x148` | W1P | bit0 commit、bit1 abort、bit2 清角表明细错误 |
| `0x14C` | R | table status：bit0 active-valid、bit1 shadow-writable、bit2 commit-pending、bit3 params-ready、bit4 late、bit5 incomplete、bit6 bad-target、bit7 rejected、bit[15:8] last error code |
| `0x150` | R | active version |
| `0x154` | R | active source |
| `0x158` | RW | bit0=1 选择 PS final-angle mode |
| `0x15C` | R | shadow table readback |
| `0x160` | W | shadow table data；自动 index++，从 index 0 连续写 256 项 |
| `0x164` | R | 当前帧锁存的 active roll interval |
| `0x168` | R/W1C | `ANGLE_WR_ERR` AXI 写 strobe/对齐诊断；bit0 曾拒窄写/未对齐写，bit1 曾观测到 WSTRB=0，[31:8] 24-bit 饱和拒绝计数 |


### 新增角表扩展寄存器逐项怎么用

相对旧 `0x100..0x10C` 单角窗口，`0x140..0x164` 是 PS 最终角表的整表/shadow/版本/边界接口；`0x168 ANGLE_WR_ERR`（物理地址 `0x43C00568`）是 **0x137 加入、0x140 仍保留**的 AXI 写门禁诊断寄存器，并不是 0x140 新增的角度数据口。

| Offset | 用法 |
|---:|---|
| `0x140 ANGLE_TARGET_SOURCE` | 写表的生效 source。初始表写 0，且需在 CBF idle 时 commit；运行中更新写当前 `0x154 + cadence` 的未来合法边界。 |
| `0x144 ANGLE_TABLE_VERSION` | 写本张表版本；必须非 0 且大于 `0x150 ACTIVE_VERSION`，成功激活后从 `0x150` 确认。 |
| `0x148 ANGLE_TABLE_COMMAND` | W1P：写 `1` 提交一次、`2` 取消未提交 shadow、`4` 清 table-detail sticky error。每次只写一个命令 bit；commit 超时先查状态，不能重发。 |
| `0x14C ANGLE_TABLE_STATUS` | 先看 bit2 是否已有 pending；写入前需 bit1 shadow-writable。commit 后检查 bit0 active-valid、bit3 params-ready；bit4..7 是 late/incomplete/bad-target/rejected，`[15:8]` 是错误码。 |
| `0x150 / 0x154` | 只读的当前 active version/source，用来确认切表 ACK 以及计算下一目标；`0x154` 用硬件 source 坐标，不要直接塞 raw IQ 点号或另减 10。 |
| `0x158 ANGLE_SOURCE_MODE` | CBF idle、无 pending 时写 `1` 并读回，切到 PS final-angle mode；运行中不要切模式。 |
| `0x15C ANGLE_SHADOW_READBACK` | 写 `0x100=beam_index` 后读该 shadow 项；commit 前逐项验证 256 项。 |
| `0x160 ANGLE_TABLE_DATA` | 先写 `0x100=0`，连续写 256 个 32-bit Q3.29 word；每笔自动 index++，正好写满一圈。不要把同一张表拆成并发写者。 |
| `0x164 ROLL_INTERVAL_ACTIVE` | 只读当前帧锁存 cadence；运行中优先用它，不应把它当作可写配置。配置 cadence 写 `0x18`。 |
| `0x168 ANGLE_WR_ERR` | 只用于核对 AXI 写门禁有没有拒绝 Linux 的访问格式；**它不是角表 commit 错误寄存器**。读数后再决定是否 W1C 清除。 |

`0x168` 位域与诊断方法：

```c
uint32_t d = mmio_read32(cbf, CBF20K_REG_ANGLE_WR_ERR);
uint32_t rejected = (d & CBF20K_WR_ERR_COUNT_MASK) >> CBF20K_WR_ERR_COUNT_SHIFT;
int reject_seen = (d & CBF20K_WR_ERR_REJECT_SEEN) != 0;
int zero_strobe_seen = (d & CBF20K_WR_ERR_ZERO_STROBE) != 0;
```

- bit0：至少一笔打到门禁保护字地址的非零部分 `WSTRB` 或未对齐 write_commit 被拒；被拒事务不会执行该寄存器副作用。
- bit1：至少观测到一笔保护字地址 `WSTRB=0`；这是 AXI 空操作，只记录，不加拒绝计数。
- `[31:8]`：拒绝的 accepted write_commit 数，24-bit 饱和；覆盖门禁保护集合里的多个命令/参数地址，不只角表寄存器。
- 写 `0x168=0x00000001` 清 bit0，写 `0x00000002` 清 bit1；在**已保存诊断值且确认可以清状态**后，写 `0x00000100` 可清计数，写 `0x00000103` 可一次清计数和两个状态位。它本身也要求对齐的 32-bit 全字写，不能用 byte/halfword store 清。
- 受控检查可在事务前后读取并比较 `[31:8]`；若 count 增加或 bit0 新置位，说明 PS 的 MMIO 写格式触发门禁，应停止角表 commit，检查是否用了 `volatile uint32_t`/32-bit 对齐访问。**不要把 bit1 单独当作表数据丢失**，它只记录零 strobe 空操作。
- 已验证例：`0x168=0x00000401` 表示拒绝计数 4、bit0 置位、bit1 未置位。

受控联调需清零时，先保存旧值，再用整字 W1C 清 flags 和 count；示例程序不会自动清除诊断记录：

```c
uint32_t diag_before = mmio_read32(io.cbf, CBF20K_REG_ANGLE_WR_ERR);
/* 保存/记录 diag_before 后，人工决定是否清；必须是对齐的 32-bit store。 */
mmio_write32(io.cbf, CBF20K_REG_ANGLE_WR_ERR, UINT32_C(0x00000103));
uint32_t diag_cleared = mmio_read32(io.cbf, CBF20K_REG_ANGLE_WR_ERR);
```

正常情况下 `diag_cleared==0`；若清除与新拒绝同拍，新事件优先，读回可以非 0，应按新故障处理，不要循环清到 0 掩盖问题。


CFG/W2：`0x43C10444` (`ROLL_Q29`) 写 0，`0x43C10448` (`ROLL_SOURCE`) 写本次 target；**不要 pulse legacy `0x43C1044C ROLL_PUSH`**。PS final-angle mode 已将 roll 消费语义归零；写这些字段是保持接口/状态一致，不是再向 FIFO 推一笔 legacy roll。

## 正确写表顺序

### 初始表（每帧/冷启动，target=0）

1. 打开两组映射后先读 `0x08 BUILD_ID`，必须等于本次已刷 bit 的 ID；不符时**任何寄存器都不能写**。再确认 CBF idle (`0x10 bit0=0`)、`0x38 ERROR_STATUS=0`、没有 pending commit、目标版本大于 active version。
2. 设置 20K 输入口径：`0x14=2666`、`0x24=2218112`、`0x18=本次 cadence`。保留应用原有 `INPUT_BASE` 和 frame-id 设置。
3. CBF idle 时写 `0x158=1` 并读回确认；final-angle mode 下写 `0x06C=0`、CFG `ROLL_Q29=0`、CFG `ROLL_SOURCE=0`。初始完整表必须在 `START` 前 active。
4. 写 `0x140=0`、`0x144=新版本号`、`0x100=0`，随后向 `0x160` 连续写 256 个 `int32_t` 的原始 Q3.29 位型。不要交错别的角表写入者。
5. 对 `i=0..255`：写 `0x100=i`，读 `0x15C`，逐项与本地 word 比较。任何一项不一致就**不 commit**。
6. 写一次 `0x148=1`。轮询 `0x14C`、`0x150`、`0x154`，直到 active version/source 对应这次表且 `params_ready=1`；若超时先读状态，不要重发 commit。
7. target=0 且 CBF 仍 idle 时，再用 `0x100=i` + `0x10C` 检查 active bank。全部通过后才允许沿用原有 START 流程。

### 帧运行中的动态更新（target>0）

1. 必须已有 active table (`0x14C.bit0=1`)、mode=1、CBF busy、无 pending commit；version 严格递增。
2. target 用硬件 source 坐标。当前软件参考实现的规则是 `target = ANGLE_ACTIVE_SOURCE(0x154) + cadence`，cadence 读 `0x164`（未锁存时回退读 `0x18`）；target 必须还在未来。不要把 40 kHz raw snapshot 编号直接写入 target，也不要自行再减一次 history delay。
3. C 写入 target/version → 256 项 shadow 表 → 256 项逐字 readback → 单次 commit。PL 会先预取新表对应的参数；到目标边界且 ready 后才原子切换。pending 状态期间不得开始覆盖 shadow bank。
4. 在当前 0x139 板测中，`0x154 ACTIVE_SOURCE` 与“输出记录 source 行号”对齐（已经是 common-delay 后的 source 坐标）。曾按输入 snapshot 语义预测 1190、板帧穷举最佳切换位置为 1200，差 10 正是 common delay；**不要在 C 侧盲目再加/减 10**。以当前寄存器回读和选定 cadence 计算目标，并保留板测证据。
5. 本 harness 的完整表事务实测约 34.7 ms；100/400/800 一些近边界目标曾报 `BAD_OR_STALE_TARGET`，1200 档通过。它说明此 PS 写法目前不适合无优化地每 5 ms 刷一张表，不代表 RTL 的绝对 cadence 上限。正式动态刷新前必须用 Linux C 实现实测 worst-case（生成 + 256 writes + readback + commit + 调度抖动），至少留足提前量。

### 错误/恢复规则

- `0x14C.bit4..7` 或 `[15:8]` 表明角表 transaction 出错；记录原始 `STATUS` 和 last error code。角表 detail flags 用 `0x148=4` 单独 W1P 清除；`CONTROL.CLEAR_ERRORS` 不能代替这个清除。只在确认上一事务已经结束且没有 pending 后清除。
- 全局 `0x38 ERROR_STATUS != 0` 时，示例程序停止写表。按现有错误位定义处理/复位后再继续，不要为了继续运行无条件清零。
- commit 已经发出后 timeout，禁止自动重试 `0x148 bit0`。先查 `0x14C/0x150/0x154`，判定 commit 是仍 pending、已 active 还是被拒。
- 两个进程不能并发写角表寄存器；写者应持有进程互斥锁直到事务完成。

## 从现有 Linux C 程序迁移：应该改哪些位置、何时读写寄存器

### 本节对应的原程序

我核对到的现有 Linux C 程序副本位于 `D:\Prj_2026\23001\linux\20260916`（这是 FPGA 仓库外的参考源码；如果 Linux 同事手上的产品分支更晚，应先确认这些函数是否仍对应）：

- `include/fpga_init.h`：`ddr_cbf_t` 的 CBF 寄存器结构体，目前只定义到 `0x10C ANGLE_READBACK`，`0x140..0x168` 尚未映射。
- `src/fpga_init.c`：建立 `uio_cfb` 子窗口并令 `ptr_ddr_cbf` 指向该窗口；现有 CBF 映射长度 `CFB_SIZE=0x400`，足以覆盖到 `0x168`，不需要新增 UIO 设备或扩大映射。沿用现有 `ptr_ddr_cbf` 时不要再额外加一次 `0x400`；若另一分支直接使用 `0x43C00000` 页基址，则高窗口偏移 `+0x400` 只能加一次。
- `src/beam_down.c`：重点函数是 `S231_CheckHwReady()`、`S231_CalcFrameBytes()`、`S231_GetNreadBytes()`、`S231_ProgramCbf()`、`S231_ProgramCfgFrameParameters()`、`S231_ProgramPlFrameParameters()` 和 `Set_Dsp_TransBuf()`。

这个副本当前仍是 **BUILD_ID `0x124` 的旧口径**：`S231_CheckHwReady()` 对 BUILD_ID 不匹配只打印 warning，且之后可能写 `CONTROL.CLEAR_ERRORS`；`S231_ProgramCbf()` 把 `iq_points` 原样写 `0x14` 并把 `iq_points+1` 写入 `0x18`；帧长计算也仍按旧的单速率公式。因此它是“要修改的旧 C 程序”，不能不改就配 0x140 bit 使用。本文的目标是将其改成 **0x140 + 20 kHz effective 几何 + PS final-angle 整表接口**，而不是把下面可选 smoke-test 整个替换成产品程序。

### 1. 扩展 CBF 结构体，但保留原映射

在 `fpga_init.h` 的 `ddr_cbf_t` 中，保留现有 `0x00..0x10C` 字段及 `RESERVED_A4[23]`，在 `ANGLE_READBACK` 后补齐空洞和新字段。用固定 32 位类型并确保结构体仍以 CBF 高窗口为基址：

```c
/* 0x110..0x13C，共 12 个 32-bit word */
uint32_t RESERVED_110[12];
/* 下列寄存器必须依次对应 0x140..0x168 */
volatile uint32_t ANGLE_TARGET_SOURCE; /* 0x140 */
volatile uint32_t ANGLE_TABLE_VERSION; /* 0x144 */
volatile uint32_t ANGLE_TABLE_COMMAND; /* 0x148, W1P */
volatile uint32_t ANGLE_TABLE_STATUS;  /* 0x14C, RO */
volatile uint32_t ANGLE_ACTIVE_VERSION;/* 0x150, RO */
volatile uint32_t ANGLE_ACTIVE_SOURCE; /* 0x154, RO */
volatile uint32_t ANGLE_SOURCE_MODE;  /* 0x158 */
volatile uint32_t ANGLE_SHADOW_READBACK;/* 0x15C, RO */
volatile uint32_t ANGLE_TABLE_DATA;   /* 0x160, WO */
volatile uint32_t ROLL_INTERVAL_ACTIVE;/* 0x164, RO */
volatile uint32_t ANGLE_WR_ERR;       /* 0x168, R/W1C */
```

字段名前缀可按项目风格调整，但**不要删掉 padding 或改变寄存器顺序**。在结构体外做编译期 `offsetof` 检查，至少断言 `ANGLE_TARGET_SOURCE==0x140`、`ANGLE_TABLE_DATA==0x160`、`ANGLE_WR_ERR==0x168`；若工程暂时不是 C11，用工程支持的 typedef-char 编译期断言；至少也要在启动时检查这些偏移并在不匹配时硬停止。旧结构体使用 `unsigned int` 时也要确认目标 ABI 中它恰为 32 位。

`fpga_init.c` 原有 UIO 子窗口映射可以继续用。检查映射成功和长度的逻辑仍保留；新增寄存器通过 `ptr_ddr_cbf->字段` 访问，不要另开一条 `/dev/mem` 映射造成两个软件指针指向同一组寄存器。

### 2. 先把“硬件版本门禁”从提示改成硬停止

在 `beam_down.c`：

1. 把 `S231_CBF_BUILD_ID_VALUE` 从旧的 `0x124` 改为本次实际交付 bit 的 BUILD_ID（目标 0x140 bit 时应核实并使用 `0x140`）。不要只改注释或复用旧常量。
2. 在 `S231_CheckHwReady()` 里，`MAGIC` 检查后立即比较 BUILD_ID；不相等就返回 `FAIL`。**在该比较之前不得写任何 CBF 寄存器**，包括 `CONTROL.CLEAR_ERRORS`、中断清除/使能和帧参数。
3. 原函数现在是“BUILD_ID mismatch 只 warning”，必须改成硬门禁。还要把 `STATUS.ERROR` 自动清除改成显式诊断流程：先读并记录 `STATUS`、`ERROR_STATUS(0x38)`、`ANGLE_TABLE_STATUS(0x14C)`、`ANGLE_WR_ERR(0x168)`；确认错误原因及清除语义后，才由恢复代码有条件清除。版本不符时不能进入清错路径。

建议启动前做一次只读快照并落日志：`MAGIC`、`BUILD_ID`、`STATUS`、`0x38`、`0x14C`、`0x150`、`0x154`、`0x158`、`0x164`、`0x168`。`0x14C` 的角表 sticky flags 与 `CONTROL.CLEAR_ERRORS` 不是同一套清除机制。

### 3. 把 raw IQ 点数和 20 kHz effective 点数拆成两个变量

现有 `Set_Dsp_TransBuf()` 只用一个 `iq_points` 同时计算 CBF 输入、帧长度和 NREAD 长度；20 kHz 模式不能继续这样做。建议明确命名：

```c
raw_iq_points       = iq_payload_len / 832U;       /* 2666 */
effective_iq_points = (raw_iq_points + 1U) / 2U;  /* ceil(2666/2)=1333 */
output_snapshots    = effective_iq_points - 10U;  /* HISTORY_DELAY=10 => 1323 */
records             = output_snapshots * 256U;    /* 338688 */
beam_bytes          = records * 24U;               /* 8128512 */
frame_bytes         = 36882U + beam_bytes;         /* 8165394，物理有效帧长度 */
dma_bytes           = ALIGN_UP(frame_bytes, 8U);   /* 8165400 */
read_bytes          = ALIGN_UP(frame_bytes, 256U); /* 8165632 */
```

这里的 `36882`、`36856` 等固定协议开销应从 `docs/20K基线口径_20261012.md` 和该基线帧头验收口径维护，不要继续沿用旧函数中 `3730 + beam_bytes` 的旧帧几何。该 20 kHz 基线还要求帧头 `frame_length=physical_frame_bytes-8`、`BeamDataTotalSize=36856+beam_bytes`；更新 `S231_BuildFrameHeader()` 里对应字段时要与完整基线一致。

按上面拆分后，各调用的语义是：

- `S231_ProgramCbf(..., raw_iq_points)`：CBF `0x14 IQ_POINTS` **仍写 2666 raw**，`0x24 INPUT_BYTES` 写完整 2,218,112 raw IQ 字节；输入仍按现有 IQA/IQB 物理地址和乒乓缓冲机制，不要把测试地址硬编码成生产地址，也不要在 Linux 侧先抽行。
- `S231_CalcFrameBytes(effective_iq_points, ...)`：或者增加独立的 `S231_Calc20kFrameBytes()`，只用 1333 effective 点计算 1323 输出 snapshot、338688 条记录和帧长。建议保留旧 40 kHz/21 点测试分支，不要用一个新公式悄悄改变所有旧模式。
- `S231_GetNreadBytes()`：正常 20 kHz 帧依据新的物理 `frame_bytes` 做 256 B 对齐；既有 21 点固定 4 MiB 测试特例继续按 raw 输入模式识别，勿把它误判成 20 kHz effective 几何。
- 分开传递 `frame_bytes`、`dma_bytes`、`read_bytes`：W2/帧协议长度用物理帧长，DMA SG BTT 用 8 B 对齐长度，NREAD 区准备和读回长度用 256 B 对齐长度。不要把“对齐后搬运长度”写进帧头，也不要用它与有效帧逐字节比较。
`Set_Dsp_TransBuf()` 中的关键数据流应明确成下面这种“raw 点数只给 CBF reader、effective 点数只给输出几何”的分支；这是改旧函数的骨架，不是另一套独立应用：

```c
if (mode_20k) {
    raw_iq_points = iq_payload_len / S231_IQ_BYTES_PER_POINT;
    if ((raw_iq_points != 2666U) || (iq_payload_len != 2218112U)) return;
    effective_iq_points = (raw_iq_points + 1U) / 2U;
    if (S231_Calc20kFrameBytes(effective_iq_points,
                               &frame_bytes, &dma_bytes, &beam_bytes) != OK) return;
} else {
    raw_iq_points = iq_payload_len / S231_IQ_BYTES_PER_POINT;
    /* 保留原非 20 kHz / 21 点测试路径，不要被新几何改写。 */
    if (S231_CalcLegacyFrameBytes(raw_iq_points,
                                  &frame_bytes, &dma_bytes, &beam_bytes) != OK) return;
}
if (S231_GetNreadBytes(raw_iq_points, frame_bytes, &read_bytes) != OK) return;
/* 配 CBF 时仍传 raw_iq_points；不可传 effective_iq_points。 */
```

如果项目选择原地修改 `S231_CalcFrameBytes()`，也要让调用点的参数名和注释体现传的是 `effective_iq_points`；更稳妥是新增 `S231_Calc20kFrameBytes()`，按 mode 显式分流，避免静默改变既有 40 kHz/21 点行为。

启动前加硬断言：本模式应同时满足 `raw_iq_points==2666`、`iq_payload_len==2218112`、`effective_iq_points==1333`、`output_snapshots==1323`、`records==338688`、`frame_bytes==8165394`、`dma_bytes==8165400`、`read_bytes==8165632`。任一不符就拒绝启动，避免尺寸错了仍触发 PL/DMA。

### 4. 在旧帧参数函数中切换到“PS final-angle”语义

现有 `S231_ProgramCfgFrameParameters()` 会从 `Roll_Sequential_Value[]` / `Roll_Value` 计算一个 roll Q3.29，然后写 CFG `roll_update_q29 (0x44)`、`roll_update_source (0x48)` 并 pulse `roll_update_push (0x4C)=1`。这条是旧的逐帧 roll 参数推送，不等同于新版 256 角表事务。

在 final-angle 模式下应增加明确分支：

- `ANGLE_SOURCE_MODE(0x158)=1` 且读回确认后，**不要再把旧 roll 叠加到角表**。CBF `ROLL_SIGN(0x6C)=0`；CFG `roll_update_q29=0`、`roll_update_source=本次表 target source`（初始表为 0），但**不写 `roll_update_push=1`**。如果 CFG push 寄存器必须保持某个 idle 值，按现有 RTL/CFG 定义处理，不能把每帧的旧 roll pulse 留在新模式里。
- legacy mode (`0x158=0`) 才保留现有 `S231_RadiansToQ29()` + CFG roll push 行为。该函数是把**一个 roll 浮点数**转成 Q3.29，不是产生 256 个波束最终角；不要把它套 256 次或把 `Beam_Num` / 起止角拿来拼表。
- 把角表 writer 接到业务算法真正生成的 `int32_t final_angle_q29[256]`（signed Q3.29 radians）上。当前核对到的 C 副本明确注释“当前没有 256 点 Q3.29 角度表数据源”，因此如果目标分支仍无该数组，就必须先由 Linux 业务/算法负责人提供实际数组产生位置；不能用示例夹具冒充实时算法。

### 5. 按现有 `Set_Dsp_TransBuf()` 流程安排配置和 START

原流程大致是：计算 IQ/frame/NREAD → `S231_CheckHwReady()` → 拷 IQ/建头/清 NREAD → `S231_ProgramPlFrameParameters()` → `S231_ProgramW2()` → `S231_ProgramCbf()` → arm DMA → 等待 BD → prepare IRQ → `CONTROL.START`。

建议将“只配置，不启动”与“启动”明确分开，并按以下阶段调整（不必照搬函数名）：

**A. 冷启动/首次帧，初始表 `target=0`（CBF idle 时完成）：**

1. 完成 BUILD_ID 硬门禁；只读检查 `STATUS.BUSY=0`、`0x38=0`、`0x14C.bit2 COMMIT_PENDING=0`，保存 `0x168` 原值。确认该 0x140 bit 的 angle mode 仍 idle；若角表状态残留，先按错误恢复规则处理，不能直接覆盖。
2. 计算 raw/effective/长度并准备 IQ、PS 帧参数、NREAD 缓冲；确认原有 IQA/IQB 乒乓地址、W2/DMA 对应帧号行为没有被改坏。
3. 写 CBF 静态输入寄存器：`0x14=2666`、`0x18=cadence`、`0x20=本帧 IQ 物理基址`、`0x24=2218112`、`0x28=帧号`、`0x2C=原格式字`，以及 `0x6C=0`。整字写后用读回检查可读字段。`0x18` 必须先于 angle commit 设置，因为它定义 effective/source cadence；`0x164` 是 START 时锁存的当前帧 active cadence，应在 START 后读回确认。
4. idle 且无 pending 时写 `0x158=1` 并立即读回；这是模式切换，不是每帧重复写的启动命令。
5. 写 `0x140=0`、`0x144=新版本`、`0x100=0`，向 `0x160` 连续整字写 256 个角。之后逐项 `0x100=i`、读 `0x15C` 对比；通过后 `0x148=1` 只提交一次。轮询 `0x14C/0x150/0x154` 确认 `ACTIVE_VALID`、版本/source 为目标表、`PARAMS_READY=1`。在 CBF idle 下检查 `0x100=i` + `0x10C` 的 active 表读回与期望表相符。
6. 然后才写 W2 参数、arm DMA、等待当前程序要求的 BD 准备时间、准备 IRQ，最后由原来的 START 点写 `CONTROL.START`。START 后读 `0x10 STATUS`、`0x30`、`0x34`、`0x3C`、`0x164`；只有完成本帧并确认不 busy 后才开始下一帧。

因此对当前旧实现，实际代码整理建议是：将 `S231_ProgramCbf()`（只写配置，本身不发 START）移到 `S231_ProgramPlFrameParameters()` 之前，或把它拆成 `ProgramCbfInputAndCadence()` 与其他配置函数；保证 angle writer 运行前 `0x18` 已写好。`CONTROL.START` 仍保持最后触发，不能因为新增角表函数而提前。

**B. 运行中更新表 `target>0`（与每帧启动路径分离）：**

1. 由单一 writer 线程/任务持有互斥锁，读 `STATUS`、`0x14C`、`0x150`、`0x154`、`0x164`，确认 CBF busy、已有 active table、`mode=1`、无 pending 且 shadow writable。
2. 计算 `target_source = ANGLE_ACTIVE_SOURCE + ROLL_INTERVAL_ACTIVE`（`0x164==0` 或尚未锁存时才回退读 `0x18`）。target 必须仍在未来且满足 RTL target 校验；版本严格大于 `0x150`。使用 target 对应的真实 256 项最终角。
3. 写 `0x140=target_source`、`0x144=version`、`0x100=0`、连续写 256 个 `0x160`，逐项读回 `0x15C`。全部匹配后向 `0x148` 写 `1` 一次。
4. 轮询只读 `0x14C/0x150/0x154`；直到 pending 清除、active version/source 到达预期、ready 置位，或出现 sticky error/超时。提交后 timeout **不能重发 commit**，也不能开始覆盖 shadow 表；先读状态判明事务是否还在飞或已经切换。
5. 整个 256 写+256 读回+commit 当前 harness 实测约 34.7 ms。名义 100 effective 点虽对应 5 ms，不能据此声称 C 进程能每 5 ms 更新完一张表；应在目标 Linux 上测量总耗时和调度抖动，再选足够远的未来 target 或优化 MMIO/readback 实现。

动态表 writer 不应每次无条件塞进 `Set_Dsp_TransBuf()` 的 per-frame pre-START 阶段：该阶段是帧间 idle 配置点，不满足“CBF busy + future target”的运行中更新契约。首次表和动态更新需要两条不同的状态路径。

### 6. 每个角表寄存器的读写时机速查

| 寄存器 | 什么时候写/读 | 读写后判据 / 禁止事项 |
|---|---|---|
| `0x08 BUILD_ID` | 程序初始化及每次新硬件 session 开始时读；所有 CBF 写之前检查 | 必须等于交付 bit ID；不符立即停止，不能先清错/开中断再说 |
| `0x0C CONTROL` | 仅在全部配置完成、DMA 已 arm、IRQ 已准备后，于启动流程最后写 `START`；清全局错误仅在保存现场并确认恢复步骤后写 `CLEAR_ERRORS` | 不要因 BUILD_ID 不符而写；命令位按 RTL 定义写，不要用无意的读改写覆盖整字 |
| `0x10 STATUS`、`0x38 ERROR_STATUS` | 初始化、配置前、START 前、运行轮询和异常退出时读 | BUSY 时不得改模式/重配表；错误先保存再处理，不要在 `CheckHwReady` 自动抹掉 |
| `0x14 IQ_POINTS` | 每帧 START 前写 raw=`2666`，可读回核对 | 不写 1333；它不是 effective 点数 |
| `0x18 ROLL_INTERVAL` | 每帧 START 前写选定 cadence；角表 target 计算前先完成配置 | effective/source 坐标单位；与 `0x164` 锁存值保持同一口径 |
| `0x1C HISTORY_DELAY` | 启动时/版本验收时读 | 应为 10；effective 输出 `1333-10=1323`，target 不要再盲减 10 |
| `0x20/0x24/0x28/0x2C` | 每帧 START 前写输入地址、raw 字节数、帧号、格式 | `INPUT_BASE` 用本帧已分配 IQA/IQB 物理地址；完整长度 2,218,112；整字对齐 |
| `0x6C ROLL_SIGN` | final-angle mode 初始化/每帧参数配置时写 0 | 禁止让 PL 对最终角再做旧 roll 正负号处理 |
| `0x100 ANGLE_INDEX` | 写表前写 0；shadow/active readback 前逐项写 0..255 | 索引改变后再读对应 readback；不要多个 writer 并发改 index |
| `0x104/0x108` legacy 单角口 | final-angle mode 不写 | 只给旧单角兼容流程；不可当 256 项 commit |
| `0x10C ANGLE_READBACK` | 初始表 commit active 后、CBF idle 时逐项核对 active bank | 与 `0x15C` 不同：前者是 active，后者是 shadow |
| `0x140 TARGET_SOURCE` | 每张表写数据前写；首次为 0，运行更新为合法未来 source | 不接受 raw IQ 行号；不要随意减 common/history delay |
| `0x144 VERSION` | 每张表写数据前写非零递增版本 | 激活后用 `0x150` ACK；不可重复使用旧版本 |
| `0x148 COMMAND` | 仅在事务状态确认后按需写 `1/2/4` | W1P；commit/abort/clear 各自单次写一个 bit；commit 超时不能重发 |
| `0x14C TABLE_STATUS` | 覆盖 shadow 前、commit 后、动态等待期间读 | bit1 writable 才写；bit2 pending 时不能再装表；bit4..7/错误码必须记录处理 |
| `0x150/0x154 ACTIVE_VERSION/SOURCE` | 写表前读当前状态，commit 后轮询 ACK，动态更新时计算下一 target | 只读；source 为硬件坐标，不是 raw 行号 |
| `0x158 SOURCE_MODE` | 首次切换时要求 idle 且无 pending，写 1 后立即读回 | 运行中禁止切换；不是每帧要重复写的 pulse |
| `0x15C SHADOW_READBACK` | 写 `0x100=i` 后读，commit 前逐项 256 次核对 | 不能用 active readback `0x10C` 替代 |
| `0x160 TABLE_DATA` | `0x100=0` 后连续写 256 个整字 | auto-index；不中断、不插其他角表写入，不写 float 位型 |
| `0x164 INTERVAL_ACTIVE` | START 后读本帧锁存 cadence；动态 writer 每次取 active cadence | 未锁存才回退 `0x18`；只读 |
| `0x168 ANGLE_WR_ERR` | 写表事务前读并保存基线，事务后再读差异 | count 增长或 bit0 新置位就停止；先诊断，不能用清零掩盖访问宽度错误 |

### 7. 接入前的验收门禁

Linux 程序完成修改后，不以“C 编译通过”作为交付通过。至少做：

1. 对照表检查 `offsetof`，在目标 ARM ABI 编译；确认所有 CBF MMIO 访问均为 `volatile uint32_t` aligned word access，并且没有 byte/halfword/packed struct 写。
2. 空闲板上只读检查 BUILD_ID、MAGIC、HISTORY_DELAY、ANGLE_SOURCE_MODE、table status、diagnostic；版本不符做负向测试，证明不会触碰 CONTROL 或任何参数寄存器。
3. 初始表事务逐项 shadow readback 256/256，单次 commit 后 active readback 256/256；保存完整版本/source/status/error/耗时日志。
4. 20 kHz 帧至少核对本节列出的 raw/effective 点数、输入长度、输出 snapshots、record count、物理 frame bytes、DMA padded bytes、NREAD padded bytes，以及帧头字段；与 `docs/20K基线口径_20261012.md` / 0x139 golden evidence 对账。
5. 运行中换表用正向目标和过近/过期目标反向用例；验证错误状态、commit timeout、进程退出和 mutex 释放时都不会重复 commit、误覆盖 active 表或启动半配置帧。
6. 在目标 ARM Linux 上记录写 256 项、读回 256 项、commit 等待、整个事务和调度抖动的最大耗时；按实测值设置 target 提前量，不能只凭桌面机测试。
## 附：独立 C 语言联调示例（可选，不是迁移前提）

下列文件用于接口联调和查表，不是要求 Linux 同事改用这套独立程序；产品改造应在上面列出的原有业务 C 函数中完成。`cbf20k_angle_table.c` 不会替代 `beam_down.c` 的 IQ/DMA/W2/NREAD/IRQ 生命周期。

- [`cbf20k_ps_params.h`](cbf20k_ps_params.h)：地址、offset、位定义、20K raw/effective 常量。
- [`cbf20k_angle_table.c`](cbf20k_angle_table.c)：可编译的 Linux C 示例，`mmap` 两个 high-window、做 BUILD_ID 门禁、设置 raw 20K 配置、写 256 项表、逐字 shadow readback、单次 commit 并等 active/ready。
- [`reference_production_angles_0x139_q29.mem`](reference_production_angles_0x139_q29.mem)：0x139 板测所用生产角表的**参考夹具**（MD5 `746ec8e425406b35945ace94dee06a31`），只用于接口联调/复现；生产 PS 程序应传入自己实时算法算出的最终角数组，不能把本夹具当成动态选角算法。
- [`ps_20k_register_delta.csv`](ps_20k_register_delta.csv)：20K PS 参数变化/不变化对照。

在 PS Linux 交叉或原生编译示例：

```sh
gcc -std=c11 -Wall -Wextra -O2 -o cbf20k_angle_table cbf20k_angle_table.c
```

首次装载（CBF idle、版本号按 `0x150` 读回后递增；下面以 0x139 板测基线为例）：

```sh
sudo ./cbf20k_angle_table \
  ./reference_production_angles_0x139_q29.mem \
  0x139 0 1 100
```

- `0x139` 必须替换成板上实际 `BUILD_ID`；交付 0x140 bit 后也只有在板上读回 0x140 且本版 interface 对账后才能传 `0x140`。
- `target=0` 表示初始表；`version=1` 只适用于 active version 尚为 0 的新复位状态，否则必须传更大的版本。
- `interval=100` 是 5 ms 的名义 20 kHz cadence 示例，**不是**承诺当前完整表写流程能每 5 ms 跑一遍。真实 schedule 以 CBF 的 active cadence 和板测实时预算为准。
- 示例不会发 CBF START；表成功后由现有 Linux 帧启动代码接续。
- 动态更新时调用同一程序/函数，传 `target_source>0`、单调递增 version、当前有效 cadence；该调用只在 CBF 正运行且下一个目标仍未来时才接受。

若业务算法已有 `int32_t angle_q29[256]`，不要先写文件再读回；把示例 `write_final_angle_table()` 接到应用内部数组即可。不要把 Python helper 搬到板端依赖链中。

## 20K 验收读回建议

完成一个帧后至少记录并检查：

- `BUILD_ID`、`0x14=2666`、`0x24=2218112`、`0x18`、`0x164`；
- `0x158=1`、`0x150` version、`0x154` active source、`0x14C` 无错误且 active-valid；
- `0x30 OUTPUT_VALID_SNAPSHOTS=1323`、`0x3C SNAPSHOT=1332`、`0x34 FRAME_BYTES=8,165,394`、帧内 records `338,688`；
- 输入 raw IQ 源地址/长度不变；`0x64 FRAME_CYCLES` 仅作性能观测；
- 帧 metadata sample rate=20,000 Hz；原始输入/manifest 仍标 40,000 Hz。

`docs/20K基线口径_20261012.md` 是 0x139 的已测口径依据；0x139 数值对账为 PASS。0x139 的 post-route timing 曾有轻微负 slack，因此不是 timing-qualified 交付 bit；当前正在后台生成的 0x140 需单独等最终 route timing gate。

## 参考源文件

- `MBF_test_srio.srcs/sources_1/new/cbf/cbf256_hw_map.vh`：寄存器宏、CBF base、角表 offset。
- `MBF_test_srio.srcs/sources_1/new/cbf/cbf256_axil_regs.sv`：AXI-Lite 写译码、shadow bitmap、W1P commit/status/readback。
- `MBF_test_srio.srcs/sources_1/new/cbf/cbf256_param_gen.sv`：双 BRAM bank、legacy 与 PS shadow write 的区分。
- `MBF_test_srio.srcs/sources_1/new/integration/s231_cbf_top.sv`：raw/effective snapshot、参数预取与边界切换。
- `scripts/board/angle_table.py`：当前已验证 writer 的事务顺序/门禁（本交接的 C 版遵循该协议，不要求 Linux 安装 Python）。
- `docs/20K基线口径_20261012.md` 与 `docs/evidence/0x139_iq20k_board_20261012/`：板测数值/角表时序证据。
