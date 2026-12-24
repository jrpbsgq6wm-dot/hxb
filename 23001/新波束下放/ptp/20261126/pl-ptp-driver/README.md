# PL PTP 驱动：1009 版 FPGA 控制寄存器

此目录是根据 `ptp20261125` 材料重新整理的独立 PS 驱动包；之前的驱动目录未改。
依据：`PTP同步寄存器_实现ToD_PHC接口_1009.xlsx` 中的
`PTP控制寄存器的实现` 工作表，而非早期的 `PTP控制寄存器` 建议表。

## 接口对应

- RX FIFO `0x43c40000`、TX FIFO `0x43c50000`：记录格式、读取及 POP 保持原样。
- CTRL `0x43c60000`：`DEVICE_ID=0x50545031`、`VERSION=0x00010000`，驱动要求 `CAPABILITY[5:0]=111111`。缺少 ctrl 或不匹配均拒绝绑定，避免旧寄存器含义误触发。
- 快照：写 `TIME_SNAPSHOT +0x28`，等待 `CORR_STATUS +0x40` 的 bit3 清零，再读取 `PTP_SEC_L/H +0x44/+0x48`、`PTP_NSEC +0x4c`。`STATUS +0x0c` 的 bit0 必须表示当前时间有效。
- 粗调：将有符号纳秒差拆成秒和纳秒，各按 FPGA 规定的**符号位+绝对值**写入 `+0x2c/+0x30/+0x34`，然后写 `CORR_CTRL +0x3c` bit0。
- 微调：Linux `scaled_ppm` 换算为整数 `ns/s`（数值与 ppb 相同），按有符号 32 位写 `+0x38`，再写 `+0x3c` bit1。125 MHz 的基础 8 ns tick 由 PL 内部实现；PS 不再写旧版 Q8.24。新增调试 ioctl 可直接提交整数 `ns/s`，避免演示时反复换算 scaled_ppm。
- GPS/TOD：写 TAI-UTC 偏移和当前 PPS 对应的 UTC 秒，最后写 `TOD_CTRL +0x18` bit0 提交；全字写回偏移位以免被 WSTRB[1] 清零。驱动不会自动从系统时间推导当前 PPS 的 UTC 秒。
- 模式：`TIME_MODE_CTRL +0x10` bit0，0 为 PTP 从时钟源，1 为 GPS/TOD 主时钟源。GPS 模式拒绝 `adjtime/adjfine/settime64`。
- 新 RTL **没有中断**。`read()` 无记录时返回 `EAGAIN`；`poll()` 只检查当前状态，不会被 IRQ 唤醒。用户态示例按 1 ms 轮询。

## 这版驱动做什么

1. **识别和映射硬件**：读 RX/TX/CTRL 的设备 ID、版本和能力位。通过后注册 `/dev/pl-ptp`（FIFO 与调试 ioctl）及 `/dev/ptpX`（Linux PHC）。设备文件存在不等于 PL 时间已经有效。
2. **读时钟**：`gettime64` 请求快照并读取 PTP/TAI 秒、纳秒。`STATUS.time_valid=0` 时返回 `ENODATA`。
3. **改时钟**：`adjtime` 一次性快进/后退；`adjfine` 持续加快/减慢。`settime64` 仅在已有有效时间时，以“读当前值后粗调差值”模拟设时；GPS 模式不接受这些校正。
4. **读报文记录**：从 RX/TX FIFO 读 PTP 报文时间戳及标识，读取完整记录后才写 POP。这里仍是独立字符设备，并未把记录交给 `eth0` 的 `skb` 时间戳路径。

## 发包速率与微调

`FINE_RATE_NS_PER_SEC` 是“时钟每秒额外走多少纳秒”，不是“每发一包调多少纳秒”。`ptp4l` 传给 PHC 的 `scaled_ppm` 已经是频率单位，**内核 `adjfine` 不乘发包速率**。

仅当实验测量值本来就是**每包累计的漂移量**时，调试程序才可以做：

```text
每秒校正 ns/s = 每包累计漂移 ns/包 × 每秒包数 包/s
10 ns/包 × 8 包/s = 80 ns/s
```

例如 `--rate-from-packet 10 8` 将请求 `+80 ns/s`。如果 10 ns 指的是**当前时刻相对主钟的相位 offset**，而非每包新增的漂移，则不能乘 8 后作为永久频率校正；它属于相位误差，应由伺服算法决定用 `adjtime` 还是逐步调频。若 FPGA 实际是“每包触发一次微调”，而非表中写的 `ns/s`，必须先与 PL 工程师重新约定单位，不能在本驱动偷偷固定乘包速率。

## 重要限制

1. 新 RTL 没有绝对 PTP 时间装载寄存器。`settime64` 通过“快照当前 PTP/TAI 时间 → 计算差值 → 粗调”实现，只支持 `s64` 纳秒能表示的步进（约正负 292 年），且不是原子绝对设时。如果 PTP 模式下计数器从零开始运行、`time_valid=1`，可用粗调建立初始时间；如果 `time_valid=0`，`gettime64/settime64` 均不能成功，驱动也无法凭空把无效时钟初始化。须由 PL 明确上电初值和有效位的置位条件，必要时增加绝对装载接口。
2. `CORR_STATUS` 的 `offset_valid/fine_rate_valid` 是脉冲，不能用软件轮询保证一定捕获。`snapshot_pending` 和 `time_adjust_busy` 也可能在 AXI 可见前短暂为 0。当前驱动在提交后等待 2 us 再检查 busy/pending，只是基于当前时钟的工程性等待，**不是可靠的硬件完成握手**。建议 PL 增加保持到下次提交的完成位或递增序号；在此之前应使用寄存器读回和外部测量验证实际生效。
3. `/dev/ptpX` 说明 PHC 已注册，不代表 `eth0` 已支持网卡硬件时间戳。现有 `eth0` 是 `fmql-dwmac/stmmac`，要让 `ptp4l -H` 用 PL FIFO 的收发时间戳，还需将 FIFO 事件与 MAC 的 `skb` 收发路径关联并实现 `SIOCSHWTSTAMP`/`ethtool -T`。
4. PPS 状态是只读，不等于本驱动已实现 Linux PHC 的 PPS 输出或外部时间戳事件。

