# 23001 PTP 项目 · 交付存档

**日期**：2026-11-26
**目标板**：FMQL7045（双网口 + 串口）
**目标**：让板子成为可被 PTP 同步的时钟设备（PL 打时间戳，PS 算偏移并回写校正）

> 这个文件夹是**自包含**的：内核改动、编译产物、设备树、用户态工具、验证记录、
> 踩过的坑全在里面。换一个 agent 接手，只读这个文件夹就能继续干。
>
> **第一次接手？先读 [`交接可读\00_从这里开始.md`](交接可读/00_从这里开始.md)，15 分钟上手。**

---

## 一、当前状态

### 已完成并上板验证

| 项 | 状态 | 证据 |
|---|---|---|
| PL PTP 驱动内置进内核（`CONFIG_PL_PTP=y`） | ✅ | `System.map` 8 个 `pl_ptp_kernel_*` 符号 |
| `eth0` 走 PL PTP 后端，`eth1` 不受影响 | ✅ | dmesg + `ethtool -T` 两个口对比 |
| `SIOCSHWTSTAMP` 配置入口 | ✅ | `hwtstamp_test eth0` 成功、`eth1` 返回 `EOPNOTSUPP` |
| FIFO 读取 / POP / CTRL / PHC | ✅ | `pl-ptp-dump` 各命令 |
| **TX 时间戳全链路**（FIFO → skb → socket） | ✅ | `ptp_send` 收到 `1.000000000` |
| **RX 时间戳全链路**（GMII → FIFO → skb → socket） | ✅ | `ptp_l2_rx` 收到真实 PHC 时间戳 `69.913727032` |
| 四字段匹配对**真实记录**有效 | ✅ | ptp4l 做 MASTER 零 `ts miss` |
| TX 时间戳及时送达（不被 40ms 合并拖后） | ✅ | ptp4l 稳定 MASTER，不 FAULTY |

### 未完成

| 项 | 说明 |
|---|---|
| **双板主从联调** | 唯一剩下的里程碑。软件链路已全部就绪，只差两台设备互相同步 |
| PL 真实监听的**精度**评估 | 目前只验证"能通"，没有测量 ns 级误差 |
| 系统时间同步 | 可选。需要 `phc2sys -s /dev/ptp0 -c CLOCK_REALTIME -w -m` |

---

## 二、系统全貌

```
外部设备 / 另一块 FMQL7045（主）
        │ PL 网口（RGMII）
   gmii-to-rgmii（PL 内的 IP）
        │ GMII
        ├──→ PS GMAC0 e0047000 ──→ Linux eth0 ──→ ptp4l
        └──→ PL PTP Monitor ──→ RX/TX 时间戳 FIFO
                                     │
                              pl_ptp（内核内置）
                                     │
                              CTRL / PHC（0x43C60000）
                                     ↑
                     ptp4l 算偏移 → adjtime/adjfine → 回写 PL
```

### 网口映射（**必须记牢，踩过坑**）

| 物理口 | 控制器 | MAC | Linux 名 | IP | 特征 |
|---|---|---|---|---|---|
| **PL 网口** | `0xE0047000` | `00:01:02:03:04:05` | **`eth0`** | `192.168.1.4` | 设备树里带 `gmii-to-rgmii` |
| **PS 网口** | `0xE0049000` | `00:01:02:03:04:06` | **`eth1`** | `192.168.0.4` | 直连 RGMII，无转换器 |

**判据只有一个**：设备树里 mdio 下挂 `gmii-to-rgmii` 的那个节点就是 PL 网口。
**不要用 `eth0`/`eth1` 认口**——名字会随 probe 顺序变化（见第六节陷阱 1）。

### PL PTP 寄存器（1009 版）

| 用途 | 地址 | 说明 |
|---|---|---|
| RX FIFO | `0x43C40000` | `+0x00 ID / +0x04 STATUS / +0x08~24 WORD0~7 / +0x28 POP` |
| TX FIFO | `0x43C50000` | 同上 |
| CTRL / PHC | `0x43C60000` | `DEVICE_ID=0x50545031`、`VERSION=0x00010000`、`CAPABILITY=0x3f` |

FIFO 状态位：`bit0 record_ready`、`bit1 empty`、`bit2 full`、`bit3 overflow`。
**当前 RTL 没有中断**，驱动靠轮询。

---

## 三、目录结构

