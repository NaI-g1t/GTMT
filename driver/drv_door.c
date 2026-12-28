/* drv_door.c - 样品箱门光电开关驱动（/dev/light_E）
 *
 * 职责：该驱动以中断模式实现，read() 会阻塞等待中断，不能放在采集主循环里
 *       直接读。所以本模块内部常驻一个 pthread 读线程，把最新门状态缓存到
 *       静态变量，drv_door_read() 只取缓存、永不阻塞。
 * 对应实现：geosample-terminal/src/hal_board.c 的 hal_door_reader() 与
 *           hal_read_door()。
 * 环境依赖：Linux/ARM，/dev/light_E 由 fs6818 光电开关驱动提供，pthread；
 *           日志用 util.h 的 log_line()。只依赖自身头文件、board_conf.h、
 *           util.h 与系统头，不引用任何业务头文件。
 * 读值约定：read() 返回 int，等于 BOARD_DOOR_OPEN_RAW 表示门开，否则门关。
 */

#include "driver/drv_door.h"

#include "board_conf.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>

/* 成功收到一次中断事件后的休眠：给中断驱动留出重新待命时间，避免空转。 */
#define DOOR_IDLE_MS        20

/* 未取到完整数据（无中断或非阻塞返回 EAGAIN）时的重试间隔。 */
#define DOOR_RETRY_MS       50

/* 光电开关设备句柄，-1 表示未初始化或已释放。 */
static int s_fd = -1;

/* 读线程运行标志：1 运行，0 退出。volatile 保证跨线程可见性。 */
static volatile int s_run = 0;

/* 最新的门状态缓存：1 门开，0 门关。读线程写、业务线程读。 */
static volatile int s_open = 0;

/* 读线程句柄与是否已创建标志，deinit 时按标志决定是否 join。 */
static pthread_t s_thread;
static int s_thread_ok = 0;

/* 功能：箱门读线程主体。
 * 参数：void *arg —— 未使用（保留 pthread 入口签名）。
 * 返回值：void * —— 恒为 NULL。
 * 核心逻辑：循环直到 s_run 变为 0：每次 read() 一个 int，读满 4 字节说明
 *           拿到一次中断事件，按 (v == BOARD_DOOR_OPEN_RAW) 更新缓存后休眠
 *           20ms；否则（无中断或 EAGAIN）休眠 50ms 后重试。
 * 注意事项：设备以 O_NONBLOCK 打开，所以 read() 在没有中断时立即返回错误，
 *           线程不会永久阻塞在 read() 上，deinit 的 join 能在毫秒级完成；
 *           s_fd 的关闭由主线程在 join 之后进行，线程内不会读到已关闭的 fd。
 */
static void *door_reader(void *arg)
{
    int v = 0;

    (void)arg;
    while (s_run) {
        ssize_t n = read(s_fd, &v, sizeof(v));
        if (n == (ssize_t)sizeof(v)) {
            s_open = (v == BOARD_DOOR_OPEN_RAW) ? 1 : 0;
            util_sleep_ms(DOOR_IDLE_MS);
        } else {
            util_sleep_ms(DOOR_RETRY_MS);
        }
    }
    return NULL;
}

/* 功能：初始化箱门驱动：打开设备并启动常驻读线程。
 * 参数：无。
 * 返回值：int —— 0 成功；-1 打开 /dev/light_E 失败或创建线程失败
 *         （此后 drv_door_read() 返回 -1，业务侧按"门关"处理）。
 * 核心逻辑：open(O_RDWR | O_NONBLOCK)；成功后把缓存预置为"门关"、置运行标志
 *           并 pthread_create()；创建线程失败则关闭设备、复位标志、返回 -1。
 * 注意事项：打开失败只记录日志、不 abort；线程不 detach，由 deinit 负责 join。
 */
int drv_door_init(void)
{
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_fd = open(BOARD_DOOR_DEV, O_RDWR | O_NONBLOCK);
    if (s_fd < 0) {
        log_line("[DOOR] 打开 %s 失败: %s", BOARD_DOOR_DEV, strerror(errno));
        return -1;
    }
    s_open = 0;
    s_run = 1;
    if (pthread_create(&s_thread, NULL, door_reader, NULL) != 0) {
        s_run = 0;
        log_line("[DOOR] 创建读取线程失败");
        close(s_fd);
        s_fd = -1;
        return -1;
    }
    s_thread_ok = 1;
    return 0;
}

/* 功能：读取箱门状态（只取线程缓存，不阻塞）。
 * 参数：int *is_open —— 输出，1 表示门开，0 表示门关。调用方保证非 NULL。
 * 返回值：int —— 0 成功；-1 未初始化（此时 *is_open 被置 0，业务侧按门关处理）。
 * 核心逻辑：设备未打开则写 0 并返回 -1；否则把缓存值拷出并返回 0。
 * 注意事项：缓存初值为"门关"，初始化后、第一次中断到来之前都按门关处理，
 *           这样不会在上电瞬间误报开门报警。
 */
int drv_door_read(int *is_open)
{
    if (s_fd < 0) {
        *is_open = 0;
        return -1;
    }
    *is_open = s_open;
    return 0;
}

/* 功能：停止读线程并关闭设备。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：清运行标志 -> 线程存在则 pthread_join() 等其退出 -> 关闭句柄 ->
 *           复位缓存与标志。
 * 注意事项：必须先 join 再 close，否则线程可能读到已关闭的 fd；读线程每轮
 *           最多休眠 50ms，join 的等待上限是 50ms 级，不会卡住退出流程。
 */
void drv_door_deinit(void)
{
    s_run = 0;
    if (s_thread_ok) {
        pthread_join(s_thread, NULL);
        s_thread_ok = 0;
    }
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_open = 0;
}
