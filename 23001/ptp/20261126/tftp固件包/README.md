# TFTP 固件包（板端加载用）

这一整个目录可以当 TFTP 根目录：**内核 + 设备树 + 5 个验证工具 + 网络脚本 + ptp4l 源码包**。
文件名全部扁平（u-boot 的 tftp 不认子目录），二进制已可执行。

传完建议 `md5sum -c md5sum.txt` 校验一次（tftp 走 UDP，传坏不报错）。

> 不含 ptp4l 二进制（自行编译部署），不含安装脚本（手动放置）。
> 完整源码、补丁、设计文档在上一级目录。

---

## 一、包内清单

| 文件 | 大小 | 用途 |
|---|---|---|
| `zImage` | 3,986,824 | 内核镜像，构建标记 `20261126-rc1`。**文件名不要改** |
| `system.dtb` | 19,679 | 设备树，含 `pl-ptp = <&pl_ptp>`。**文件名不要改** |
| `hwtstamp_test` | 5,660 | 开关网口硬件时间戳（`SIOCSHWTSTAMP`） |
| `ptp_send` | 5,672 | 验证 **TX** 硬件时间戳回填 |
| `ptp_l2_rx` | 5,676 | 验证 **RX** 硬件时间戳（纯二层，不需要 IP） |
| `ptp_rx_test` | 5,684 | 验证 **RX** 硬件时间戳（UDP 广播版） |
| `pl-ptp-dump` | 17,800 | 读 PL 的 CTRL / PHC / FIFO |
| `ptp-status` | 2,268 | **一条命令看 PTP 当前状态**（进程 / 端口 / offset / 统计） |
| `S40ptpnet` | 2,255 | 按 MAC 固定网口名与 IP |
| `S45ptp-master` | 2,298 | **主时钟**开机自启脚本，装到主板 |
| `S45ptp-slave` | 2,290 | **从时钟**开机自启脚本，装到从板 |
| `ptp4l.zip` | 307,312 | `linuxptp-4.4` 源码包，自行编译 |
| `md5sum.txt` | — | 上面的 MD5，`md5sum -c md5sum.txt` |
| `README.md` | 本文件 | — |

**合计 14 个文件，约 4.16 MB。**

---

## 二、五个验证工具的用法

### 2.1 `hwtstamp_test` —— 开关硬件时间戳

```text
hwtstamp_test <网口> [on|off]
```

不带第二个参数等同于 `on`。

| 参数 | 含义 |
|---|---|
| `<网口>` | `eth0`（PL 口）或 `eth1`（PS 口） |
| `on`（默认） | `tx_type = HWTSTAMP_TX_ON`、`rx_filter = HWTSTAMP_FILTER_ALL` |
| `off` | `tx_type = OFF`、`rx_filter = NONE` |

它调 `SIOCSHWTSTAMP`，并把**内核实际接受的值**打印出来。

```sh
./hwtstamp_test eth0
# 请求 eth0: tx_type=ON rx_filter=ALL
# [ xxx] fmql-dwmac e0047000.ethernet eth0: PL PTP hwtstamp: tx_en=1 rx_en=1
# 内核接受 eth0: tx_type=1(on) rx_filter=1(all)

./hwtstamp_test eth1
# 请求 eth1: tx_type=ON rx_filter=ALL
# [ xxx] fmql-dwmac e0049000.ethernet eth1: No support for HW time stamping
# SIOCSHWTSTAMP(eth1) 失败: Operation not supported (errno=95)
```

`eth1` 报错是**正常的**——PS 口没有硬件时间戳能力。这条正好用来验证"分流只作用于 eth0"。

> 为什么需要它：`ethtool -T` 只读能力位，**不走 ioctl 路径**。
> ptp4l 启动第一件事就是调这个 ioctl，失败就直接退出。

---

### 2.2 `ptp_send` —— 验证 TX 时间戳回填

```text
ptp_send <目的IP> [seq] [domain]
```

从路由选中的网口发一个 **UDP/IPv4 PTP Sync**（目的端口 319），
请求 TX 硬件时间戳，然后从错误队列读回来。

