#ifndef GTMT_UPLOAD_H
#define GTMT_UPLOAD_H

#include "common.h"

/* 数据上传周期（毫秒）。 */
#define UPLOAD_PERIOD_MS        60000U

/* 历史路径数据文件。 */
#define UPLOAD_HISTORY_PATH     "history_path/path01.txt"

/* 初始化上传业务。 */
int upload_init(void);

/* 执行一次数据上传，返回 0 表示成功。 */
int upload_once(void);

/* 业务线程入口：周期执行数据上传。 */
void *upload_thread(void *arg);

/* 关闭上传通道并释放资源。 */
void upload_deinit(void);

#endif /* GTMT_UPLOAD_H */