```
ptp20261126\
├── README.md                  ← 本文件，总览与索引
│
├── 交接可读\                   ← ★ 交接文档，第一次接手从这里进
│   ├── 00_从这里开始.md            15 分钟五步上手
│   ├── 01_改动清单与验证记录.md      改了哪些文件 + 全部验证结果
│   ├── 02_目录与文件说明.md          逐文件说明
│   ├── 03_交接指南.md               环境/代码地图/命令/排错决策树/禁忌
│   ├── 04_决策与取舍.md             12 条设计决策 + 否决过的方案
│   ├── 05_现场状态.md               会变的东西：IP、接线、协作分工
│   ├── 06_实现原理详解.md           学习用：原理、设计决策、调试方法论
│   ├── check-vm.sh                 编译机自检脚本
│   └── check-board.sh              板端自检脚本
│
├── 协议文档\                   ← 原始设计资料
│   ├── PTP同步寄存器_实现ToD_PHC接口_1009.xlsx   ★ 寄存器权威定义
│   ├── ps设计_新版修订.txt
│   ├── PTP方案设计解读_补充_新版修订.txt
│   └── PTP同步方案及时间规划_新版修订说明.docx
│
├── tftp固件包\                 ← ★ 纯部署包，整个目录可当 TFTP 根目录
│   ├── zImage / system.dtb    烧录用（文件名不要改）
│   ├── 验证工具 5 个            hwtstamp_test / ptp_send / ptp_l2_rx / ptp_rx_test / pl-ptp-dump
│   ├── S40ptpnet             按 MAC 固定网口名与 IP
│   ├── ptp4l.zip             linuxptp 源码（自行编译，包内无二进制）
│   └── md5sum.txt           tftp 走 UDP，务必校验
│
├── kernel\                    改动的内核源码（按内核树相对路径存放）
│   ├── drivers\ptp\pl_ptp.c            PL PTP 驱动（内置版，权威）
│   ├── drivers\ptp\Kconfig / Makefile
│   ├── include\linux\pl_ptp.h          内核侧接口（8 个函数）
│   ├── include\uapi\linux\pl_ptp.h     ABI（结构体 + ioctl）
│   ├── include\linux\stmmac.h          plat_stmmacenet_data 加 has_pl_ptp
│   ├── drivers\net\...\stmmac\         4 个 stmmac 文件（含时间戳接入）
│   └── config.ptp01                    .config（ARM + CONFIG_PL_PTP=y）
│
├── kernel-image\              编译产物
│   ├── zImage                 3,986,824 字节
│   └── System.map             符号核对用
│
├── dt\                        设备树
│   ├── system.dts             23,233 字节（含 pl-ptp phandle）
│   ├── system.dtb             19,679 字节
│   └── *.bak-20261126         改动前备份
│
├── pl-ptp-driver\             驱动源码（模块版基线）+ 文档 + 调试工具
├── ptp4l\                     linuxptp 4.4 交叉编译产物 + 配置
├── tools\                     自制的验证工具（源码 + ARM 可执行）
├── net\                       S40ptpnet（按 MAC 固定网口名与 IP）
├── patches\                   5 个独立内核补丁（+463 / -4）
└── ptp4l.zip                  原始 linuxptp-4.4 源码包
```

---

## 四、快速上手

### 烧写到板子

| 文件 | 用途 |
|---|---|
| `kernel-image\zImage` | 内核，按你现有方式烧（u-boot 里固化了启动方式） |
| `dt\system.dtb` | 设备树 |

> **不要再 `insmod pl_ptp.ko`**——驱动已内置，重复加载会冲突。
> `pl-ptp-driver\build-output\pl_ptp.ko` 只是模块时代的历史产物。

### 板上验证（顺序不能乱）

```bash
# 0. 一键自检
sh /test/check-board.sh

# 1. 确认内核版本
dmesg | grep "build tag"
#   期望: PL PTP build tag 20261126-rc1 (built-in, no debug prints)

# 2. 看设备与能力
ls -l /dev/pl-ptp /dev/ptp0
ethtool -T eth0          # 应有 hardware-transmit/receive/raw-clock，PHC index 0
ethtool -T eth1          # 应没有 hardware 项

# 3. 开关时间戳（ptp4l 也会做，手动测时用）
./tools/hwtstamp_test eth0

# 4. 直接跑 PTP 主时钟
./ptp4l/ptp4l -i eth0 -m -H -2
#   约 6 秒后变成 MASTER，之后不应出现 timed out / FAULTY
```

### 重新编译内核

```bash
ssh fmsh@<VM_IP>            # 密码 fmsh
cd /home/fmsh/FMQL45/202610_new_fir/FMQL-Linux-SDK-Prj-20220223
source env.sh               # ← 必须！否则 ARCH 会变成 x86
cd linux-4.14.55-fmsh-ptp01
make -j$(nproc) zImage
```

产物：`arch/arm/boot/zImage`、`System.map`、`vmlinux`

