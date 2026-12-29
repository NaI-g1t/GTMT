/* command.c - 业务层：命令行交互
 *
 * 在主线程执行（不占独立线程）：逐行读取标准输入 -> 切分参数 -> 分发命令。
 * 支持的命令：help/?、info/status、uppath、records/record、
 *             events/event、export、quit/exit。
 * 本模块只使用 store/upload/config/util 的公开接口与 common.h 的快照接口读取
 * 运行状态，不直接访问任何硬件驱动，因此可在无板卡的主机上单独调试。
 */
#include "command.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "config.h"
#include "store.h"
#include "upload.h"
#include "util.h"

/* 单行命令最大长度（含结尾 0），与旧实现保持一致。 */
#define CMD_LINE_MAX        1024
/* 单行命令最多切分出的参数个数。 */
#define CMD_ARG_MAX         24
/* 文件路径缓冲长度（导出路径可能较长）。 */
#define CMD_PATH_MAX        600
/* 错误信息缓冲长度。 */
#define CMD_ERR_MAX         256

/* =====================================================================
 * 命令行解析辅助
 * ===================================================================== */

/* 功能：把一行命令按空格/制表符切分成参数数组，支持双引号包裹含空格的参数。
 * 参数：line —— char *，待切分的命令行（会被就地写入 '\0' 切割）；
 *       argv —— char *[]，输出参数指针数组；
 *       max  —— int，argv 的最大容量。
 * 返回值：int —— 切分出的参数个数（0 表示空行）。
 * 核心逻辑：跳过前导空格与制表符；遇到引号时取引号内的整段（引号本身去掉），
 *           否则取到下一个空格/制表符为止，两种方式都在结尾写 '\0' 后继续扫描。
 * 注意事项：不做转义处理，不分配内存，argv 指向 line 内部，生命周期与 line 相同。
 */
static int cmd_tokenize(char *line, char **argv, int max)
{
    int n = 0;
    char *p = line;

    while (*p && n < max) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (*p == '"') {
            p++;
            argv[n++] = p;
            while (*p && *p != '"') p++;
            if (*p) *p++ = '\0';
        } else {
            argv[n++] = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            if (*p) *p++ = '\0';
        }
    }
    return n;
}

/* 功能：在参数数组中查找 "--选项 值" 形式选项，返回其后的取值。
 * 参数：argc  —— int，参数个数；
 *       argv  —— char *[]，参数数组；
 *       start —— int，从该下标开始扫描；
 *       name  —— const char *，选项名，例如 "--from"。
 * 返回值：const char * —— 找到时返回紧跟其后的参数指针；未找到返回 NULL。
 * 核心逻辑：线性扫描到 argc-1 为止（保证 i+1 合法），逐项 strcmp 比较选项名。
 * 注意事项：重复出现同名选项时取第一个；缺少取值的孤立选项被忽略。
 */
static const char *cmd_arg_opt(int argc, char **argv, int start, const char *name)
{
    int i;

    for (i = start; i < argc - 1; i++)
        if (!strcmp(argv[i], name)) return argv[i + 1];
    return NULL;
}

/* =====================================================================
 * 帮助
 * ===================================================================== */

/* 功能：打印完整的命令帮助清单。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：一次 printf 输出分段帮助文本（基础/记录导出两组），
 *           每行含命令、参数占位与中文说明。
 * 注意事项：文本面向操作人员，改动需同步 README 与命令实现；
 *           运行平台只支持 Linux/ARM，因此没有仿真调试相关条目。
 */
