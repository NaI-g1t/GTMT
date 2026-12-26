#include "upload.h"

#include "driver/drv_gps.h"
#include "driver/drv_net.h"

int upload_init(void)
{
    /* TODO: 初始化上传通道与历史路径数据状态。 */
    return 0;
}

int upload_once(void)
{
    /* TODO: 读取待上传数据并执行一次上传。 */
    return 0;
}

void upload_deinit(void)
{
    /* TODO: 关闭上传通道并释放资源。 */
}

void *upload_thread(void *arg)
{
    (void)arg;

    /* TODO: 周期调用 upload_once()。 */
    return NULL;
}
