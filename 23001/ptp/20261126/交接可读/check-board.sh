#!/bin/sh
#
# check-board.sh - 23001 PTP 单板自检（不加载 S40ptpnet 的场合）
#
# 用法（在板子上）：
#   sh /test/check-board.sh
#   chmod +x /test/check-board.sh 后可直接 ./check-board.sh
#
# 和上一版的区别：
#   - 不依赖 S40ptpnet：不改名、不配 IP、不需要 eth0/eth1 这种名字
#   - 认口方式改成【按 device 路径】：/sys/class/net/*/device -> e0047000 / e0049000
#     比按 MAC 更可靠（网口改名、MAC 被改、probe 顺序变化都不影响）
#   - 按 MAC 认口只作为兜底
#
# 本脚本是【只读】的，可以随时反复跑：
#   - 不跑 `pl-ptp-dump` 裸模式（它会逐条 POP 掉 FIFO 记录）
#   - 不调用 hwtstamp_test（它会开关网口时间戳）
#   - 不改名、不配 IP、不停/起网口
# 只有一个例外提示：如果 carrier=0，脚本会告诉你去 `ip link set up`，但不会替你执行。
#
# 检查项：
#   [1] 按 device 路径认出 PL 口 / PS 口     <- 没有 S40ptpnet 时这是第一步
#   [2] 设备树是否含 pl-ptp 属性
#   [3] 内核构建标记 / PL 后端是否挂上
#   [4] PL 寄存器是否读得到（DEVICE_ID、PHC 是否在走）
#   [5] PTP 设备节点与 PHC 名称
#   [6] 两个网口的时间戳能力（PL 口有、PS 口必须没有）
#   [7] 链路 carrier
#   [8] dmesg 异常
#   [9] 工具是否齐全
#
# 退出码：0 = 全部通过；1 = 有 FAIL

# 兜底用的 MAC（只在 device 路径认不出来时才用）
PL_MAC=00:01:02:03:04:05
PS_MAC=00:01:02:03:04:06

# PL 口在 PL 侧的物理地址 / PS 口在 PS 侧的物理地址
PL_PHYS=e0047000
PS_PHYS=e0049000

PASS=0
FAIL=0
INFO=0

ok()   { printf '  \033[32mPASS\033[0m  %s\n' "$1"; PASS=$((PASS+1)); }
bad()  { printf '  \033[31mFAIL\033[0m  %s\n' "$1"; FAIL=$((FAIL+1)); }
info() { printf '  ----  %s\n' "$1"; INFO=$((INFO+1)); }

find_tool() {
	for p in "/test/$1" "./$1" "/usr/bin/$1" "/usr/sbin/$1"; do
		if [ -x "$p" ]; then
			echo "$p"
			return 0
		fi
	done
	if command -v "$1" > /dev/null 2>&1; then
		command -v "$1"
		return 0
	fi
	return 1
}

echo "=============================================="
echo " 23001 PTP 单板自检（无 S40ptpnet）"
echo "=============================================="
echo " $(uname -srm 2>/dev/null)"
echo

# ---------- 1. 认口 ----------
echo "[1] 网口识别（按 device 路径，不看名字也不看 MAC）"
PL=""
PS=""
PL_BY=""
PS_BY=""

for d in /sys/class/net/*; do
	n=${d##*/}
	[ "$n" = "lo" ] && continue
	dp=$(readlink -f "$d/device" 2>/dev/null)
	case "$dp" in
	*"$PL_PHYS"*) PL=$n; PL_BY="device $PL_PHYS" ;;
	*"$PS_PHYS"*) PS=$n; PS_BY="device $PS_PHYS" ;;
	esac
done

# device 路径认不出来时，用 MAC 兜底
if [ -z "$PL" ] || [ -z "$PS" ]; then
	for d in /sys/class/net/*; do
		n=${d##*/}
		[ "$n" = "lo" ] && continue
		mac=$(cat "$d/address" 2>/dev/null)
		case "$mac" in
		"$PL_MAC")
			if [ -z "$PL" ]; then PL=$n; PL_BY="MAC 兜底"; fi ;;
		"$PS_MAC")
			if [ -z "$PS" ]; then PS=$n; PS_BY="MAC 兜底"; fi ;;
		esac
	done
fi

if [ -n "$PL" ]; then
	ok "PL 口 = $PL（$PL_BY，MAC $(cat /sys/class/net/$PL/address 2>/dev/null)）"
else
	bad "认不出 PL 口（$PL_PHYS）"
	info "看一下实际有什么：$(ls /sys/class/net | tr '\n' ' ')"
	info '逐个查：for n in /sys/class/net/*; do echo "$n $(readlink -f $n/device)"; done'