void command_print_help(void)
{
    printf(
"\n========== 地质样品运输监控终端 命令帮助 ==========\n"
" [基础]\n"
"  ? | help                         显示本帮助\n"
"  info                             查看传感器/执行器/网络/上报统计\n"
"  th <上限> <下限>                 本地设置温度上下限(℃), 例: th 38 -6 (保存并立即生效)\n"
"  uppath <路径文件>                上传历史轨迹坐标(必须指定文件; 可写完整路径或数据目录下文件名)\n"
"  quit | exit                      退出程序\n"
" [记录 / 查询 / 导出]\n"
"  records [条数] [--from 时间] [--to 时间]                    历史运输记录(默认最近10条)\n"
"  events  [条数] [--from 时间] [--to 时间]                    告警与操作事件\n"
"  export <records|events|all> [输出路径] [--from 时间] [--to 时间]\n"
"            时间格式: YYYY-MM-DD 或 \"YYYY-MM-DD HH:MM:SS\"\n"
"            默认输出: data/exports/<类型>_<时间戳>.csv\n"
"===================================================\n\n");
}

/* =====================================================================
 * info
 * ===================================================================== */

/* 功能：打印终端运行状态总览（温度/箱门/风扇/报警/定位/网络/收发/轨迹/电话）。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：1) status_snapshot() 取共享状态一致快照，温度阈值与当前温度转字符串；
 *           2) 查询历史轨迹补传进度；
 *           3) 按固定格式逐行输出，格式与原实现逐字一致。
 * 注意事项：状态只经快照读取，避免 printf 序列期间被其它线程改写。
 */
static void cmd_info(void)
{
    SysStatus s;
    char tstr[16] = "--", up[16], lo[16], tbuf[32];
    int path_active = 0, path_sent = 0, path_done = 0;

    status_snapshot(&s);
    fmt_local_time(time(NULL), tbuf, sizeof(tbuf));
    if (s.temp_valid) temp_to_str(s.temp_centi, tstr, sizeof(tstr));
    temp_to_str(s.temp_upper, up, sizeof(up));
    temp_to_str(s.temp_lower, lo, sizeof(lo));

    upload_path_progress(&path_active, &path_sent, &path_done);

    printf("\n========== 终端运行状态 [%s] ==========\n", tbuf);
    printf(" 温度  : %s%s ℃  (阈值 %s ~ %s ℃, %s)\n",
           tstr, s.temp_valid ? "" : "(无效)", lo, up,
           !s.temp_valid ? "无有效数据" : (s.temp_alarm ? (s.temp_high ? "超上限!" : "超下限!") : "正常"));
    printf(" 箱门  : %s%s%s\n", s.door_open ? "开启" : "关闭",
           s.remote_door_alarm ? "  [平台开门报警中: 蜂鸣器响, 关闭箱门解除]" : "",
           s.local_door_alarm ? "  [本机门开超时报警中: 蜂鸣器响, 关闭箱门解除]" : "");
    printf(" 风扇  : %s  (%s)   蜂鸣器: %s\n", s.fan_on ? "开" : "关",
           s.temp_alarm ? "温度越界联动" : (s.fan_remote == 1 ? "平台0x8812遥控" : "关闭/自动待命"),
           s.buzzer_on ? "报警中" : "关");
    printf(" 报警  : %s  报警标志=0x%08X  状态位=0x%08X  作业状态=%d\n",
           s.alarm_active ? "激活" : "无", (unsigned)s.alarm_bits, (unsigned)s.status_bits, s.work_status);
    printf(" 定位  : %s  纬度=%.6f 经度=%.6f 高程=%dm 速度=%.1fkm/h 方向=%d° 卫星=%d 里程=%.1fkm\n",
           s.gps_ok ? "有效" : "无效", s.lat, s.lon, s.alt_m, s.speed_kph, s.direction, s.sats,
           (double)s.mileage_dm / 10.0);
    printf(" 网络  : %s (%s:%d)  离线缓存=%d 帧  上报成功=%u 入队=%u\n",
           s.net_ok ? "已连接" : "未连接", g_cfg.server_ip, g_cfg.server_port,
           store_offline_count(), (unsigned)s.uploads_ok, (unsigned)s.uploads_queued);
    printf(" 收发  : 发帧=%u 收帧=%u 接收错误=%u\n",
           (unsigned)s.frames_tx, (unsigned)s.frames_rx, (unsigned)s.rx_errors);
    if (path_active) printf(" 历史轨迹: 上传中, 已发送 %d 点\n", path_sent);
    else printf(" 历史轨迹: 空闲%s\n", path_done ? " (上次任务已完成)" : "");
    printf(" 报警电话: %s\n", s.phone);
    printf("============================================\n\n");
}

