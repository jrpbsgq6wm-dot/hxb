#ifndef ANLU_UPDATE_H
#define ANLU_UPDATE_H

#include <stdint.h>

/* <<US 状态帧中的终态值 */
#define ANLU_UPDATE_STATE_SUCCESS   6u
#define ANLU_UPDATE_STATE_FAILED    7u

/*
 * 功能: 从当前 TCP 连接对端的 TFTP 服务器下载 anlogic.bin 到 /tmp/anlogic.bin，
 *       校验大小后写入 DDR 0x27002000，再按测试程序流程启动并等待 PL 升级完成。
 * 参数: sock_fd 为已连接的显控 TCP socket，用 getpeername() 取得 TFTP 服务器 IP。
 * 返回值: 0 升级成功；-1 失败。
 */
int anlu_update_run(int sock_fd);

/*
 * 功能: 写 PL 更新寄存器 CONTROL=0x4，查询安路目标版本。
 * 参数: version 输出 VERSION 寄存器原始值。
 * 返回值: 0 查询成功；-1 失败。
 */
int anlu_update_query_version(uint32_t *version);

#endif
