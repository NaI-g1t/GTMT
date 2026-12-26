#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "alarm.h"
#include "command.h"
#include "common.h"
#include "fan_ctrl.h"
#include "indicator.h"
#include "led_key.h"
#include "sensor.h"
#include "upload.h"

#define ARRAY_LEN(array) (sizeof(array) / sizeof((array)[0]))

/* 共享运行状态与其互斥锁，供全部业务线程使用。 */
SysStatus g_sys_status;
pthread_mutex_t g_status_mutex = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    const char *name;
    int (*init)(void);
    void *(*worker)(void *);
    void (*deinit)(void);
    pthread_t tid;
    int started;
} Module;

/* 需要初始化的业务模块；无独立线程的模块将 worker 设为 NULL。 */
static Module g_modules[] = {
    {"sensor",    sensor_init,    sensor_thread,    sensor_deinit,    0, 0},
    {"led_key",   led_key_init,   led_key_thread,   led_key_deinit,   0, 0},
    {"indicator", indicator_init, NULL,             indicator_deinit, 0, 0},
    {"alarm",     alarm_init,     alarm_thread,     alarm_deinit,     0, 0},
    {"fan_ctrl",  fan_ctrl_init,  fan_ctrl_thread,  fan_ctrl_deinit,  0, 0},
    {"upload",    upload_init,    upload_thread,    upload_deinit,    0, 0},
    {"command",   command_init,   NULL,             NULL,             0, 0},
};

static int init_modules(void)
{
    size_t i;

    for (i = 0; i < ARRAY_LEN(g_modules); ++i) {
        if (g_modules[i].init == NULL) {
            continue;
        }

        if (g_modules[i].init() != 0) {
            fprintf(stderr, "GTMT: 初始化模块 %s 失败\n", g_modules[i].name);
            return -1;
        }
    }

    return 0;
}

static int start_workers(void)
{
    size_t i;
    int error;

    for (i = 0; i < ARRAY_LEN(g_modules); ++i) {
        if (g_modules[i].worker == NULL) {
            continue;
        }

        error = pthread_create(&g_modules[i].tid, NULL, g_modules[i].worker, NULL);
        if (error != 0) {
            fprintf(stderr, "GTMT: 创建模块 %s 线程失败: %s\n",
                    g_modules[i].name, strerror(error));
            return -1;
        }

        g_modules[i].started = 1;
    }

    return 0;
}

static void join_workers(void)
{
    size_t i;
    int error;

    for (i = 0; i < ARRAY_LEN(g_modules); ++i) {
        if (!g_modules[i].started) {
            continue;
        }

        error = pthread_join(g_modules[i].tid, NULL);
        if (error != 0) {
            fprintf(stderr, "GTMT: 等待模块 %s 线程退出失败: %s\n",
                    g_modules[i].name, strerror(error));
        }

        g_modules[i].started = 0;
    }
}

static void deinit_modules(void)
{
    size_t i = ARRAY_LEN(g_modules);

    while (i > 0) {
        --i;
        if (g_modules[i].deinit != NULL) {
            g_modules[i].deinit();
        }
    }
}

int main(void)
{
    memset(&g_sys_status, 0, sizeof(g_sys_status));

    if (init_modules() != 0) {
        (void)pthread_mutex_destroy(&g_status_mutex);
        return 1;
    }

    if (start_workers() != 0) {
        join_workers();
        deinit_modules();
        (void)pthread_mutex_destroy(&g_status_mutex);
        return 1;
    }

    /* 主线程负责命令行交互。 */
    command_loop();

    join_workers();
    deinit_modules();
    (void)pthread_mutex_destroy(&g_status_mutex);
    return 0;
}