/* =====================================================================
 * 记录 / 事件查询
 * ===================================================================== */

/* 查询结果动态数组：按需扩容保存 store_query 回调到的每一行原始 CSV 文本。 */
typedef struct {
    char **lines;               /* 行指针数组，每个元素为 malloc 出来的副本 */
    int    n;                   /* 已保存行数 */
    int    cap;                 /* lines 当前容量 */
} QList;

/* 功能：store_query 的行回调，把一行原始 CSV 文本追加进 QList。
 * 参数：line —— const char *，命中的一整行文本（不含行尾换行）；
 *       ud   —— void *，指向调用者的 QList。
 * 返回值：int —— 恒返回 0，表示继续遍历后续行。
 * 核心逻辑：容量不足时按 128 起步、每次翻倍 realloc；随后 malloc 定长缓冲并用
 *           memcpy 复制整行（不用 strdup，以兼容老工具链）。
 * 注意事项：内存不足时直接跳过该行且不报错（仍继续遍历），保证查询不中断；
 *           释放由 q_free() 统一负责，调用者不能重复 free。
 */
static int q_push(const char *line, void *ud)
{
    QList *q = (QList *)ud;
    char *copy;
    size_t len;

    if (q->n >= q->cap) {
        int nc = q->cap ? q->cap * 2 : 128;
        char **nl = (char **)realloc(q->lines, sizeof(char *) * (size_t)nc);

        if (!nl) return 0;
        q->lines = nl;
        q->cap = nc;
    }
    len = strlen(line);
    copy = (char *)malloc(len + 1);
    if (!copy) return 0;
    memcpy(copy, line, len + 1);
    q->lines[q->n++] = copy;
    return 0;
}

/* 功能：释放 QList 持有的全部行副本与指针数组，并把结构体清零。
 * 参数：q —— QList *，待释放的查询结果。
 * 返回值：无。
 * 核心逻辑：逐行 free 后 free 指针数组，最后 memset 复位，便于复用或二次释放安全。
 * 注意事项：对已清零的 QList 再次调用是安全的（free(NULL) 合法）。
 */
static void q_free(QList *q)
{
    int i;

    for (i = 0; i < q->n; i++) free(q->lines[i]);
    free(q->lines);
    memset(q, 0, sizeof(*q));
}

/* 功能：打印时间过滤参数格式错误提示。
 * 参数：msg —— const char *，错误说明文本。
 * 返回值：无。
 * 核心逻辑：统一加上 "[错误] " 前缀后输出并换行。
 * 注意事项：只负责显示，不参与流程控制。
 */
static void print_filter_opts_error(const char *msg)
{
    printf("[错误] %s\n", msg);
}

/* 功能：执行 records 命令，列出最近 N 条运输记录。
 * 参数：argc —— int，参数个数；argv —— char *[]，参数数组（argv[0] 为 "records"）。
 * 返回值：无（结果直接打印到标准输出）。
 * 核心逻辑：1) 首个非选项参数为条数（默认 10，必须为正整数）；
 *           2) --from/--to 归一化为完整时间串后交给 store_query 过滤；
 *           3) 回调把命中行收进 QList，只打印尾部 limit 条；
 *           4) 每行再用 csv_split 拆成 18 个以上字段，按固定列顺序输出关键字段。
 * 注意事项：字段数不足 18 行被跳过（兼容历史数据格式变化）；
 *           QList 在所有返回路径上都必须 q_free，避免内存泄漏。
 */
