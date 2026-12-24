# S231 参数文件部署

本目录的五个文件与 PL 交接目录 `param` 中经过 0x140 板测的文件逐字节一致。

运行 `app` 前，把以下文件放到开发板的 `/test/param/`：

- `sinc11_6x32_le.bin`（6144 字节，256 项 × 6 个小端 32 位字）
- `full_apod_q15.mem`
- `sub_apod_q15.mem`
- `beam_angle_q29.mem`
- `rolls0.bin`

程序启动时读取并验证五个文件；缺文件或格式错误时直接退出，不会启动湿端接收线程。也可以设置环境变量 `S231_PARAM_DIR` 指向其他板端目录。文件只在启动时读取，逐 Ping 流程不访问文件系统。

SINC、全阵、子阵与全零 Roll 表在启动时写入 CFG；首帧真实基础角度在首次 CBF START 前通过 PS shadow/commit 通道提交。PL 若在程序运行期间重新加载 bitstream，需重启程序以重新装载参数表。