| 参数 | 默认 | 说明 |
|---|---|---|
| `<目的IP>` | 必填 | 同网段可达的地址（需能 ARP 到） |
| `seq` | `256` | 起始序号。**256 对应 PL 模拟 FIFO 里的 TX Sync 记录** |
| `domain` | `0` | PTP 域号 |

```sh
# 正例：命中 FIFO 里的模拟记录
./ptp_send 192.168.1.55
# 发送 PTP Sync -> 192.168.1.55:319 type=0x00 domain=0 seq=256
# 已发送 34 字节，等待 TX 时间戳（软件 + 硬件两条）...
# cmsg#1  software=142.484747716  hardware_raw=0.000000000
# cmsg#2  software=0.000000000     hardware_raw=1.000000000
# >>> 硬件时间戳 = 1.000000000 <<<

# 反例：没有对应记录，应报 miss
./ptp_send 192.168.1.55 999
# dmesg: PL PTP TX ts miss: type=0x00 domain=0 seq=999 (hit 1 miss 1)
```

**三个前提**（缺一不可）：

1. 先跑 `./hwtstamp_test eth0` 打开 TX 时间戳
2. **刚重启过**——PL 的模拟记录（`seq=256/257/258/259`）只在开机后生成一次
3. **不要先跑 `./pl-ptp-dump`**，它会消费掉那些记录

> TX 会产生**两条**错误队列消息：先软件（`ts[2]=0`），后硬件（`ts[2]` 有值）。
> 工具会一直读到 `ts[2]` 非零为止——只读第一条会误以为失败。

---

### 2.3 `ptp_l2_rx` —— 验证 RX 时间戳（**推荐**）

```text
ptp_l2_rx [收包网口] [发包网口] [seq] [domain]
```

用 `AF_PACKET` 在发包网口注入一个 `0x88F7` 二层 PTP 帧，在收包网口收回，
读 RX 硬件时间戳。**不需要任何 IP 配置、不需要同网段、不走 ARP。**

| 参数 | 默认 |
|---|---|
| 收包网口 | `eth0` |
| 发包网口 | `eth1` |
| `seq` | `100` |
| `domain` | `0` |

```sh
# 网线把 eth0 和 eth1 直连
./hwtstamp_test eth0
dmesg -c > /dev/null
./ptp_l2_rx eth0 eth1

# eth1 --> eth0  注入 PTP Sync (0x88F7) type=0x00 domain=0 seq=100
# 已注入 48 字节，等待 eth0 侧收到（最多 3 秒）...
# 收到 60 字节
# RX software     = 64.991018815
# RX hardware_raw = 69.913727032
# >>> RX 硬件时间戳 = 69.913727032 <<<
```

（48 字节帧收到 60 字节是**以太网最小帧填充**，正常。）

**前提**：

1. 两个网口用网线**直连**（或有交换机同时在两端）
2. `cat /sys/class/net/eth0/carrier` 和 `eth1/carrier` 都为 `1`
3. 先跑 `./hwtstamp_test eth0`

**结果判读**：

| 现象 | 含义 |
|---|---|
| 打印 `>>> RX 硬件时间戳 = ... <<<` | ✅ RX 全链路通 |
| 没收到包 | 链路问题：网线 / carrier / 网口名 |
| 收到包但 `hardware_raw = 0`，dmesg 有 `RX ts miss` | ⚠️ RX 匹配失败，要查记录字段或写入时机 |

---

### 2.4 `ptp_rx_test` —— 验证 RX 时间戳（UDP 广播版）

```text
ptp_rx_test [发送网口] [广播地址] [seq] [domain]
```

和 `ptp_l2_rx` 目的相同，但走 **UDP 广播**而不是二层注入。

| 参数 | 默认 |
|---|---|
| 发送网口 | `eth1` |
| 广播地址 | `192.168.0.255` |
| `seq` | `100` |
| `domain` | `0` |

**限制**：两个网口必须在**同一网段**。跨网段的广播会被 IP 栈丢掉——
虽然驱动层的匹配照样会跑，但 socket 收不到包，就看不到时间戳。

所以优先用 `ptp_l2_rx`，这个只在你想验证 UDP 路径时用。

---

### 2.5 `pl-ptp-dump` —— 读 PL 寄存器和 FIFO