static void cmd_records(int argc, char **argv)
{
    int limit = 10, i;
    const char *of = cmd_arg_opt(argc, argv, 1, "--from");
    const char *ot = cmd_arg_opt(argc, argv, 1, "--to");
    char from[32] = "", to[32] = "";
    QList q;

    memset(&q, 0, sizeof(q));
    if (argc > 1 && argv[1][0] != '-') {
        int v;

        if (!parse_int_strict(argv[1], &v) || v <= 0) { printf("[错误] 条数必须为正整数\n"); return; }
        limit = v;
    }
    if (of && !time_arg_normalize(of, from, sizeof(from), 0)) { print_filter_opts_error("--from 时间格式错误"); return; }
    if (ot && !time_arg_normalize(ot, to, sizeof(to), 1)) { print_filter_opts_error("--to 时间格式错误"); return; }

    if (store_query("records", from, to, q_push, &q) < 0) { printf("[错误] 读取记录失败\n"); q_free(&q); return; }
    if (q.n == 0) { printf("没有符合条件的运输记录\n"); q_free(&q); return; }
    printf("\n--- 运输记录 (共 %d 条, 显示最近 %d 条) ---\n", q.n, q.n < limit ? q.n : limit);
    for (i = (q.n > limit ? q.n - limit : 0); i < q.n; i++) {
        char copy[CMD_LINE_MAX], *f[24];
        int nf;

        snprintf(copy, sizeof(copy), "%s", q.lines[i]);
        nf = csv_split(copy, f, 24);
        if (nf < 18) continue;
        printf("%s | 温度:%6s℃%s (阈值 %s~%s) | 门:%s 风扇:%s 蜂鸣:%s | 报警:%s 状态:%s | %.6f,%.6f 定位:%s | 网络:%s%s\n",
               f[0], f[1], atoi(f[2]) ? "" : "(无效)", f[4], f[3],
               atoi(f[6]) ? "开" : "关", atoi(f[7]) ? "开" : "关", atoi(f[8]) ? "开" : "关",
               f[9], f[10], atof(f[11]), atof(f[12]), atoi(f[15]) ? "有效" : "无效",
               atoi(f[16]) ? "在线" : "离线", atoi(f[17]) ? " [离线记录]" : "");
    }
    q_free(&q);
}

/* 功能：执行 events 命令，列出最近 N 条告警与操作事件。
 * 参数：argc —— int，参数个数；argv —— char *[]，参数数组（argv[0] 为 "events"）。
 * 返回值：无（结果直接打印到标准输出）。
 * 核心逻辑：1) 首个非选项参数为条数（默认 15，必须为正整数）；
 *           2) --from/--to 归一化后交给 store_query 过滤；
 *           3) 回调收集命中行后只打印尾部 limit 条；
 *           4) 每行拆成 5 个字段，输出 时间 [级别] 来源 事件码 描述。
 * 注意事项：字段数不足 5 的行被跳过；QList 在所有返回路径上都调用 q_free。
 */
static void cmd_events(int argc, char **argv)
{
    int limit = 15, i;
    const char *of = cmd_arg_opt(argc, argv, 1, "--from");
    const char *ot = cmd_arg_opt(argc, argv, 1, "--to");
    char from[32] = "", to[32] = "";
    QList q;

    memset(&q, 0, sizeof(q));
    if (argc > 1 && argv[1][0] != '-') {
        int v;

        if (!parse_int_strict(argv[1], &v) || v <= 0) { printf("[错误] 条数必须为正整数\n"); return; }
        limit = v;
    }
    if (of && !time_arg_normalize(of, from, sizeof(from), 0)) { print_filter_opts_error("--from 时间格式错误"); return; }
    if (ot && !time_arg_normalize(ot, to, sizeof(to), 1)) { print_filter_opts_error("--to 时间格式错误"); return; }

    if (store_query("events", from, to, q_push, &q) < 0) { printf("[错误] 读取事件失败\n"); q_free(&q); return; }
    if (q.n == 0) { printf("没有符合条件的事件\n"); q_free(&q); return; }
    printf("\n--- 事件日志 (共 %d 条, 显示最近 %d 条) ---\n", q.n, q.n < limit ? q.n : limit);
    for (i = (q.n > limit ? q.n - limit : 0); i < q.n; i++) {
        char copy[CMD_LINE_MAX], *f[12];
        int nf;

        snprintf(copy, sizeof(copy), "%s", q.lines[i]);
        nf = csv_split(copy, f, 12);
        if (nf < 5) continue;
        printf("%s [%-5s] %-8s %-16s %s\n", f[0], f[1], f[2], f[3], f[4]);
    }
    q_free(&q);
}

