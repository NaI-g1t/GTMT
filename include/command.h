#ifndef GTMT_COMMAND_H
#define GTMT_COMMAND_H

#include "common.h"

/* 初始化命令行业务。 */
int command_init(void);

/* 执行一行命令，返回 0 表示成功。 */
int command_execute(const char *line);

/* 主线程命令行循环：读取命令并分发给 command_execute()。 */
void command_loop(void);

#endif /* GTMT_COMMAND_H */
