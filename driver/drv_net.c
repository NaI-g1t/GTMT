#include "driver/drv_net.h"

#include "board_conf.h"

int drv_net_init(void)
{
    /* TODO: 初始化 TCP 客户端资源。 */
    return 0;
}

int drv_net_connect(void)
{
    /* TODO: 按 BOARD_SERVER_IP / BOARD_SERVER_PORT 建立连接。 */
    return 0;
}

int drv_net_send(const void *data, size_t len)
{
    (void)data;
    (void)len;

    /* TODO: 发送指定长度数据。 */
    return 0;
}

int drv_net_recv(void *buf, size_t len)
{
    (void)buf;
    (void)len;

    /* TODO: 接收数据并返回实际字节数。 */
    return 0;
}

void drv_net_close(void)
{
    /* TODO: 关闭连接并释放套接字。 */
}