/* =====================================================================
 * 导出
 * ===================================================================== */

/* 功能：执行 export 命令，把指定表导出成带 UTF-8 BOM 的 CSV。
 * 参数：argc —— int，参数个数；argv —— char *[]，参数数组（argv[0] 为 "export"）。
 * 返回值：无（结果直接打印到标准输出）。
 * 核心逻辑：1) argv[1] 为类型：records/events/all；
 *           2) argv[2]（非 "--" 开头）为输出路径；
 *           3) --from/--to 归一化后作为时间过滤；
 *           4) 未给路径时输出到 <数据目录>/exports/<类型>_<时间戳>.csv；
 *              all 类型输出到 <数据目录>/exports/all_<时间戳>/ 下的 2 个文件；
 *           5) 逐个调用 store_export 并回显行数，全部成功后再记一条事件。
 * 注意事项：all 类型需要先建目录，建不出来直接报错返回；
 *           导出文件中途失败立即停止，不继续导出后续类型。
 */
static void cmd_export(int argc, char **argv)
{
    const char *kind, *out_arg;
    const char *of = cmd_arg_opt(argc, argv, 1, "--from");
    const char *ot = cmd_arg_opt(argc, argv, 1, "--to");
    char from[32] = "", to[32] = "", ts[32], path[CMD_PATH_MAX], err[CMD_ERR_MAX];
    int total = 0, cnt;

    if (argc < 2) {
        printf("[错误] 用法: export <records|events|all> [输出路径] [--from 时间] [--to 时间]\n");
        return;
    }
    kind = argv[1];
    out_arg = (argc >= 3 && argv[2][0] != '-') ? argv[2] : NULL;
    if (of && !time_arg_normalize(of, from, sizeof(from), 0)) { printf("[错误] --from 时间格式错误\n"); return; }
    if (ot && !time_arg_normalize(ot, to, sizeof(to), 1)) { printf("[错误] --to 时间格式错误\n"); return; }
    fmt_compact_time(time(NULL), ts, sizeof(ts));

    if (!strcmp(kind, "all")) {
        static const char *kinds[2] = { "records", "events" };
        char dir[CMD_PATH_MAX], base[CMD_PATH_MAX];
        int i;

        if (out_arg) {
            snprintf(dir, sizeof(dir), "%s", out_arg);
        } else {
            store_path_of("exports", base, sizeof(base));
            snprintf(dir, sizeof(dir), "%s/all_%s", base, ts);
        }
        if (!ensure_dir(dir)) { printf("[错误] 无法创建导出目录: %s\n", dir); return; }
        for (i = 0; i < 2; i++) {
            snprintf(path, sizeof(path), "%s/%s.csv", dir, kinds[i]);
            cnt = store_export(kinds[i], path, from, to, err, sizeof(err));
            if (cnt < 0) { printf("[导出失败] %s: %s\n", kinds[i], err); return; }
            printf("[导出] %-8s -> %s (%d 行)\n", kinds[i], path, cnt);
            total += cnt;
        }
        printf("[导出完成] 共 %d 行, 目录: %s\n", total, dir);
        store_event("INFO", "EXPORT", "EXPORT_ALL", "目录=%s 行数=%d", dir, total);
        return;
    }
    if (strcmp(kind, "records") && strcmp(kind, "events")) {
        printf("[错误] 未知导出类型: %s (可选 records/events/all)\n", kind);
        return;
    }
    if (out_arg) {
        snprintf(path, sizeof(path), "%s", out_arg);
    } else {
        char base[CMD_PATH_MAX];

        store_path_of("exports", base, sizeof(base));
        snprintf(path, sizeof(path), "%s/%s_%s.csv", base, kind, ts);
    }
    cnt = store_export(kind, path, from, to, err, sizeof(err));
    if (cnt < 0) { printf("[导出失败] %s\n", err); return; }
    printf("[导出完成] %s -> %s (共 %d 行数据, UTF-8 带 BOM, 可直接用 Excel 打开)\n", kind, path, cnt);
    store_event("INFO", "EXPORT", "EXPORT", "类型=%s 文件=%s 行数=%d", kind, path, cnt);
}