## 移植与验证

在实际参与编译的 DTS 中合入 `system-ptp-node.dtsi` 中的节点（或把节点复制到
`system.dts` 的 `amba@0` 内部）。新版 `compatible` 为 `fmsh,pl-ptp`。不要让旧版模块与新版
模块同时控制同一段 AXI-Lite 地址。原 DTS 若已有 RX/TX 节点，应修改
那个节点并增加 `ctrl` 资源，而非再创建第二个重叠节点。

在已配置好目标内核与 ARM 交叉工具链的虚拟机中执行，例如：

```sh
cd ~/FMQL45/202610_new_fir/FMQL-Linux-SDK-Prj-20220223/23001/ptp/ptp20261125/pl-ptp-driver
make KDIR=~/FMQL45/202610_new_fir/FMQL-Linux-SDK-Prj-20220223/linux-4.14.55-fmsh \
     ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf-
arm-linux-gnueabihf-gcc -I. -o pl-ptp-dump tools/pl-ptp-dump.c
```

交叉编译器前缀应以你的实际 SDK 工具链路径为准。加载**新**模块和 DTB 后，按下面顺序验证。以下写操作请先在可复位的实验环境做，不要在正在同步的业务设备上执行：

```sh
dmesg | grep -i pl-ptp
ls -l /dev/pl-ptp /dev/ptp*
./pl-ptp-dump --ctrl-status
./pl-ptp-dump --mode ptp
./pl-ptp-dump --ctrl-status
./pl-ptp-dump --get-time
sleep 1
./pl-ptp-dump --get-time
./pl-ptp-dump --adj-time 1000000
./pl-ptp-dump --get-time
./pl-ptp-dump --rate-ns-per-sec 1000
./pl-ptp-dump --ctrl-status
sleep 10
./pl-ptp-dump --rate-ns-per-sec 0
./pl-ptp-dump --rate-from-packet 10 8
./pl-ptp-dump --rate-ns-per-sec 0
```

期望 `version=0x00010000`、`capability` 低 6 位全为 1。PTP 模式下
`time_valid=1` 且两次 `--get-time` 递增，才可以验证粗调和 `settime64`。
`+1000000 ns` 粗调应使时钟比未调整时约快 1 ms；`--ctrl-status` 的
`fine_rate_readback` 应先等于写入值，但这只证明寄存器可读回。
频率 `+1000 ns/s` 测 10 秒约多走 10 us，需用稳定参考时钟、重复测量，不能靠两次用户态
命令的执行时间精确判断。负值应反向。最后把频率恢复为 0。
FIFO 测试可以单独运行 `./pl-ptp-dump`，需实际产生可捕获的 PTP 报文；
仅有 `STATUS`、没有事件不代表 PHC 故障。

若 `--get-time` 报 `ENODATA`，先看 `--ctrl-status` 的 `time_valid`：为 0
时应查 PL 初始化/模式/PPS，不要反复调用 `--set-time`；若为 1 则检查
快照完成和输出寄存器。若 `/dev/ptpX` 不出现，查新 DTB 是否生效、
CTRL ID/VERSION/CAPABILITY 和 `CONFIG_PTP_1588_CLOCK`。`/dev/pl-ptp`
和 `/dev/ptpX` 都正常后，再看 `ethtool -T eth0`；此时它仍可能只报告
软件时间戳，这是**网卡对接尚未完成**，不是本驱动 PHC 注册失败。

`--gps-tod UTC_SEC TAI_UTC_OFFSET` 仅在能确定该 UTC 秒对应哪一个 GPS PPS
时执行；随意提交系统当前秒会把 PL 时钟设置错。`--set-time SEC NSEC`
使用的是 PTP/TAI 秒，不是 UTC 秒。先在实验环境验证模式切换、正负相位与
频率校正，确认 `PPS_STATUS` 和外部 1PPS 波形符合预期，再接入同步业务。

## 本驱动通过后的工作

1. 与 PL 确认 PTP 模式上电时 `time_valid` 如何置位、快照/粗调完成如何可靠应答，以及 RX/TX FIFO 时间戳和 PHC 快照是否共用**同一只计数器**。
2. 在 `fmql-dwmac/stmmac` 对 `eth0` 实现硬件时间戳开关与 `ethtool -T` 能力报告；将 PL FIFO 的 `messageType`、`sequenceId`、`sourcePortIdentity` 与实际 TX/RX `skb` 正确配对，向 socket 返回硬件时间戳。处理乱序、丢包、FIFO 溢出和超时。
3. 只有 `ethtool -T eth0` 能报告硬件收发时间戳，且 PTP event 报文能得到正确的 TX/RX 时间戳后，才用 `ptp4l -H -i eth0` 做闭环测试，再测 offset、频率稳定度及长时间运行。
