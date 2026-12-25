#include "command.h"

int command_init(void)
{
    /* TODO: 初始化命令表与命令行提示信息。 */
    return 0;
}

int command_execute(const char *line)
{
    (void)line;

    /* TODO: 解析并执行一行命令。 */
    return 0;
}

void command_loop(void)
{
    /* TODO: 在主线程中读取命令并调用 command_execute()。 */
}