/* =====================================================================
 * 本地温度阈值设置
 * ===================================================================== */

/* 功能：本地设置温度上下限（单位 ℃，保存到 settings.txt 并立即生效）。
 * 参数：argc —— int，参数个数；argv —— char *[]，argv[1]=上限，argv[2]=下限。
 * 返回值：无（结果直接打印到标准输出）。
 * 核心逻辑：
 *   1) 参数不足时打印用法并返回；
 *   2) temp_parse 解析上下限，格式非法直接报错；
 *   3) 校验 -40.00 <= 下限 < 上限 <= 100.00（1/100℃ 单位即 lo>=-4000、up<=10000）；
 *   4) 加锁更新 g_sys_status.temp_upper/temp_lower 并置 force_report=1；
 *   5) 取状态快照后用 store_settings_save 持久化（保留当前报警电话）；
 *   6) 打印并记 TEMP_SET_LOCAL 事件。
 * 注意事项：本命令只改终端本地阈值，不会向平台回送 0x0019；
 *           非法输入不改动任何状态；阈值越界判定与平台 0x8819 下发保持一致。
 */
static void cmd_th(int argc, char **argv)
{
    int up, lo;
    char us[16], ls[16];
    SysStatus s;

    if (argc < 3) {
        printf("用法: th <上限℃> <下限℃>   例如: th 38 -6\n");
        return;
    }
    if (!temp_parse(argv[1], &up) || !temp_parse(argv[2], &lo)) {
        printf("[错误] 温度格式不正确 (示例: 38 或 -6)\n");
        return;
    }
    if (!(up > lo) || up > 10000 || lo < -4000) {
        printf("[错误] 阈值非法: 需满足 -40.00 <= 下限 < 上限 <= 100.00 ℃\n");
        return;
    }
    GTMT_STATUS_LOCK();
    g_sys_status.temp_upper = up;
    g_sys_status.temp_lower = lo;
    g_sys_status.force_report = 1;
    GTMT_STATUS_UNLOCK();
    status_snapshot(&s);
    store_settings_save(up, lo, s.phone);
    temp_to_str(up, us, sizeof(us));
    temp_to_str(lo, ls, sizeof(ls));
    log_line("[设置] 温度上下限已改为: 下限 %s℃ ~ 上限 %s℃ (已保存并立即生效)", ls, us);
    store_event("INFO", "SETTING", "TEMP_SET_LOCAL", "本地设置阈值 %s~%s℃", ls, us);
}

/* =====================================================================
 * 历史轨迹上传
 * ===================================================================== */

/* 功能：执行 uppath 命令，提交历史轨迹补传任务。
 * 参数：argc —— int，参数个数；argv —— char *[]，参数数组（argv[0] 为 "uppath"）。
 * 返回值：无（结果直接打印到标准输出）。
 * 核心逻辑：1) 必须给出轨迹文件参数，未给参数时打印用法并返回；
 *           2) 含 '/' 或 '\\' 时视为完整路径，否则按文件名拼到数据目录；
 *           3) 文件不存在直接报错；4) upload_path_submit 提交，已有任务时提示稍后再试。
 * 注意事项：上传期间由网络线程暂停实时位置上报，命令行只负责提交与提示；
 *           路径缓冲 600 字节，超长路径会被截断。
 */