fi
if [ -n "$PS" ]; then
	ok "PS 口 = $PS（$PS_BY，MAC $(cat /sys/class/net/$PS/address 2>/dev/null)）"
else
	bad "认不出 PS 口（$PS_PHYS）"
fi

if [ -n "$PL" ] && [ -n "$PS" ]; then
	if [ "$PL" = "eth0" ] && [ "$PS" = "eth1" ]; then
		info "本次上电名字恰好是 eth0/eth1；正常，但不要把它写进任何配置"
	else
		info "本次上电名字是 PL=$PL / PS=$PS（与 eth0/eth1 惯例不同，正常）"
	fi
	echo
	echo "  >>> 后面的命令请用这两个变量，不要写死 eth0："
	echo "      PL=$PL"
	echo "      PS=$PS"
fi
echo

# ---------- 2. 设备树 ----------
echo "[2] 设备树 pl-ptp 属性"
DTROOT=/proc/device-tree
[ -d "$DTROOT" ] || DTROOT=/sys/firmware/devicetree/base
if [ ! -d "$DTROOT" ]; then
	bad "没有 device-tree 视图（/proc/device-tree 和 /sys/firmware/devicetree/base 都不存在）"
else
	PL_PTP_PROP=$(find "$DTROOT" -name pl-ptp 2>/dev/null | head -1)
	if [ -n "$PL_PTP_PROP" ]; then
		ok "dtb 带 pl-ptp 属性: ${PL_PTP_PROP#$DTROOT}"
	else
		bad "dtb 没有 pl-ptp 属性（烧的是不带 PL PTP 的旧 dtb）"
		info "实际有这些 ethernet 节点：$(ls -d "$DTROOT"/*/ethernet@* 2>/dev/null | sed "s|$DTROOT||" | tr '\n' ' ')"
	fi
	PTPNODE=$(find "$DTROOT" -name 'ptp-gmii-monitor@*' 2>/dev/null | head -1)
	if [ -n "$PTPNODE" ]; then
		ok "PL PTP 控制器节点存在: ${PTPNODE#$DTROOT}"
	else
		bad "找不到 ptp-gmii-monitor@* 节点（compatible = fmsh,pl-ptp 那个）"
	fi
fi
echo

# ---------- 3. 内核构建标记 ----------
echo "[3] 内核构建标记 / PL 后端"
TAG=$(dmesg | grep -o "PL PTP build tag [^ ]*" | head -1)
if [ -n "$TAG" ]; then
	ok "找到构建标记: $TAG"
else
	bad "dmesg 里没有 'PL PTP build tag'，烧的可能不是本项目的内核"
fi

if dmesg | grep -q "using PL PTP backend"; then
	ok "PL 口已挂上 PL 后端: $(dmesg | grep -o 'using PL PTP backend, PHC index [0-9]*' | head -1)"
	info "  -> $(dmesg | grep -o "$PL_PHYS[^:]*: using PL PTP backend" | head -1)"
else
	bad "没有 'using PL PTP backend'，PL 口没走 PL 后端"
fi
echo

# ---------- 4. PL 寄存器 ----------
echo "[4] PL 寄存器 / PHC"
DUMP=$(find_tool pl-ptp-dump)
if [ -z "$DUMP" ]; then
	info "pl-ptp-dump 未找到，跳过本组（放到 /test/ 下）"
else
	CTRL=$("$DUMP" --ctrl-status 2>&1)
	if [ $? -eq 0 ] && [ -n "$CTRL" ]; then
		ok "PL CTRL 块可读（/dev/pl-ptp ioctl 正常）"
		VER=$(echo "$CTRL" | sed -n 's/.*version=\(0x[0-9a-fA-F]*\).*/\1/p' | head -1)
		CAP=$(echo "$CTRL" | sed -n 's/.*capability=\(0x[0-9a-fA-F]*\).*/\1/p' | head -1)
		TV=$(echo "$CTRL" | sed -n 's/.*time_valid=\([0-9]\).*/\1/p' | head -1)
		info "version=$VER capability=$CAP （参考值 0x00010000 / 0x0000003f）"
		if [ "$VER" = "0x00010000" ]; then
			ok "PL 版本号与设计文档一致"
		else
			info "PL 版本号与参考值不同，若 PL 工程师更新过 bitstream 属正常"
		fi
		if [ "$TV" = "1" ]; then
			ok "PHC time_valid=1"
		else
			bad "PHC time_valid 不是 1（FPGA 的时间初始化路径没跑起来）"
		fi
	else
		bad "pl-ptp-dump --ctrl-status 失败: $(echo "$CTRL" | head -2 | tr '\n' ' ')"
	fi

	T1=$("$DUMP" --get-time 2>/dev/null | sed -n 's/.*ptp_tai=\([0-9][0-9.]*\).*/\1/p' | head -1)
	T2=$("$DUMP" --get-time 2>/dev/null | sed -n 's/.*ptp_tai=\([0-9][0-9.]*\).*/\1/p' | head -1)
	if [ -n "$T1" ] && [ -n "$T2" ]; then
		N1=$(echo "$T1" | tr -d '.')
		N2=$(echo "$T2" | tr -d '.')
		if [ "$N2" -gt "$N1" ]; then
			ok "PHC 在走: $T1 -> $T2"
		else
			bad "PHC 不递增: $T1 -> $T2（计数器可能停住）"
		fi
	else
		info "读不到 ptp_tai（可能 time_valid=0）"
	fi
