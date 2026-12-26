#ifndef GTMT_DRV_NET_H
#define GTMT_DRV_NET_H

#include <stddef.h>

/* 初始化网络驱动，返回 0 表示成功。 */
int drv_net_init(void);

/* 连接服务器，返回 0 表示成功。 */
int drv_net_connect(void);

/* 发送数据，返回 0 表示成功。 */
int drv_net_send(const void *data, size_t len);

/* 接收数据，返回实际接收字节数，失败返回负值。 */
int drv_net_recv(void *buf, size_t len);

/* 关闭当前连接。 */
void drv_net_close(void);

#endif /* GTMT_DRV_NET_H */