static void cmd_uppath(int argc, char **argv)
{
    char path[CMD_PATH_MAX];

    if (argc < 2) {
        printf("[错误] 用法: uppath <路径文件> (例: uppath /root/data/path01.txt 或 uppath path01.txt)\n");
        return;
    }
    if (strchr(argv[1], '/') || strchr(argv[1], '\\')) snprintf(path, sizeof(path), "%s", argv[1]);
    else store_path_of(argv[1], path, sizeof(path));
    if (!file_exists(path)) {
        printf("[错误] 历史路径文件不存在: %s\n", path);
        return;
    }
    if (upload_path_submit(path) != 0) {
        printf("[错误] 已有历史轨迹上传任务进行中，请稍后再试\n");
        return;
    }
    printf("[历史轨迹] 已提交上传任务: %s\n", path);
    printf("  说明: 上传期间暂停实时位置上报, 每个坐标点按 0x0200 位置汇报格式发送(定位状态 bit1=1), 完成后恢复\n");
    store_event("INFO", "UPPATH", "UPPATH_START", "开始上传 %s", path);
}

/* =====================================================================
 * 对外接口
 * ===================================================================== */

/* 功能：初始化命令行业务。
 * 参数：无。
 * 返回值：int —— 恒返回 0（命令行业务无启动期初始化动作）。
 * 核心逻辑：不再在数据目录下自动生成 history_path.txt，历史轨迹文件完全由
 *           用户自行准备并通过 uppath 命令指定读取。
 * 注意事项：保留该函数以兼容 main.c 的模块初始化表。
 */
int command_init(void)
{
    return 0;
}

/* 功能：解析并执行一行命令（不含换行符，允许空串与前后空格）。
 * 参数：line —— const char *，命令行文本；NULL 视为空行。
 * 返回值：int —— 0 执行完成；1 收到 quit/exit（调用者应结束命令行循环）。
 * 核心逻辑：1) 复制到本地缓冲后用 str_trim 去掉首尾空白与行尾 \r\n；
 *           2) 空行直接返回 0；3) cmd_tokenize 切分参数；
 *           4) 按命令名逐个 strcmp 分发，别名 status/record/event 一并支持；
 *           5) quit/exit 打印退出提示后返回 1，未知命令给出统一提示。
 * 注意事项：命令层无锁、无 I/O 阻塞，全部动作在主线程完成；
 *           单行超过 CMD_LINE_MAX 的部分被截断，不影响已解析出的命令。
 */
int command_execute(const char *line)
{
    char buf[CMD_LINE_MAX];
    char *args[CMD_ARG_MAX];
    int n;

    if (!line) return 0;
    snprintf(buf, sizeof(buf), "%s", line);
    str_trim(buf);
    if (!buf[0]) return 0;
    n = cmd_tokenize(buf, args, CMD_ARG_MAX);
    if (n == 0) return 0;

    if (!strcmp(args[0], "help") || !strcmp(args[0], "?")) command_print_help();
    else if (!strcmp(args[0], "info") || !strcmp(args[0], "status")) cmd_info();
    else if (!strcmp(args[0], "th") || !strcmp(args[0], "threshold")) cmd_th(n, args);
    else if (!strcmp(args[0], "uppath")) cmd_uppath(n, args);
    else if (!strcmp(args[0], "records") || !strcmp(args[0], "record")) cmd_records(n, args);
    else if (!strcmp(args[0], "events") || !strcmp(args[0], "event")) cmd_events(n, args);
    else if (!strcmp(args[0], "export")) cmd_export(n, args);
    else if (!strcmp(args[0], "quit") || !strcmp(args[0], "exit")) {
        printf("正在退出...\n");
        return 1;
    } else {
        printf("未知命令: %s (输入 help 查看命令列表)\n", args[0]);
    }
    return 0;
}