```text
pl-ptp-dump                    # 持续读 RX/TX FIFO，打印报文记录
pl-ptp-dump --ctrl-status      # 读 CTRL：版本 / capability / time_valid / 模式
pl-ptp-dump --get-time         # 读 PL PHC 当前快照（PTP/TAI 时间）
pl-ptp-dump --adj-time <ns>    # 粗调
pl-ptp-dump --rate-ns-per-sec <n>   # 微调（有符号 ns/s）
pl-ptp-dump --help             # 全部选项
```

```sh
./pl-ptp-dump --ctrl-status
# version=0x00010000 capability=0x0000003f status=0x00000001 ...
# time_valid=1 gps_valid=0 pps_locked=0 ... fine_rate_readback=0 ns/s

./pl-ptp-dump --get-time
# ptp_tai=344.133261424        ← 连跑几次应递增

./pl-ptp-dump
# status: rx=0x00000001 tx=0x00000001
# RX Sync        domain=0 seq=512 ts=2.000000000 correction=0 spi=1112...
# TX Sync        domain=0 seq=256 ts=1.000000000 correction=0 spi=0102...
```

> ⚠️ **不带参数会消费 FIFO 记录**（每读一条就 POP 一条）。
> 做 TX/RX 匹配测试前**不要先跑它**，否则 `seq=256` 那条模拟记录就没了。

---

### 2.6 该用哪个

| 目的 | 工具 |
|---|---|
| 确认时间戳能不能开 | `hwtstamp_test` |
| 验证 TX 回填（有 FIFO 模拟记录） | `ptp_send` |
| 验证 RX 匹配 | `ptp_l2_rx`（首选） |
| 验证 UDP 路径的 RX | `ptp_rx_test` |
| 看 PL 状态 / 读 PHC / 看 FIFO 内容 | `pl-ptp-dump` |

---

## 三、上板后的验证顺序

```sh
# 1. 内核版本（zImage 烧完重启后）
dmesg | grep -E "build tag|using PL PTP backend"
#   期望:
#     PL PTP build tag 20261126-rc1 (built-in, no debug prints)
#     fmql-dwmac e0047000.ethernet eth0: using PL PTP backend, PHC index 0

# 2. 能力（两个口对比）
ethtool -T eth0        # hardware-transmit / hardware-receive / hardware-raw-clock, PHC 0
ethtool -T eth1        # 只有 software 三项

# 3. 时间戳配置入口
./hwtstamp_test eth0   # 期望 tx_type=1(on) rx_filter=1(all)

# 4. PL 寄存器 / PHC
./pl-ptp-dump --ctrl-status
./pl-ptp-dump --get-time

# 5. TX / RX 匹配（细节见第二节）
./ptp_send <同网段IP>
./ptp_l2_rx eth0 eth1

# 6. PTP（自行部署 ptp4l 后）
ptp4l -i eth0 -m -H -2
#   约 6 秒后变 MASTER，之后不应出现 timed out / FAULTY
```

---

## 四、双板主从（自行部署 ptp4l 后）

两块板都用**同样的 zImage 和 dtb**。

```text
① PL 口 ↔ PL 口 直连（eth0 ↔ eth0）
② 主板 eth0 = 192.168.1.4，从板 eth0 = 192.168.1.5   ← 必须不同
③ 主板: ptp4l -i eth0 -m -H -2 -f master.cfg
④ 从板: ptp4l -i eth0 -m -H -2 -f slave.cfg
```

配置文件内容（放在 `/ptp/ptp4l/`）：

**master.cfg**
```ini
[global]
clockIdentity           000102.fffe.030405
priority1               0
step_threshold          0.01
tx_timestamp_timeout    100
```

**slave.cfg**
```ini
[global]
clockIdentity           000102.fffe.030407
slaveOnly               1
step_threshold          0.01
tx_timestamp_timeout    100
```