**基线内核 `linux-4.14.55-fmsh` 一个字节都不能动。**

编译前可以先跑 `check-vm.sh` 确认源码树健康。

---

## 五、关键事实速查

| 项 | 值 |
|---|---|
| 目标内核版本 | `4.14.55-fmsh20220223` |
| 交叉编译器 | Linaro GCC 7.3.1 20180425，`ARCH=arm` |
| 基线内核 | `linux-4.14.55-fmsh`（**禁止修改**） |
| 开发副本 | `linux-4.14.55-fmsh-ptp01` |
| 内核 .config 关键项 | `CONFIG_PL_PTP=y`、`STMMAC_ETH=y`、`PTP_1588_CLOCK=y`、`MOTORCOMM_PHY=y` |
| PHC 设备 | `/dev/ptp0`（`clock_name=pl-ptp`），`/dev/pl-ptp`（ioctl 调试口） |
| ptp4l 参数 | `-i eth0 -m -H -2`（`-2` = UDP/IPv4） |
| 时间戳匹配键 | `(messageType, domainNumber, sequenceId, sourcePortIdentity)` 四字段全等 |
| 最终 zImage | 3,986,824 字节（基线 3,983,472） |
| 内核改动量 | 11 个文件，stmmac 部分 +463 / -4 |

---

## 六、已知陷阱（**接手必读**）

### 陷阱 1：`eth0`/`eth1` 名字会变

Linux 按 probe 顺序分配网口名。如果在 `stmmac_dvr_probe()` 里返回
`-EPROBE_DEFER`（等 `pl_ptp` 就绪），`e0047000` 会晚一步注册，
`e0049000` 抢先拿走 `eth0`，两个口名字互换——按名字配的 IP 全落到错误的口上。

**现状**：probe 不再 defer，改在 `ndo_open` 时检查后端，名字已稳定。
**但任何时候都要用 MAC 认口**，别信名字。`net\S40ptpnet` 就是干这个的。

### 陷阱 2：`source env.sh` 不能漏

漏了它，`make olddefconfig` 会按宿主机架构（x86_64）重算 `.config`，
把 ARM 配置整个毁掉，并引入 x86 才有的 `CONFIG_UNWINDER_ORC`，
报一个完全误导人的 `libelf-dev` 错误。详见 `01_改动清单与验证记录.md`。

**所有构建脚本必须**：`cd $SDK && source env.sh && 断言 ARCH=arm` 之后再 `make`。

### 陷阱 3：不要用 `build.sh`

SDK 的 `build.sh` 里 `KERNEL_DIR` 指向**基线内核**，跑它会把基线重编一遍，
`ptp01` 一行不动。必须显式进 `linux-4.14.55-fmsh-ptp01` 再 `make`。

### 陷阱 4：TX 完成中断被合并 40ms

`STMMAC_COAL_TX_TIMER = 40000`（微秒）。报文发出后要等最多 40ms 才跑
`stmmac_tx_clean`，硬件时间戳才回填。而 ptp4l 默认 `tx_timestamp_timeout` 只有
10ms，等不到就判 `send sync failed` → FAULTY。

**修复**：开启 TX 时间戳时把 `tx_coal_frames` 置 0，让每帧都走 `set_tx_ic()`
分支（完成即中断）。已在 `stmmac_pl_ptp_hwtstamp_ioctl()` 里实现。

### 陷阱 5：解析器必须校验 UDP 端口

早期版本只判断"IP 协议号是不是 UDP"，导致**任何 UDP 包**（SSDP/mDNS/NetBIOS）
都被当成 PTP 解析，产生 `type=0x04`（PTP 保留值）这类假 miss。

**已修**：只认 UDP 319/320，且 PTP 版本必须为 2。

### 陷阱 6：两块板的 MAC 相同

设备树里 `mac-address` 是写死的 `00:01:02:03:04:05`。两块板烧同一个 dtb →
**clockIdentity 相同** → BMCA 靠 MAC 裁决主从时会打平。

**双板测试必须用 `master.cfg`（priority1 0）/ `slave.cfg`（slaveOnly 1）强制角色**，
不要依赖自动选举。

---

## 七、待办（按优先级）

1. **双板主从联调**（唯一剩下的主体工作）
   ```text
   ① 两块板都烧 3,986,824
   ② PL 口 ↔ PL 口 直连
   ③ 主板 eth0 = 192.168.1.4，从板 = 192.168.1.5
   ④ 主板: ./ptp4l -i eth0 -m -H -2 -f master.cfg
   ⑤ 从板: ./ptp4l -i eth0 -m -H -2 -f slave.cfg
   ```
   成功判据：从板出现 `UNCALIBRATED to SLAVE on MASTER_CLOCK_SELECTED`，
   然后 `master offset` 从百万级降到几十~几百纳秒，`freq` 收敛。

