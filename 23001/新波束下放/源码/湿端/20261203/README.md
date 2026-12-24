# 湿端姿态时间回退候选 app（2026-12-03）

- 程序：bin/app（ARMv7/EABI5 hard-float，静态链接）。SHA-256：57b0ec5db0a5b398e9d2e1f69da0175f040270741a7b13c60088726c8ebe6cd1
- 源码基线：F:/Pri_2026_F/S23001/20261114/20261114/src。基线 beam_data.c SHA-256：5a08a5948b658bd0483435e47cb503305f86c6017b968cc83a8879b2502b19c9；本地基线 bin/app SHA-256：3dce40be554c1b018a26704014cb746bcd1b34afd85e24124eae4482236c55bb。未核对现场 app 是否与本地基线一致。
- PL 核查基线：393a267fddd573444987bfa3ce3cc865f4cead0a，寄存器 DATE=2026110502。保持原 bit，不动干端、协议或启动配置，不增加 BUILD_ID/DATE 校验、不排序或改写时间戳。候选未部署。

## 故障与改动

截图中 TimeTag 和时分秒均出现 -190 ms 的回退（正常步长 +10 ms）。20261114 湿端 PS 以前扫 100 个姿态槽计数，再拷贝 DDR 开头的等长前缀；命中的槽只要有空洞，就会送出实际上没通过判据的旧槽。另外源代码看似容忍帧号 ±2，实际上目标帧字段是 unsigned int；正常范围内旧两帧产生无符号下溢而不计数，超前两帧却会计数。不能把“每次复用都有回退”当成结论。

本候选只对姿态槽按 0xDDDDDDDD 和原本的目标帧号 FrameNumber-1 逐条选取，匹配才复制原始 256 字节并计数，保留 DDR 槽顺序；没有匹配时仅该姿态段为零条，不拦截声呐帧。普通和原始数据组包入口都复用该逻辑。没有改其他传感器的筛选或既有封包布局；测试配置和对应的 2026110502 PL 没有独立 ZDA 槽输出（sensor2=0）。

## 验证

- verification_red.log：旧源码生产组包函数回放构造输入，目标帧记录夹着旧槽、或读取到超前两帧的 bank 时，普通和原始路径均得到 -190 ms；旧版在有效槽连续且旧记录只留在尾部时不回退。
- verification_green.log：新版同样的组包回放 10/10 通过；验证姿态内容、次序、计数、下游 SVT 位置、传感器段长度；覆盖无匹配、第 100 槽和 32 位帧号回绕。x86 回放仅用 host_copy_shim.py 替换 ARM 汇编搬运，真正 ARM app 使用原搬运代码交叉编译。未验证实板、现场原始包或串口输入。
- 补丁：wet_attitude.patch；两份修改后的源文件在 src/。在湿端源码工程根目录可用 git apply --check wet_attitude.patch 检查兼容性（将补丁复制到该目录或用绝对路径）。

## 现场复核建议

先备份当前湿端 app，试候选时保持 2026110502 bit 不变，使用同一采集配置；同时看时间是否再回退，以及姿态条数是否正常、是否在某些 ping 变成零。若还有问题，保留湿端 8000 的原始包（含声呐帧号及回退点前后姿态记录的帧号、PPS 秒计数、子秒计数），用于区分 DDR/组包错位、同帧原始时间戳异常和显控记录侧重排。不要只看重新排序后的 MATLAB 表。

## 本压缩包说明

- `src/` 是本次编译使用的完整湿端 C 源码和头文件，包含 `Makefile`；不是仅有补丁。`bin/app` 与原交付的 `app_wet_attitude_20261203` 字节一致。
- Linux 解压后如执行位未保留，运行 `chmod +x bin/app`。包内没有 bit，也没有修改板上的默认启动配置。
- 如需复编本包的静态 ARM app，在包内 `src/` 下用与原构建相同的 GCC 11.4 命令（不加 `-O1/-O2`，保持原 ARM 内联汇编的编译方式）：

  ```sh
  arm-linux-gnueabihf-gcc -static beam.c beam_globals.c beam_fpga_io.c beam_network.c beam_config.c beam_control.c beam_sensor.c beam_data.c beam_mirror_8002.c beam_mirror_8003.c beam_threads.c pc_matched_filter.c -o ../bin/app -lpthread -lm
  ```

- 回归材料放在 `validation/`。`SHA256SUMS.txt` 列出包内文件校验值。
