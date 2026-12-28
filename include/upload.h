#ifndef GTMT_UPLOAD_H
#define GTMT_UPLOAD_H

#include <stddef.h>

#include "common.h"

/* =====================================================================
 * 业务层：平台通信（TCP 长连接 + 协议收发 + 历史轨迹补传）
 * 单线程网络循环负责：连接/重连、接收解析、心跳、位置上报、
 * 离线队列补传、历史轨迹逐点补传、平台下行指令处理与应答。
 * ===================================================================== */

/* 默认历史轨迹文件（相对数据目录）。 */
#define UPLOAD_HISTORY_PATH     "history_path.txt"

/* 重连间隔（毫秒）。 */
#define UPLOAD_RECONNECT_MS     3000U

/* 单次接收等待（毫秒），保证线程能及时响应退出标志。 */
#define UPLOAD_RECV_TIMEOUT_MS  40

/* 离线队列补传的最小间隔（毫秒）。 */
#define UPLOAD_FLUSH_INTERVAL_MS 120U

/* 历史轨迹逐点补传的间隔（毫秒）。 */
#define UPLOAD_PATH_INTERVAL_MS 120U

/* 连接超时（毫秒）。 */
#define UPLOAD_CONNECT_TIMEOUT_MS 800

/* 初始化上传业务：初始化网络驱动与历史轨迹任务状态。
 * 参数：无。
 * 返回值：0 成功（网络驱动不可用时降级运行，仅打印告警）。
 * 说明：无论链路是否可用都会启动线程，由线程负责反复重连。 */
int upload_init(void);

/* 执行一次上传周期（连接、收包、心跳、上报、补传）。
 * 参数：无。返回值：0 成功，-1 表示当前链路不可用。
 * 说明：由 upload_thread 周期调用，也可在命令行中手动触发一次。 */
int upload_once(void);

/* 业务线程入口：循环调用 upload_once() 直到 g_app_running 清零。
 * 参数：arg —— 未使用。返回值：NULL。 */
void *upload_thread(void *arg);

/* 关闭连接并释放网络驱动资源。 */
void upload_deinit(void);

/* 提交历史轨迹补传任务。
 * 参数：path —— 轨迹文件绝对/相对路径，不能为空。
 * 返回值：0 已受理，-1 已有任务在跑或参数非法。 */
int upload_path_submit(const char *path);

/* 查询历史轨迹任务进度。
 * 参数：active/sent/done —— 输出参数，均可传 NULL。
 *       active=1 上传中；sent=已发送点数；done=1 上次任务已完成。
 * 返回值：无。 */
void upload_path_progress(int *active, int *sent, int *done);

/* 取默认历史轨迹文件路径（数据目录内）。
 * 参数：out/sz —— 输出缓冲。
 * 返回值：无。 */
void upload_default_history_path(char *out, size_t sz);

#endif /* GTMT_UPLOAD_H */