> ⚠️ **两块板 `eth0` 的 MAC 必须不同**（主板 `...05`、从板 `...07`），否则 clockIdentity
> 相同，从板会把主板的报文当成自己发的丢掉。
>
> `clockIdentity` 由 MAC 按 EUI-64 推出：`00:01:02` + `ff:fe` + `03:04:07` → `000102.fffe.030407`。
> 配置里显式固定，避免改名后推导错。
>
> `step_threshold 0.01` 必需：刚开机时两块 PL 的 PHC 各从 FPGA 配置时刻起算，差几秒，
> 靠 `max-adjust-ppb=50000`（±50 ppm）慢慢追要几小时，必须让它直接跳。
>
> ⚠️ **`ip link set eth0 allmulticast on` 必须执行**，否则 GMAC 会把 PTP 组播
> （`01:1B:19:00:00:00`）过滤掉，从板一帧都收不到。

**从板成功标志**

```text
port 1 (eth0): LISTENING to UNCALIBRATED on RS_SLAVE
port 1 (eth0): UNCALIBRATED to SLAVE on MASTER_CLOCK_SELECTED
master offset   -1234567 s2 freq  +12345 path delay  5678
master offset       -234 s2 freq     -56 path delay  5678
```

看**趋势**：offset 从百万级降到几十~几百纳秒，`freq` 收敛，`path delay` 稳定。
开头数值巨大是正常的——两块 PL 的 PHC 各自从 FPGA 配置时刻开始计数。

**实测结果（2026-11-30，RTL 去掉分段增益后）**

```text
master offset  7 s2 freq +3407 path delay 536
master offset  0 s2 freq +3401 path delay 538
master offset -7 s2 freq +3395 path delay 536
```

offset 在 **±8 ns** 内抖动，`freq` 稳定在 **3.4 ppm**，`path delay` **534~538 ns**。

---

## 五、开机自启动

### 5.1 安装

主板装 `S45ptp-master`，从板装 `S45ptp-slave`，**都改名成 `S45ptp`**：

```sh
# 主板
cp S45ptp-master /etc/init.d/S45ptp
chmod +x /etc/init.d/S45ptp

# 从板
cp S45ptp-slave /etc/init.d/S45ptp
chmod +x /etc/init.d/S45ptp
```

`S45` 的编号表示在 `S40ptpnet`（配网口）之后执行，**这个顺序必须保证**。

### 5.2 脚本做了什么

| 步骤 | 说明 |
|---|---|
| 1 | 按 MAC 找到 PL 网口（**不依赖 `eth0` 这个名字**，改名了也能找到） |
| 2 | 检查 `ptp4l` 和配置文件存在 |
| 3 | 杀掉可能残留的 `ptp4l` 进程 |
| 4 | `ip link set <dev> up` |
| 5 | **`ip link set <dev> allmulticast on`**（关键，漏了收不到 PTP 报文） |
| 6 | 后台启动 `ptp4l`，输出追加到 `/tmp/ptp.log` |
| 7 | 3 秒后检查进程是否还活着，失败则写日志 |

日志超过 8 MB 时，下次启动会自动轮转为 `/tmp/ptp.log.1`。

### 5.3 常用命令

```sh
/etc/init.d/S45ptp start
/etc/init.d/S45ptp stop
/etc/init.d/S45ptp restart
/etc/init.d/S45ptp status
```

`status` 会打印进程和最近 5 条同步数据。

### 5.4 冷启动验证

两块板都重启后，**什么都不要敲**，等 2 分钟再看：

```sh
/etc/init.d/S45ptp status
```

期望：

```text
ptp4l 运行中：
  1234 /ptp/ptp4l/./ptp4l -i eth0 -m -H -2 -f slave.cfg
--- 最近 5 条同步数据 ---
ptp4l[120.1]: master offset  8 s2 freq +3404 path delay 536
...
```

能自己进 `s2`、offset 在几十纳秒内，就算自启动成功。

### 5.5 日志与 eMMC 寿命

`/tmp` 在本板是 **eMMC**，不是内存盘。`ptp4l` 每秒一行，约 **8.6 MB/天**。

| 阶段 | 建议 |
|---|---|
| 验证期 | 就写 `/tmp/ptp.log`，方便查问题 |
| 长期运行 | 改用 syslog（内存环形缓冲，零写入）：

```sh
./ptp4l -i eth0 -H -2 -s -f slave.cfg
```

之后用 `logread \| grep "master offset"` 查看，只保留最近十几分钟。
