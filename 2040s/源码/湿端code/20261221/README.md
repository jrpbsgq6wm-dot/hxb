# 20261221 修改记录

## 2026-12-21

- 修改文件：`src/fpga_to_upper.c`
- 修改 `copy_sensor_data()`：按传入的四路传感器缓冲区顺序，逐路扫描 0~99 条记录（每条 256 字节），只拷贝当前帧记录，不再先统计条数后从基地址整段拷贝。
  - 匹配条件：`record[0] == 0xDDDDDDDD` 且 `record[1] == FrameNumber - 1`；
  - 每路条数字段先占位，扫描完成后回填实际拷贝条数；
  - `sensor1_num`~`sensor4_num` 仍为实际拷贝条数。
- 传感器数据协议布局不变，第 1 路数据后的固定 4 字节空字段保留。
- `lookfor_four_sensor_num()` 目前不再被调用，函数及头文件声明暂保留。
- 原 `fpga_to_upper.c` 中误写在注释外的临时记录已改为注释。

## 2026-12-23

- `system.dts` 增加 `bin_buf_1m@27002000`（1MB，generic-uio）和 `pl_update_reg@43c10000`（64KB，generic-uio）两个节点。
- 新增 `test/anlu_update_test.c`：PS 侧安路 BIN 直写测试。读取 BIN 文件写入 DDR `0x27002000`，写 `BIN_DDR_ADDR`、`BIN_SIZE`、`CONTROL` 启动 PL 升级，并轮询 `STATUS/ERROR_CODE/BYTES_DONE`；可选查询 `VERSION`。
  - 编译：`make test`（生成 `test/anlu_update_test`）；
  - 运行：`./test/anlu_update_test <anlu.bin> [--verify] [--query-version]`；
  - 单独查询版本：`./test/anlu_update_test --query-only`（升级完成后复位目标板再执行）；
  - UIO 设备通过 sysfs 物理地址自动识别，不依赖 `/dev/uioN` 编号。
- 测试不经过显控/TFTP，仅用于 PS 侧直写验证；测试前需更新 DTB 并重启。
- 清理 `system.dts` 的 dtc 告警：`fpga_interrupt@0` 改为 `fpga_interrupt`，原 UIO 节点名去掉 `0x` 前缀（如 `ddr_iq_mem1@0x20000000` → `ddr_iq_mem1@20000000`）；节点顺序不变。

## 2026-12-24

- 将安路升级流程集成到主程序，采用同步执行方式（不新增线程）。
- `inc/beam.h`、`src/beam.c`、`src/fpga_init.c`：增加 `/dev/uio10`（BIN 缓冲 `0x27002000`，1MB）和 `/dev/uio11`（PL 更新寄存器 `0x43C10000`，64KB）的 UIO 映射及大小校验。
- 新增 `src/anlu_update.c`、`inc/anlu_update.h`：
  - 从当前 TCP 连接对端（显控）的 TFTP 服务器下载固定文件 `anlogic.bin` 到 `/tmp/anlogic.bin`；
  - 删除旧文件，检查长度为 1..0x60000，读入 DDR `0x27002000`；写 `BIN_DDR_ADDR`、`BIN_SIZE`、`CONTROL=0x3`，10ms 轮询 `STATUS`，默认超时 180 秒；
  - 提供 `anlu_update_query_version()` 写 `CONTROL=0x4` 并读取 `VERSION`。
- `src/upper_to_fpga.c`：
  - `<<UP`：停止声呐工作（`wsm_con=0`、`Fpga_start_mod=0`、清传感器缓存），同步执行 TFTP 下载和升级，完成后返回 `<<US` + `uint32 state` + `uint32 version`（12 字节，小端）；
  - `<<UV`：目标板复位后查询版本，返回同样的 `<<US` 状态帧；
  - `state=6` 成功，`state=7` 失败；`version` 为 `0x43C10018` 原值（升级完成时填 0）。