fi
echo

# ---------- 5. 设备节点 ----------
echo "[5] PTP 设备节点"
[ -c /dev/pl-ptp ] && ok "/dev/pl-ptp 存在" || bad "/dev/pl-ptp 不存在（pl_ptp probe 失败）"
[ -c /dev/ptp0 ]   && ok "/dev/ptp0 存在"   || bad "/dev/ptp0 不存在（PHC 没注册）"

CLOCK=$(cat /sys/class/ptp/ptp0/clock_name 2>/dev/null)
[ "$CLOCK" = "pl-ptp" ] && ok "PHC 名称 = pl-ptp" || bad "PHC 名称异常: '$CLOCK'"
echo

# ---------- 6. 网口能力 ----------
echo "[6] 时间戳能力"
if ! command -v ethtool > /dev/null 2>&1; then
	bad "板上没有 ethtool"
elif [ -z "$PL" ]; then
	bad "PL 口没认出来，无法判断能力位"
else
	if ethtool -T "$PL" 2>/dev/null | grep -q "hardware-transmit"; then
		ok "$PL（PL 口）支持硬件时间戳"
	else
		bad "$PL（PL 口）没有 hardware-transmit（PL 后端没挂上）"
	fi
	PHC=$(ethtool -T "$PL" 2>/dev/null | sed -n 's/^PTP Hardware Clock: //p')
	[ "$PHC" = "0" ] && ok "ethtool 报的 PHC index = 0" \
			  || bad "ethtool 报的 PHC index = '$PHC'（期望 0）"
	if [ -n "$PS" ]; then
		if ethtool -T "$PS" 2>/dev/null | grep -q "hardware-transmit"; then
			bad "$PS（PS 口）也有硬件时间戳（不该有，说明分流泄漏）"
		else
			ok "$PS（PS 口）无硬件时间戳（符合预期）"
		fi
	fi
fi
echo

# ---------- 7. 链路 ----------
echo "[7] 链路 carrier（不加载 S40ptpnet 时，接口默认可能是 down）"
for n in "$PL" "$PS"; do
	[ -n "$n" ] || continue
	car=$(cat "/sys/class/net/$n/carrier" 2>/dev/null)
	oper=$(cat "/sys/class/net/$n/operstate" 2>/dev/null)
	if [ "$car" = "1" ]; then
		ok "$n carrier=1 operstate=$oper"
	else
		info "$n carrier=$car operstate=$oper"
		info "  -> 要做 TX/RX 测试就先：ip link set $n up（并且网线要插好）"
	fi
done
info "这一组不是故障判据：只要不做 TX/RX 测试，链路 down 不影响 [2]-[6] 和 [8]-[9] 的结论"
echo

# ---------- 8. dmesg 异常 ----------
echo "[8] dmesg 异常检查"
if dmesg | grep -q "DEVICE_ID mismatch"; then
	bad "PL DEVICE_ID 不匹配（PL bitstream 没加载，或地址/位宽不对）"
	dmesg | grep "DEVICE_ID mismatch" | tail -3 | sed 's/^/         /'
else
	ok "三个 PL 块的 DEVICE_ID 都对得上"
fi

if dmesg | grep -q "PL PTP backend not probed"; then
	bad "pl_ptp 后端未就绪（看上面 DEVICE_ID / probe 错误）"
else
	ok "pl_ptp 后端就绪"
fi

if dmesg | grep -q "PTP init failed"; then
	bad "stmmac 报 PTP init failed（时间戳能力没起来）"
else
	ok "stmmac 没报 PTP init failed"
