#ifndef GTMT_COMMAND_H
#define GTMT_COMMAND_H

#include "common.h"

/* =====================================================================
 * 业务层：命令行交互（在主线程运行，不占用独立线程）
 * 支持的命令：help/?, info, sample, batch, records, events, export,
 *             uppath, quit/exit
 * ===================================================================== */

/* 初始化命令行业务：写出演示用历史轨迹文件（不存在时）。
 * 参数：无。返回值：0 成功，-1 失败。 */
int command_init(void);

/* 执行一行命令（不含换行符）。
 * 参数：line —— 命令行文本，允许空串与前后空格。
 * 返回值：0 执行完成，1 表示收到退出命令（调用者应结束命令行循环）。
 * 说明：参数按空格/制表符切分，支持用双引号包裹含空格的参数。 */
int command_execute(const char *line);

/* 主线程命令行循环：从标准输入逐行读取并执行，直到 quit/exit、EOF
 * 或收到退出信号。返回前会把 g_app_running 置 0。
 * 参数：无。返回值：无。 */
void command_loop(void);

/* 打印命令帮助。 */
void command_print_help(void);

/* 信号处理入口：把 SIGINT/SIGTERM 转换为退出请求（只置标志，不做 I/O）。
 * 参数：signum —— 信号编号。返回值：无。 */
void command_on_signal(int signum);

#endif /* GTMT_COMMAND_H */
