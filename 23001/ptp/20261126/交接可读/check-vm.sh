#!/bin/bash
#
# check-vm.sh - 编译机自检
#
# 用法（在编译机上）：
#   bash /tmp/check-vm.sh
#
# 检查：构建环境、内核副本、.config 关键项、11 个改动文件、
#       关键代码标记、编译产物。
#
# 退出码：0 = 全部通过；1 = 有 FAIL

SDK=/home/fmsh/FMQL45/202610_new_fir/FMQL-Linux-SDK-Prj-20220223
K=$SDK/linux-4.14.55-fmsh-ptp01
SM=$K/drivers/net/ethernet/stmicro/stmmac

PASS=0
FAIL=0
INFO=0

ok()   { printf '  \033[32mPASS\033[0m  %s\n' "$1"; PASS=$((PASS+1)); }
bad()  { printf '  \033[31mFAIL\033[0m  %s\n' "$1"; FAIL=$((FAIL+1)); }
info() { printf '  ----  %s\n' "$1"; INFO=$((INFO+1)); }

echo "=============================================="
echo " 23001 PTP 编译机自检"
echo "=============================================="
echo

# ---------- 1. 环境 ----------
echo "[1] 构建环境"
cd "$SDK" 2>/dev/null || { bad "SDK 目录不存在: $SDK"; echo; echo "无法继续"; exit 1; }
# shellcheck disable=SC1091
. ./env.sh > /dev/null 2>&1

[ "$ARCH" = "arm" ] && ok "ARCH=arm" || bad "ARCH='$ARCH'（必须是 arm）"
if command -v "${CROSS_COMPILE}gcc" > /dev/null 2>&1; then
	ok "交叉编译器可用: $(basename "${CROSS_COMPILE}gcc")"
	info "$("${CROSS_COMPILE}gcc" --version | head -1)"
else
	bad "交叉编译器找不到: ${CROSS_COMPILE}gcc"
fi
echo

# ---------- 2. 内核副本 ----------
echo "[2] 内核副本"
[ -d "$SDK/linux-4.14.55-fmsh" ] && ok "基线内核存在（禁止修改）" \
				  || bad "基线内核不存在"
[ -d "$K" ] && ok "开发副本存在" || { bad "开发副本不存在: $K"; echo; exit 1; }
echo

# ---------- 3. .config ----------
echo "[3] .config"
HDR=$(sed -n '3p' "$K/.config" 2>/dev/null)
case "$HDR" in
*Linux/arm*) ok ".config 是 ARM 配置" ;;
*) bad ".config 架构异常: '$HDR'（可能被按 x86 重算过）" ;;
esac
for c in CONFIG_ARM=y CONFIG_PL_PTP=y CONFIG_STMMAC_ETH=y CONFIG_PTP_1588_CLOCK=y; do
	grep -qx "$c" "$K/.config" 2>/dev/null && ok "$c" || bad "缺少 $c"
done
echo

# ---------- 4. 改动文件 ----------
echo "[4] 改动的 11 个文件"
FILES="
drivers/ptp/pl_ptp.c
drivers/ptp/Kconfig
drivers/ptp/Makefile
include/linux/pl_ptp.h
include/uapi/linux/pl_ptp.h
include/linux/stmmac.h
drivers/net/ethernet/stmicro/stmmac/stmmac.h
drivers/net/ethernet/stmicro/stmmac/stmmac_main.c
drivers/net/ethernet/stmicro/stmmac/stmmac_ethtool.c
drivers/net/ethernet/stmicro/stmmac/dwmac-fmql.c
.config
"
for f in $FILES; do
	if [ -e "$K/$f" ]; then
		ok "$f ($(stat -c%s "$K/$f") 字节)"
	else
		bad "缺失: $f"
	fi
done
echo

# ---------- 5. 关键代码标记 ----------
echo "[5] 关键代码标记"
mark() { # $1=文件 $2=正则 $3=说明
	if grep -q "$2" "$1" 2>/dev/null; then ok "$3"; else bad "缺少: $3"; fi
}
mark "$SM/dwmac-fmql.c" "has_pl_ptp = true"            "dwmac-fmql: 置 has_pl_ptp"
mark "$SM/stmmac_main.c" "stmmac_pl_ptp_parse_skb"     "解析 skb 的 PTP 头"
mark "$SM/stmmac_main.c" "stmmac_pl_ptp_fetch"         "FIFO 匹配 + 软件缓存"
mark "$SM/stmmac_main.c" "tx_coal_frames = 0"          "TX 合并修复（时间戳及时上报）"
mark "$SM/stmmac_main.c" "stmmac_pl_ptp_is_ptp_port"   "只认 UDP 319/320"
mark "$SM/stmmac_main.c" "PL PTP build tag"            "构建标记（可确认板上版本）"
mark "$SM/stmmac_ethtool.c" "pl_ptp_kernel_get_phc_index" "get_ts_info 报 PL PHC"
mark "$K/drivers/ptp/pl_ptp.c" "pl_ptp_kernel_ready"   "导出 ready 接口"

if grep -q "EPROBE_DEFER" "$SM/stmmac_main.c"; then
	info "stmmac_main.c 里出现 EPROBE_DEFER（应只在注释里）"
	grep -n "EPROBE_DEFER" "$SM/stmmac_main.c" | sed 's/^/         /'
fi
echo

# ---------- 6. 产物 ----------
echo "[6] 编译产物"
if [ -f "$K/arch/arm/boot/zImage" ]; then
	ok "zImage 存在: $(stat -c%s "$K/arch/arm/boot/zImage") 字节"
	info "修改时间: $(stat -c '%y' "$K/arch/arm/boot/zImage" | cut -d. -f1)"
	info "vmlinux 时间: $(stat -c '%y' "$K/vmlinux" 2>/dev/null | cut -d. -f1)"
else
	bad "zImage 不存在（还没编译？）"
fi
if [ -f "$K/System.map" ]; then
	N=$(grep -c ' T pl_ptp_kernel' "$K/System.map")
	[ "$N" = "8" ] && ok "System.map 有 8 个 pl_ptp_kernel_* 符号" \
		       || bad "System.map 里 pl_ptp_kernel_* 符号数 = $N（期望 8）"
else
	bad "System.map 不存在"
fi
echo

# ---------- 7. 与存档一致性 ----------
echo "[7] 与存档文件夹的一致性（如果有）"
ARCHIVE=${ARCHIVE:-}
if [ -n "$ARCHIVE" ] && [ -d "$ARCHIVE" ]; then
	if diff -q "$ARCHIVE/kernel/drivers/net/ethernet/stmicro/stmmac/stmmac_main.c" \
	     "$SM/stmmac_main.c" > /dev/null 2>&1; then
		ok "stmmac_main.c 与存档一致"
	else
		info "stmmac_main.c 与存档不一致（存档可能较旧，属正常）"
	fi
else
	info "未指定 ARCHIVE 环境变量，跳过"
fi
echo

# ---------- 汇总 ----------
echo "=============================================="
echo " 通过 $PASS 项，失败 $FAIL 项，提示 $INFO 项"
if [ "$FAIL" -eq 0 ]; then
	echo " 结论：源码树健康，可以编译"
else
	echo " 结论：有 $FAIL 项不通过，见上面 FAIL"
fi
echo "=============================================="

[ "$FAIL" -eq 0 ] && exit 0 || exit 1
