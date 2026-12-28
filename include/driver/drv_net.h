#ifndef GTMT_DRV_NET_H
#define GTMT_DRV_NET_H

#include <stddef.h>

/* =====================================================================
 * 驱动：TCP 客户端（平台长连接）
 * 封装非阻塞连接、带超时接收、整帧发送与优雅关闭，不含任何协议解析。
 * ===================================================================== */

/* 初始化网络驱动：清理连接状态。
 * 参数：无。返回值：0 成功。 */
int drv_net_init(void);

/* 建立到平台的连接（带超时）。
 * 参数：ip —— 目标 IPv4 地址；port —— 端口；timeout_ms —— 连接超时毫秒。
 * 返回值：0 成功；-1 参数非法或连接失败（失败后不保留半连接）。
 * 说明：连接成功后设置 TCP_NODELAY，保证下发应答低延迟。 */
int drv_net_connect(const char *ip, int port, int timeout_ms);

/* 查询连接状态。
 * 返回值：1 已连接，0 未连接。 */
int drv_net_is_connected(void);

/* 发送指定长度数据（内部循环直到发完或出错）。
 * 参数：data/len —— 待发送数据。
 * 返回值：0 成功；-1 未连接或发送失败（失败时驱动自动关闭连接）。 */
int drv_net_send(const void *data, size_t len);

/* 接收数据。
 * 参数：buf/len —— 接收缓冲；timeout_ms —— 等待超时毫秒。
 * 返回值：>0 实际接收字节数；0 对端关闭或链路错误（驱动已关闭连接）；
 *         -1 超时无数据（连接保持）。 */
int drv_net_recv(void *buf, size_t len, int timeout_ms);

/* 关闭当前连接（幂等）。 */
void drv_net_close(void);

/* 释放网络驱动资源（内部先关闭连接）。 */
void drv_net_deinit(void);

#endif /* GTMT_DRV_NET_H */
