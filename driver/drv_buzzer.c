/* drv_buzzer.c - 蜂鸣器驱动（/dev/beep，ioctl 'B'）
 *
 * 职责：把蜂鸣器鸣响抽象成布尔量，支持两种输出方式，由 board_conf.h 的
 *       BOARD_BEEP_SOFT 选择：
 *         0 —— 常鸣：直接 ioctl 通断；
 *         1 —— 轻音：内部脉冲线程按 BOARD_BEEP_ON_MS / BOARD_BEEP_OFF_MS
 *              交替通断，平均响度显著降低（默认值）。
 * 对应实现：geosample-terminal/src/hal_board.c 的 hal_beep_worker() 与
 *           hal_buzzer_set()。
 * 环境依赖：Linux/ARM，/dev/beep 由 fs6818 蜂鸣器驱动提供，pthread；
 *           日志用 util.h 的 log_line()。只依赖自身头文件、board_conf.h、
 *           util.h 与系统头，不引用任何业务头文件。
 * 驱动约定：ioctl 'B'，arg 0 = 鸣响，arg 1 = 停止。
 */

#include "driver/drv_buzzer.h"

#include "board_conf.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* 蜂鸣器 ioctl 请求号：'B' 魔数 + 命令号 0/1。 */
#define IOCTL_MAGIC_BEEP    'B'
#define BEEP_ON             _IO(IOCTL_MAGIC_BEEP, 0)
#define BEEP_OFF            _IO(IOCTL_MAGIC_BEEP, 1)

/* 脉冲线程每轮轮询间隔（毫秒）：决定鸣叫周期的最大误差，10ms 足够。 */
#define BEEP_TICK_MS        10

/* 蜂鸣器设备句柄，-1 表示未初始化或已释放。 */
static int s_fd = -1;

/* 业务请求状态：0 停止，1 鸣响。轻音模式下由脉冲线程读取。 */
static int s_on = 0;

#if BOARD_BEEP_SOFT
/* 脉冲线程运行标志：1 运行，0 退出。volatile 保证线程与主线程可见性。 */
static volatile int s_run = 0;

/* 轻音模式下的鸣叫请求：1 请求鸣叫，0 请求静音。 */
static volatile int s_req = 0;

/* 脉冲线程句柄与是否已创建标志，deinit 时按标志决定是否 join。 */
static pthread_t s_thread;
static int s_thread_ok = 0;

/* 功能：蜂鸣器轻音脉冲线程主体。
 * 参数：void *arg —— 未使用（保留 pthread 入口签名）。
 * 返回值：void * —— 恒为 NULL。
 * 核心逻辑：循环直到 s_run 变为 0：无鸣叫请求时，若当前处于鸣叫相位则先
 *           下发 BEEP_OFF 再休眠；有请求时按 util_now_ms() 判断是否到达
 *           相位切换时刻，到点就翻转相位并按 BOARD_BEEP_ON_MS /
 *           BOARD_BEEP_OFF_MS 计算下一次切换时刻；每轮固定休眠 10ms。
 *           退出循环后补一次 BEEP_OFF，保证线程结束时蜂鸣器一定静止。
 * 注意事项：切换时刻用单调时钟累计，不会因休眠抖动而漂移；s_fd 的关闭由
 *           主线程在 pthread_join() 之后进行，线程内不会读到已关闭的 fd。
 */
static void *buzzer_worker(void *arg)
{
    int phase_on = 0;
    uint64_t next_ms = util_now_ms();

    (void)arg;
    while (s_run) {
        if (!s_req) {
            if (phase_on) {
                ioctl(s_fd, BEEP_OFF);
                phase_on = 0;
            }
            util_sleep_ms(BEEP_TICK_MS);
            continue;
        }
        if (util_now_ms() >= next_ms) {
            phase_on = phase_on ? 0 : 1;
            ioctl(s_fd, phase_on ? BEEP_ON : BEEP_OFF);
            next_ms = util_now_ms() + (uint64_t)(phase_on ? BOARD_BEEP_ON_MS
                                                          : BOARD_BEEP_OFF_MS);
        }
        util_sleep_ms(BEEP_TICK_MS);
    }
    if (s_fd >= 0) {
        ioctl(s_fd, BEEP_OFF);
    }
    return NULL;
}
#endif /* BOARD_BEEP_SOFT */

/* 功能：初始化蜂鸣器驱动：打开设备、静音，轻音模式下同时启动脉冲线程。
 * 参数：无。
 * 返回值：int —— 0 成功；-1 打开 /dev/beep 失败或（轻音模式）创建线程失败。
 * 核心逻辑：open(O_RDWR) 后立即 BEEP_OFF；BOARD_BEEP_SOFT=1 时先置运行标志
 *           再 pthread_create()，创建失败则关闭设备、复位标志并返回 -1。
 * 注意事项：打开失败只记录日志、不 abort；线程不 detach，由 deinit 负责 join。
 */
int drv_buzzer_init(void)
{
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_on = 0;
    s_fd = open(BOARD_BEEP_DEV, O_RDWR);
    if (s_fd < 0) {
        log_line("[BEEP] 打开 %s 失败: %s", BOARD_BEEP_DEV, strerror(errno));
        return -1;
    }
    ioctl(s_fd, BEEP_OFF);
#if BOARD_BEEP_SOFT
    s_req = 0;
    s_run = 1;
    if (pthread_create(&s_thread, NULL, buzzer_worker, NULL) != 0) {
        s_run = 0;
        log_line("[BEEP] 创建脉冲线程失败，改用常鸣模式");
        close(s_fd);
        s_fd = -1;
        return -1;
    }
    s_thread_ok = 1;
#endif
    return 0;
}

/* 功能：设置蜂鸣器鸣响/停止。
 * 参数：int on —— 0 停止，非 0 鸣响（内部归一化为 0/1）。
 * 返回值：无。
 * 核心逻辑：与 s_on 比较做去重，状态未变化直接返回；轻音模式只更新请求标志
 *           s_req，由脉冲线程产生实际的 ON/OFF 波形；常鸣模式直接下发 ioctl。
 * 注意事项：去重可以避免业务层每个采集周期都重复设置时刷屏；设备未打开时
 *           状态照样更新，方便设备恢复后按下一次设置生效。
 */
void drv_buzzer_set(int on)
{
    on = on ? 1 : 0;
    if (on == s_on) {
        return;
    }
    s_on = on;
#if BOARD_BEEP_SOFT
    s_req = on;
#else
    if (s_fd >= 0) {
        ioctl(s_fd, on ? BEEP_ON : BEEP_OFF);
    }
#endif
}

/* 功能：停止鸣响、结束脉冲线程并关闭设备。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：清请求标志 -> 清运行标志 -> 若线程已创建则 pthread_join()
 *           等待其退出 -> 下发 BEEP_OFF -> 关闭句柄。
 * 注意事项：必须先 join 再 close，否则线程可能读到已关闭的 fd；脉冲线程
 *           每轮只休眠 10ms，join 的等待上限是毫秒级，不会卡住退出流程。
 */
void drv_buzzer_deinit(void)
{
#if BOARD_BEEP_SOFT
    s_req = 0;
    s_run = 0;
    if (s_thread_ok) {
        pthread_join(s_thread, NULL);
        s_thread_ok = 0;
    }
#endif
    if (s_fd >= 0) {
        ioctl(s_fd, BEEP_OFF);
        close(s_fd);
        s_fd = -1;
    }
    s_on = 0;
}