/* 功能：主线程命令行循环：打印启动抬头后逐行读取标准输入并执行命令。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：1) 输出程序名/版本、数据目录与平台地址、温度阈值与上报周期、操作提示；
 *           2) 记一条 APP_BOOT 事件，便于上位机看到本次启动；
 *           3) 循环条件为 app_is_running()；每行由 command_read_line() 读取，
 *              交给 command_execute()，返回 1（quit/exit）时跳出；
 *           4) 退出前记 APP_EXIT 事件并调用 app_request_exit()，通知各业务线程结束。
 * 注意事项：command_read_line() 用 poll + read 而不是 fgets()，使 SIGINT 后
 *           最多 200ms 退出；stdin 关闭（EOF）也走同一条退出路径。
 */
static int command_read_line(char *line, size_t sz)
{
    size_t n = 0;
    int overflow = 0;

    while (app_is_running()) {
        struct pollfd pfd;
        char ch;
        ssize_t r;
        int rc;

        pfd.fd = STDIN_FILENO;
        pfd.events = POLLIN;
        pfd.revents = 0;
        rc = poll(&pfd, 1, 200);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (rc == 0) continue;
        if (!(pfd.revents & (POLLIN | POLLHUP))) continue;

        r = read(STDIN_FILENO, &ch, 1);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        if (ch == '\n') {
            if (overflow) {
                overflow = 0;
                n = 0;
                continue;
            }
            line[n] = '\0';
            return (int)n;
        }
        if (ch == '\r') continue;
        if (n + 1 < sz) {
            line[n++] = ch;
        } else {
            overflow = 1;
        }
    }
    return -1;
}

void command_loop(void)
{
    char line[CMD_LINE_MAX];

    printf("\n============================================================\n");
    printf("  %s\n", APP_NAME);
    printf("  数据目录: %s   平台服务器: %s:%d\n", g_cfg.data_dir, g_cfg.server_ip, g_cfg.server_port);
    printf("  温度阈值: %d.%02d ~ %d.%02d ℃   上报周期: %ds   心跳: %ds\n",
           g_cfg.temp_lower / 100, abs(g_cfg.temp_lower % 100),
           g_cfg.temp_upper / 100, abs(g_cfg.temp_upper % 100),
           g_cfg.report_interval, g_cfg.heartbeat_interval);
    printf("  输入 help 查看命令; 输入 quit 退出\n");
    printf("============================================================\n");
    store_event("INFO", "APP", "APP_BOOT", "主程序启动, 平台 %s:%d", g_cfg.server_ip, g_cfg.server_port);

    while (app_is_running()) {
        if (command_read_line(line, sizeof(line)) < 0) break;
        if (command_execute(line) == 1) break;
    }

    /* 退出顺序必须先通知业务线程停止，再写退出事件：
     * 1) 先 app_request_exit()，保证 sensor/upload/alarm 等线程尽快退出循环，
     *    不再继续争抢 g_store_lock；
     * 2) APP_EXIT 用 store_event_nosync() 写，不做 fsync，避免共享挂载上
     *    退出事件刷盘长时间阻塞，导致程序卡在"正在退出..."无法返回 shell。 */
    app_request_exit();
    store_event_nosync("INFO", "APP", "APP_EXIT", "主程序退出");
}

/* 功能：退出信号处理入口，把 SIGINT/SIGTERM 转成退出请求。
 * 参数：signum —— int，信号编号（未使用）。
 * 返回值：无。
 * 核心逻辑：只调用 app_request_exit() 把运行标志原子地清零。
 * 注意事项：信号处理上下文必须可重入且异步信号安全，因此这里不打印、不写文件、
 *           不调用任何非 async-signal-safe 的库函数；转义成读操作即可让阻塞的
 *           fgets 在下一轮循环条件处退出。
 */
void command_on_signal(int signum)
{
    (void)signum;
    app_request_exit();
}