fi

MISS=$(dmesg | grep -c "PL PTP .*ts miss")
if [ "$MISS" -eq 0 ]; then
	ok "没有 ts miss"
else
	info "有 $MISS 条 ts miss（不一定是故障：FIFO 里没有对应记录时也会报）"
	dmesg | grep "PL PTP .*ts miss" | tail -3 | sed 's/^/         /'
fi
echo

# ---------- 9. 工具 ----------
echo "[9] 工具检查"
for t in hwtstamp_test ptp_send ptp_l2_rx ptp_rx_test pl-ptp-dump; do
	if P=$(find_tool "$t"); then
		ok "$t 可用（$P）"
	else
		info "$t 未找到（放到 /test/ 下）"
	fi
done
if [ -x /test/ptp4l/ptp4l ] || command -v ptp4l > /dev/null 2>&1; then
	ok "ptp4l 可用"
else
	info "ptp4l 未找到（自行编译部署）"
fi
echo

# ---------- 汇总 ----------
echo "=============================================="
echo " 通过 $PASS 项，失败 $FAIL 项，提示 $INFO 项"
if [ "$FAIL" -eq 0 ]; then
	echo " 结论：板端状态正常"
else
	echo " 结论：有 $FAIL 项不通过，见上面 FAIL"
fi
echo "=============================================="
echo

# 供下面手工步骤使用；认不出来时给占位符
PLL=${PL:-PL口}
PSS=${PS:-PS口}

cat <<EOF
==============================================
 本脚本覆盖不到、必须手工做的 5 步（顺序不能乱）
==============================================
 已按本次上电认出的名字填好：PL=$PLL  PS=$PSS
 如果这两个名字是猜的（上面 [1] 报了 FAIL），先把 [1] 修好再往下做。

 (0) 把两个口拉起来（不加载 S40ptpnet 就得自己来）
       ip link set $PLL up
       ip link set $PSS up
       然后用一根网线把 $PLL 和 $PSS 直连，确认两端 carrier：
       cat /sys/class/net/$PLL/carrier /sys/class/net/$PSS/carrier    # 都应是 1

 (1) 打开硬件时间戳
       ./hwtstamp_test $PLL            # 期望 tx_en=1 rx_en=1
       ./hwtstamp_test $PSS            # 期望 Operation not supported（正常）

 (2) 验证 TX 回填 —— 需要临时借一个 IP（这一步是唯一需要 IP 的）
       ip addr add 192.168.1.4/24 dev $PLL
       ip neigh add 192.168.1.55 lladdr 00:11:22:33:44:55 nud permanent dev $PLL
       ./ptp_send 192.168.1.55
       ip addr del 192.168.1.4/24 dev $PLL
       # 期望 cmsg#2 的 hardware_raw 非 0
       # 看到 1.000000000 说明 PL 是"模拟记录"模式，值本身是注入的假值，
       # 但 cmsg#2 非零即证明回填链路通了。
       # 必须趁刚开机做，且此刻之前没跑过裸 pl-ptp-dump。

 (3) 验证 RX 回填 —— 纯二层，不需要 IP
       dmesg -c > /dev/null
       ./ptp_l2_rx $PLL $PSS
       # 期望 >>> RX 硬件时间戳 = ... <<<
       dmesg | grep "ts miss"          # 应为空

 (4) ptp4l 冒烟 —— 放最后，它要抢 SIOCSHWTSTAMP
       ptp4l -i $PLL -m -H -2
       # 约 6 秒后变 MASTER；不得出现 timed out while polling for tx timestamp

 关键顺序陷阱：
   pl-ptp-dump 不带参数会逐条 POP 掉 FIFO 记录。做 (2) 之前先跑它，
   seq=256 那条开机记录就没了，之后必然误报 TX ts miss——不是故障。

 没有 S40ptpnet 的两个后果，记住：
   ① 网口名不保证是 eth0/eth1。每次上电都用 [1] 重新认，别把名字写进任何配置。
   ② 板上没有 IP。除 (2) 那一步临时借 IP 之外，其余验证都不需要网络配置；
      但你自己怎么把这些工具传上板，要另想办法（串口 / u-boot tftp / 另配网络）。

 单板验证的上限：
   收发两端是同一块板的同一个 PHC，共模误差在差值里全部抵消。
   所以单板只能证明"通路打通"，看不到钟差、频差，也测不出精度。
   精度指标必须双板主从（PL 口 <-> PL 口）看 master offset 才能验。
EOF

[ "$FAIL" -eq 0 ] && exit 0 || exit 1
