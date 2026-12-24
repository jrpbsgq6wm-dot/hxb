# _ours：本次改动相关的东西

| 内容 | 说明 |
|---|---|
| `patches/` | 5 个补丁，共 +463 / -4。**看「改了什么」就从这里开始** |
| `system.dts` | 设备树源文件，含 `pl-ptp` 节点与 `pl-ptp = <&pl_ptp>` 属性 |
| `config.ptp01` | 内核配置，关键项 `CONFIG_PL_PTP=y` |

## 注意

工作区里的 `drivers/` 和 `include/` 是从 `linux-4.14.55-fmsh-ptp01`
（已修改的树）复制的，**本身就是改完的版本**。

所以「新增的文件」直接在工作区里看，不用来这里找：

- `drivers/ptp/pl_ptp.c`          驱动主体
- `drivers/ptp/Kconfig` / `Makefile`
- `include/linux/pl_ptp.h`
- `include/uapi/linux/pl_ptp.h`

这里只放「补丁 + 配置 + 设备树」，避免同一份代码出现两处定义、
导致 Ctrl+点击时跳错地方。

## 读改动建议顺序

1. `include/uapi/linux/pl_ptp.h`  用户态 ABI
2. `include/linux/pl_ptp.h`       内核内部接口
3. `drivers/ptp/pl_ptp.c`         驱动主体
4. `patches/...stmmac.h.patch`    数据结构
5. `patches/...stmmac_main.c.patch` 适配主体
6. `patches/...stmmac_ethtool.c.patch`
7. `patches/...dwmac-fmql.c.patch`

## baseline/：改动前的原版

这 5 个 `.orig` 文件是从**基线树** `linux-4.14.55-fmsh` 复制来的原始版本。
后缀故意写成 `.orig` 而不是 `.c`，这样 VS Code 不会把它当源码索引，
避免同名函数出现在两处、Ctrl+点击跳错。

**怎么对比改动**：

1. 在资源管理器里右键 `_ours/baseline/stmmac_main.c.orig` → **选择以进行比较**
2. 再右键 `drivers/net/ethernet/stmicro/stmmac/stmmac_main.c` → **与已选项目进行比较**

并排 diff 就出来了，比读 patch 直观。

对应关系：

| 原版 | 改动后 |
|---|---|
| `stmmac_main.c.orig` | `drivers/net/ethernet/stmicro/stmmac/stmmac_main.c` |
| `stmmac.h.orig` | `drivers/net/ethernet/stmicro/stmmac/stmmac.h` |
| `stmmac_ethtool.c.orig` | `drivers/net/ethernet/stmicro/stmmac/stmmac_ethtool.c` |
| `dwmac-fmql.c.orig` | `drivers/net/ethernet/stmicro/stmmac/dwmac-fmql.c` |
| `include_linux_stmmac.h.orig` | `include/linux/stmmac.h` |