2. 精度评估：用示波器 / 1PPS 测真实误差

3. 系统时间同步（可选）：`phc2sys -s /dev/ptp0 -c CLOCK_REALTIME -w -m`

4. 两块板 MAC 规范化：给其中一块板烧不同的 `mac-address`

---

## 八、文档索引

| 文档 | 什么时候看 |
|---|---|
| `交接可读\00_从这里开始.md` | **第一次接手**，按顺序做完五步 |
| `交接可读\01_改动清单与验证记录.md` | 想知道改了哪些文件、当初怎么验证的、踩过什么坑 |
| `交接可读\02_目录与文件说明.md` | 找某个文件是干什么的 |
| `交接可读\03_交接指南.md` | 要动手了：环境、代码地图、命令、排错决策树、禁忌 |
| `交接可读\04_决策与取舍.md` | **要改代码之前**：为什么这么设计、否决过什么 |
| `交接可读\05_现场状态.md` | 连不上环境、找不到板子、网络变了 |
| `交接可读\06_实现原理详解.md` | **想搞懂原理/学习**：PTP 怎么算偏移、为什么这么设计、驱动每处改动的原因、调试方法论 |
| `tftp固件包\README.md` | 要给板子部署/换板时的传输、校验、安装、验证步骤 |
| `协议文档\PTP同步寄存器_..._1009.xlsx` | 寄存器位含义、FIFO 记录解码——硬件侧最终依据 |

### 两个自检脚本（在 `交接可读\` 下）

```bash
# 编译机
scp 交接可读/check-vm.sh fmsh@<VM_IP>:/tmp/ && ssh fmsh@<VM_IP> 'bash /tmp/check-vm.sh'

# 板子
scp 交接可读/check-board.sh root@<板子IP>:/test/ && ssh root@<板子IP> 'sh /test/check-board.sh'
```

---

## 九、术语表

| 术语 | 含义 |
|---|---|
| **PL** | Programmable Logic，FPGA 部分。本项目里负责旁路监听 GMII、打时间戳、维护 PHC |
| **PS** | Processing System，ARM 部分。跑 Linux，负责搬数据、算偏移、回写校正 |
| **GMII / RGMII** | 以太网 MAC 与 PHY 之间的接口标准（RGMII 是精简版，DDR） |
| **gmii-to-rgmii** | PL 里的一个 IP（`xlnx,gmii-to-rgmii-1.0`），把 PS GMAC 的 GMII 转成 RGMII 去接 PL 侧的 PHY。**设备树里挂了这个的 MAC 就是 PL 网口** |
| **PHC** | PTP Hardware Clock。硬件时钟，暴露成 `/dev/ptpN`。本项目里就是 PL 的 `0x43C60000` 那块 |
| **PTP / IEEE 1588** | 精确时间同步协议。报文类型有 Sync / Follow_Up / Delay_Req / Delay_Resp / Announce 等 |
| **ptp4l** | linuxptp 的主程序，实现 PTP 状态机、算偏移、调 PHC |
| **phc2sys** | linuxptp 的辅助程序，把 PHC 时间同步到系统时钟 |
| **domainNumber** | PTP 域号，隔离不同 PTP 网络。默认 0 |
| **sourcePortIdentity** | PTP 头里的 10 字节源端口标识（通常是 MAC + 端口号） |
| **sequenceId** | PTP 报文序号，同一类型内递增 |
| **TAI / tai-utc** | 国际原子时。PL 的 PHC 用 TAI，与 UTC 差 37 秒 |
| **FIFO record** | PL 写进 FIFO 的一条 252 bit 时间戳记录，含时间戳 + 报文元数据 |
| **skb** | `struct sk_buff`，Linux 内核里表示一个网络报文 |
| **hwtstamp** | 硬件时间戳。`SIOCSHWTSTAMP` 是配置它的 ioctl |
| **TTSE** | TDES0 里的一个位，置位后 DMA 会把时间戳写进描述符。PL 方案里不能用 |
| **cmsg / error queue** | socket 的错误队列，硬件时间戳通过 `SCM_TIMESTAMPING` 控制消息送上来 |
| **BMCA** | Best Master Clock Algorithm，PTP 自动选主从的算法 |
| **clockIdentity** | 时钟标识，通常由网口 MAC 派生（`002.fffe.030405` 这种） |
| **coalescing（合并）** | 网卡为减少中断，把多个完成事件合并成一个。对时间戳是致命的 |
