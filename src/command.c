/* command.c - 业务层：命令行交互
 *
 * 在主线程执行（不占独立线程）：逐行读取标准输入 -> 切分参数 -> 分发命令。
 * 支持的命令：help/?、info/status、uppath、sample、batch、records/record、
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
/* 样品表读取上限：命令行一次最多列出的样品条数。 */
#define CMD_SAMPLE_MAX      512
/* 批次表读取上限：命令行一次最多列出的批次条数。 */
#define CMD_BATCH_MAX       128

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
 *       name  —— const char *，选项名，例如 "--batch"。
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

/* 功能：提取位置参数，跳过 "--选项 值" 对。
 * 参数：argc  —— int，参数个数；
 *       argv  —— char *[]，参数数组；
 *       start —— int，从该下标开始扫描；
 *       out   —— char *[]，输出位置参数指针数组；
 *       max   —— int，out 的最大容量。
 * 返回值：int —— 收集到的位置参数个数。
 * 核心逻辑：遇到以 "--" 开头的参数时把下标额外加一（连带跳过它的取值），
 *           其余参数依次写入 out。
 * 注意事项：假设选项值不缺失；超出 max 后停止收集，多余参数被丢弃。
 */
static int cmd_collect_positionals(int argc, char **argv, int start, char **out, int max)
{
    int i, n = 0;

    for (i = start; i < argc && n < max; i++) {
        if (argv[i][0] == '-' && argv[i][1] == '-') { i++; continue; }
        out[n++] = argv[i];
    }
    return n;
}

/* 功能：把存储层的英文状态码翻译成中文显示文案。
 * 参数：st —— const char *，状态码（REGISTERED/IN_TRANSIT/DELIVERED/ACTIVE/CLOSED）。
 * 返回值：const char * —— 中文文案；未知状态码原样返回输入指针。
 * 核心逻辑：逐项 strcmp 匹配，命中即返回静态字面量。
 * 注意事项：返回的字符串常量不可修改；传入 NULL 会崩溃，调用者需保证非空。
 */
static const char *status_cn(const char *st)
{
    if (!strcmp(st, "REGISTERED")) return "已登记";
    if (!strcmp(st, "IN_TRANSIT")) return "运输中";
    if (!strcmp(st, "DELIVERED")) return "已交付";
    if (!strcmp(st, "ACTIVE")) return "进行中";
    if (!strcmp(st, "CLOSED")) return "已结束";
    return st;
}

/* =====================================================================
 * 帮助
 * ===================================================================== */

/* 功能：打印完整的命令帮助清单。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：一次 printf 输出分段帮助文本（基础/样品/批次/记录导出三组），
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
"  info                             查看传感器/执行器/网络/批次/上报统计\n"
"  th <上限> <下限>                 本地设置温度上下限(℃), 例: th 38 -6 (保存并立即生效)\n"
"  uppath [路径文件]                上传历史轨迹坐标(默认 data/history_path.txt; 可只写文件名)\n"
"  quit | exit                      退出程序\n"
" [样品信息登记]\n"
"  sample add <编号> <类型> <采样地点> [--batch 批次] [--min 下限] [--max 上限]\n"
"             [--at \"YYYY-MM-DD HH:MM:SS\"] [--op 操作员] [--remark 备注]\n"
"            类型: 岩芯 | 冻土 | 油气藏流体; 省略 --batch 时自动归入当前进行中批次\n"
"  sample list [--batch 批次]       样品列表\n"
"  sample show <编号>               样品详情\n"
"  sample del <编号>                删除(仅限“已登记”状态)\n"
" [运输批次管理]\n"
"  batch start <批次号> <路线/目的地> [--vehicle 车牌] [--op 押运员]\n"
"             [--min 下限] [--max 上限]\n"
"  batch end [批次号]               结束批次(省略则结束当前进行中批次), 样品自动置为已交付\n"
"  batch list                       批次列表\n"
"  batch show <批次号>              批次详情\n"
" [记录 / 查询 / 导出]\n"
"  records [条数] [--batch 批次] [--from 时间] [--to 时间]     历史运输记录(默认最近10条)\n"
"  events  [条数] [--from 时间] [--to 时间]                    告警与操作事件\n"
"  export <records|events|samples|batches|all> [输出路径] [--from 时间] [--to 时间] [--batch 批次]\n"
"            时间格式: YYYY-MM-DD 或 \"YYYY-MM-DD HH:MM:SS\"\n"
"            默认输出: data/exports/<类型>_<时间戳>.csv\n"
"===================================================\n\n");
}

/* =====================================================================
 * info
 * ===================================================================== */

/* 功能：打印终端运行状态总览（温度/箱门/风扇/报警/定位/网络/收发/批次/样品/轨迹/电话）。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：1) status_snapshot() 取共享状态一致快照，温度阈值与当前温度转字符串；
 *           2) 统计样品各状态件数与历史批次数，再查历史轨迹补传进度；
 *           3) 按固定格式逐行输出，格式与原实现逐字一致。
 * 注意事项：状态只经快照读取，避免 printf 序列期间被其它线程改写；
 *           样品/批次大数组必须为 static，否则 512 条会撑爆主线程栈。
 */
static void cmd_info(void)
{
    SysStatus s;
    char tstr[16] = "--", up[16], lo[16], tbuf[32];
    static Sample samples[CMD_SAMPLE_MAX];
    static Batch batches[CMD_BATCH_MAX];
    int ns, nb, i, reg = 0, tr = 0, dl = 0;
    int path_active = 0, path_sent = 0, path_done = 0;

    status_snapshot(&s);
    fmt_local_time(time(NULL), tbuf, sizeof(tbuf));
    if (s.temp_valid) temp_to_str(s.temp_centi, tstr, sizeof(tstr));
    temp_to_str(s.temp_upper, up, sizeof(up));
    temp_to_str(s.temp_lower, lo, sizeof(lo));

    ns = store_sample_list(samples, CMD_SAMPLE_MAX, NULL);
    for (i = 0; i < ns; i++) {
        if (!strcmp(samples[i].status, "REGISTERED")) reg++;
        else if (!strcmp(samples[i].status, "IN_TRANSIT")) tr++;
        else if (!strcmp(samples[i].status, "DELIVERED")) dl++;
    }
    nb = store_batch_list(batches, CMD_BATCH_MAX);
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
    printf(" 批次  : %s%s%s\n",
           (s.active_batch[0] && strcmp(s.active_batch, "-")) ? s.active_batch : "无进行中批次",
           (s.batch_route[0] && strcmp(s.batch_route, "-")) ? " / " : "",
           (s.batch_route[0] && strcmp(s.batch_route, "-")) ? s.batch_route : "");
    printf(" 样品  : 共 %d 件 (已登记 %d / 运输中 %d / 已交付 %d)   历史批次 %d 个\n", ns, reg, tr, dl, nb);
    if (path_active) printf(" 历史轨迹: 上传中, 已发送 %d 点\n", path_sent);
    else printf(" 历史轨迹: 空闲%s\n", path_done ? " (上次任务已完成)" : "");
    printf(" 报警电话: %s\n", s.phone);
    printf("============================================\n\n");
}

/* =====================================================================
 * 样品管理
 * ===================================================================== */

/* 功能：打印单个样品的详细信息（多行字段展示）。
 * 参数：s —— const Sample *，样品记录指针，不能为 NULL。
 * 返回值：无。
 * 核心逻辑：先把温区上下限转成两位小数的温度字符串，再一次性 printf 输出
 *           编号/类型/地点/时间/批次/温区/状态(中文)/登记人/备注；
 *           登记人与备注为空时用 "-" 占位。
 * 注意事项：只读输出，不修改记录内容。
 */
static void print_sample_detail(const Sample *s)
{
    char tmin[16], tmax[16];

    temp_to_str(s->temp_min, tmin, sizeof(tmin));
    temp_to_str(s->temp_max, tmax, sizeof(tmax));
    printf(" 样品编号: %s\n 样品类型: %s\n 采样地点: %s\n 采样时间: %s\n 所属批次: %s\n 要求温区: %s ~ %s ℃\n 状态    : %s (%s)\n 登记人  : %s\n 备注    : %s\n",
           s->id, s->type, s->site, s->collected_at, s->batch, tmin, tmax,
           s->status, status_cn(s->status), s->oper[0] ? s->oper : "-", s->remark[0] ? s->remark : "-");
}

/* 功能：执行 sample 子命令（add / list / show / del）。
 * 参数：argc —— int，参数个数；argv —— char *[]，参数数组（argv[0] 为 "sample"）。
 * 返回值：无（结果直接打印到标准输出）。
 * 核心逻辑：
 *   add  —— 取 3 个位置参数（编号/类型/地点）与 --batch/--min/--max/--at/--op/
 *           --remark 选项；所属批次优先级为 --batch > 快照中的进行中批次 > "-"；
 *           温区默认值优先级为批次计划温区 > 终端当前阈值，随后被 --min/--max 覆盖；
 *           登记成功后回读记录打印实际入库字段，并提示温区与终端阈值不一致；
 *   list —— 支持 --batch 过滤，按固定列宽输出表格与总数；
 *   show —— 按编号查详情；del —— 删除（仅“已登记”状态，由存储层判定）。
 * 注意事项：所有输入字段先 snprintf 限长再 sanitize_csv 净化，避免破坏 CSV 结构；
 *           失败原因统一由存储层写入 err 后打印，命令行不做二次校验。
 */
static void cmd_sample(int argc, char **argv)
{
    if (argc < 2) { printf("用法: sample add|list|show|del ... (详见 help)\n"); return; }
    if (!strcmp(argv[1], "add")) {
        char *pos[8];
        int np = cmd_collect_positionals(argc, argv, 2, pos, 8);
        const char *ob, *omin, *omax, *oat, *oop, *orem;
        Sample s;
        char err[CMD_ERR_MAX], active_batch[BATCH_ID_LEN] = "";
        Batch b;
        SysStatus st;

        if (np < 3) {
            printf("[错误] 用法: sample add <编号> <类型> <采样地点> [--batch 批次] [--min 下限] [--max 上限] ...\n");
            return;
        }
        memset(&s, 0, sizeof(s));
        status_snapshot(&st);
        if (strcmp(st.active_batch, "-") != 0 && st.active_batch[0])
            snprintf(active_batch, sizeof(active_batch), "%s", st.active_batch);

        ob = cmd_arg_opt(argc, argv, 2, "--batch");
        omin = cmd_arg_opt(argc, argv, 2, "--min");
        omax = cmd_arg_opt(argc, argv, 2, "--max");
        oat = cmd_arg_opt(argc, argv, 2, "--at");
        oop = cmd_arg_opt(argc, argv, 2, "--op");
        orem = cmd_arg_opt(argc, argv, 2, "--remark");

        snprintf(s.id, sizeof(s.id), "%s", pos[0]);
        snprintf(s.type, sizeof(s.type), "%s", pos[1]);
        snprintf(s.site, sizeof(s.site), "%s", pos[2]);
        sanitize_csv(s.id); sanitize_csv(s.type); sanitize_csv(s.site);

        if (ob) snprintf(s.batch, sizeof(s.batch), "%s", ob);
        else if (active_batch[0]) snprintf(s.batch, sizeof(s.batch), "%s", active_batch);
        else snprintf(s.batch, sizeof(s.batch), "-");
        sanitize_csv(s.batch);

        /* 温区默认: 批次计划温区(若批次存在) -> 否则终端当前阈值 */
        if (s.batch[0] && strcmp(s.batch, "-") && store_batch_get(s.batch, &b)) {
            s.temp_min = b.temp_min;
            s.temp_max = b.temp_max;
        } else {
            s.temp_min = st.temp_lower;
            s.temp_max = st.temp_upper;
        }
        if (omin && !temp_parse(omin, &s.temp_min)) { printf("[错误] --min 温度格式不正确: %s\n", omin); return; }
        if (omax && !temp_parse(omax, &s.temp_max)) { printf("[错误] --max 温度格式不正确: %s\n", omax); return; }
        if (oat) {
            char nbuf[32];

            if (!time_arg_normalize(oat, nbuf, sizeof(nbuf), 0)) {
                printf("[错误] --at 时间格式应为 \"YYYY-MM-DD HH:MM:SS\"\n");
                return;
            }
            snprintf(s.collected_at, sizeof(s.collected_at), "%s", nbuf);
        }
        if (oop) { snprintf(s.oper, sizeof(s.oper), "%s", oop); sanitize_csv(s.oper); }
        if (orem) { snprintf(s.remark, sizeof(s.remark), "%s", orem); sanitize_csv(s.remark); }

        if (!store_sample_add(&s, err, sizeof(err))) {
            printf("[登记失败] %s\n", err);
            return;
        }
        {
            Sample saved;

            store_sample_get(s.id, &saved);
            printf("[登记成功] 样品 %s (%s) 已登记, 批次=%s, 状态=%s, 要求温区 %.2f~%.2f℃\n",
                   saved.id, saved.type, saved.batch, status_cn(saved.status),
                   saved.temp_min / 100.0, saved.temp_max / 100.0);
            store_event("INFO", "SAMPLE", "SAMPLE_ADD", "登记样品 %s 类型=%s 批次=%s 温区=%d~%d",
                        saved.id, saved.type, saved.batch, saved.temp_min, saved.temp_max);
        }
        if (s.temp_max > 0 && (s.temp_max != st.temp_upper || s.temp_min != st.temp_lower)) {
            printf("  [提示] 样品要求温区与终端当前报警阈值(%d.%02d~%d.%02d℃)不同, 如需按样品温区报警请平台下发 0x8819\n",
                   st.temp_lower / 100, abs(st.temp_lower % 100), st.temp_upper / 100, abs(st.temp_upper % 100));
        }
    } else if (!strcmp(argv[1], "list")) {
        static Sample list[CMD_SAMPLE_MAX];
        const char *ob = cmd_arg_opt(argc, argv, 2, "--batch");
        int n = store_sample_list(list, CMD_SAMPLE_MAX, ob), i;

        if (n <= 0) { printf("暂无样品记录%s%s\n", ob ? ", 批次 " : "", ob ? ob : ""); return; }
        printf("\n%-14s %-12s %-14s %-13s %-11s %-20s %s\n",
               "样品编号", "类型", "所属批次", "要求温区(℃)", "状态", "采样时间", "采样地点");
        for (i = 0; i < n; i++) {
            char tmin[16], tmax[16], zone[32];

            temp_to_str(list[i].temp_min, tmin, sizeof(tmin));
            temp_to_str(list[i].temp_max, tmax, sizeof(tmax));
            snprintf(zone, sizeof(zone), "%s~%s", tmin, tmax);
            printf("%-14s %-12s %-14s %-13s %-8s(%s) %-20s %s\n",
                   list[i].id, list[i].type, list[i].batch, zone,
                   list[i].status, status_cn(list[i].status), list[i].collected_at, list[i].site);
        }
        printf("共 %d 件样品\n", n);
    } else if (!strcmp(argv[1], "show")) {
        Sample s;

        if (argc < 3) { printf("用法: sample show <编号>\n"); return; }
        if (!store_sample_get(argv[2], &s)) { printf("[错误] 样品不存在: %s\n", argv[2]); return; }
        print_sample_detail(&s);
    } else if (!strcmp(argv[1], "del")) {
        char err[CMD_ERR_MAX];

        if (argc < 3) { printf("用法: sample del <编号>\n"); return; }
        if (!store_sample_remove(argv[2], err, sizeof(err))) { printf("[删除失败] %s\n", err); return; }
        printf("[已删除] 样品 %s\n", argv[2]);
        store_event("INFO", "SAMPLE", "SAMPLE_DEL", "删除样品 %s", argv[2]);
    } else {
        printf("未知 sample 子命令: %s (add|list|show|del)\n", argv[1]);
    }
}

/* =====================================================================
 * 批次管理
 * ===================================================================== */

/* 功能：打印单个运输批次的详细信息（多行字段展示）。
 * 参数：b —— const Batch *，批次记录指针，不能为 NULL。
 * 返回值：无。
 * 核心逻辑：先把计划温区上下限转成温度字符串，再一次性 printf 输出
 *           批次号(中文状态)/路线/车辆/押运员/计划温区/起止时间/样品数；
 *           车辆、押运员、结束时间为空时用 "-" 占位。
 * 注意事项：只读输出，不修改记录内容。
 */
static void print_batch_detail(const Batch *b)
{
    char tmin[16], tmax[16];

    temp_to_str(b->temp_min, tmin, sizeof(tmin));
    temp_to_str(b->temp_max, tmax, sizeof(tmax));
    printf(" 批次号  : %s (%s)\n 路线    : %s\n 车辆    : %s\n 押运员  : %s\n 计划温区: %s ~ %s ℃\n 开始时间: %s\n 结束时间: %s\n 样品数  : %d\n",
           b->id, status_cn(b->status), b->route, b->vehicle[0] ? b->vehicle : "-",
           b->oper[0] ? b->oper : "-", tmin, tmax, b->start_time,
           b->end_time[0] ? b->end_time : "-", b->sample_count);
}

/* 功能：执行 batch 子命令（start / end / list / show）。
 * 参数：argc —— int，参数个数；argv —— char *[]，参数数组（argv[0] 为 "batch"）。
 * 返回值：无（结果直接打印到标准输出）。
 * 核心逻辑：
 *   start —— 取批次号与路线两个位置参数及 --vehicle/--op/--min/--max 选项；
 *            计划温区默认取终端当前阈值；存储层开启成功后把批次号/路线写入
 *            共享状态并置 force_report，便于网络线程立即补报；
 *   end   —— 省略批次号时结束当前进行中批次；成功后清空共享状态中的进行中批次；
 *   list  —— 按固定列宽输出批次表与总数；
 *   show  —— 按批次号查详情。
 * 注意事项：共享状态只通过 GTMT_STATUS_LOCK()/GTMT_STATUS_UNLOCK() 成对写入局部字段，
 *           不做整结构读取；失败原因统一由存储层写入 err 后打印。
 */
static void cmd_batch(int argc, char **argv)
{
    if (argc < 2) { printf("用法: batch start|end|list|show ... (详见 help)\n"); return; }
    if (!strcmp(argv[1], "start")) {
        char *pos[6];
        int np = cmd_collect_positionals(argc, argv, 2, pos, 6);
        Batch b;
        const char *oveh, *oop, *omin, *omax;
        char err[CMD_ERR_MAX];
        SysStatus st;

        if (np < 2) { printf("[错误] 用法: batch start <批次号> <路线/目的地> [--vehicle 车牌] [--op 押运员] [--min 下限] [--max 上限]\n"); return; }
        status_snapshot(&st);
        memset(&b, 0, sizeof(b));
        snprintf(b.id, sizeof(b.id), "%s", pos[0]); sanitize_csv(b.id);
        snprintf(b.route, sizeof(b.route), "%s", pos[1]); sanitize_csv(b.route);
        oveh = cmd_arg_opt(argc, argv, 2, "--vehicle");
        oop = cmd_arg_opt(argc, argv, 2, "--op");
        omin = cmd_arg_opt(argc, argv, 2, "--min");
        omax = cmd_arg_opt(argc, argv, 2, "--max");
        if (oveh) { snprintf(b.vehicle, sizeof(b.vehicle), "%s", oveh); sanitize_csv(b.vehicle); }
        if (oop) { snprintf(b.oper, sizeof(b.oper), "%s", oop); sanitize_csv(b.oper); }
        b.temp_min = st.temp_lower;
        b.temp_max = st.temp_upper;
        if (omin && !temp_parse(omin, &b.temp_min)) { printf("[错误] --min 温度格式不正确\n"); return; }
        if (omax && !temp_parse(omax, &b.temp_max)) { printf("[错误] --max 温度格式不正确\n"); return; }

        if (!store_batch_start(&b, err, sizeof(err))) { printf("[批次开启失败] %s\n", err); return; }
        GTMT_STATUS_LOCK();
        snprintf(g_sys_status.active_batch, sizeof(g_sys_status.active_batch), "%s", b.id);
        snprintf(g_sys_status.batch_route, sizeof(g_sys_status.batch_route), "%s", b.route);
        g_sys_status.force_report = 1;
        GTMT_STATUS_UNLOCK();
        /* store_batch_start 的入参是 const，开始时间由存储层内部填写，
         * 这里回读一次以显示真实的开始时间（原实现直接打印入参，该字段恒为空）。 */
        {
            Batch saved;

            if (store_batch_get(b.id, &saved)) {
                printf("[批次开始] %s 路线=%s 计划温区=%.2f~%.2f℃ 开始时间=%s\n",
                       saved.id, saved.route, saved.temp_min / 100.0, saved.temp_max / 100.0,
                       saved.start_time[0] ? saved.start_time : "-");
            } else {
                printf("[批次开始] %s 路线=%s 计划温区=%.2f~%.2f℃\n",
                       b.id, b.route, b.temp_min / 100.0, b.temp_max / 100.0);
            }
        }
        store_event("INFO", "BATCH", "BATCH_START", "批次 %s 开始, 路线=%s 温区=%d~%d",
                    b.id, b.route, b.temp_min, b.temp_max);
        if (b.temp_min != st.temp_lower || b.temp_max != st.temp_upper)
            printf("  [提示] 批次计划温区与终端当前报警阈值(%d.%02d~%d.%02d℃)不一致, 请平台下发 0x8819 同步阈值\n",
                   st.temp_lower / 100, abs(st.temp_lower % 100), st.temp_upper / 100, abs(st.temp_upper % 100));
    } else if (!strcmp(argv[1], "end")) {
        Batch ended;
        char err[CMD_ERR_MAX];
        const char *id = (argc >= 3) ? argv[2] : NULL;

        if (!store_batch_end(id, &ended, err, sizeof(err))) { printf("[批次结束失败] %s\n", err); return; }
        GTMT_STATUS_LOCK();
        if (strcmp(g_sys_status.active_batch, ended.id) == 0) {
            snprintf(g_sys_status.active_batch, sizeof(g_sys_status.active_batch), "-");
            snprintf(g_sys_status.batch_route, sizeof(g_sys_status.batch_route), "-");
        }
        g_sys_status.force_report = 1;
        GTMT_STATUS_UNLOCK();
        printf("[批次结束] %s 结束时间=%s, 该批次样品已置为“已交付”\n", ended.id,
               ended.end_time[0] ? ended.end_time : "-");
        store_event("INFO", "BATCH", "BATCH_END", "批次 %s 结束, 样品数=%d", ended.id, ended.sample_count);
    } else if (!strcmp(argv[1], "list")) {
        static Batch list[CMD_BATCH_MAX];
        int n = store_batch_list(list, CMD_BATCH_MAX), i;

        if (n <= 0) { printf("暂无运输批次\n"); return; }
        printf("\n%-16s %-10s %-26s %-14s %-19s %-19s %s\n",
               "批次号", "状态", "路线/目的地", "计划温区(℃)", "开始时间", "结束时间", "样品数");
        for (i = 0; i < n; i++) {
            char tmin[16], tmax[16], zone[32];

            temp_to_str(list[i].temp_min, tmin, sizeof(tmin));
            temp_to_str(list[i].temp_max, tmax, sizeof(tmax));
            snprintf(zone, sizeof(zone), "%s~%s", tmin, tmax);
            printf("%-16s %-6s(%s) %-26s %-14s %-19s %-19s %d\n",
                   list[i].id, list[i].status, status_cn(list[i].status), list[i].route, zone,
                   list[i].start_time, list[i].end_time[0] ? list[i].end_time : "-", list[i].sample_count);
        }
        printf("共 %d 个批次\n", n);
    } else if (!strcmp(argv[1], "show")) {
        Batch b;

        if (argc < 3) { printf("用法: batch show <批次号>\n"); return; }
        if (!store_batch_get(argv[2], &b)) { printf("[错误] 批次不存在: %s\n", argv[2]); return; }
        print_batch_detail(&b);
    } else {
        printf("未知 batch 子命令: %s (start|end|list|show)\n", argv[1]);
    }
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
 *           4) 每行再用 csv_split 拆成 19 个以上字段，按固定列顺序输出关键字段。
 * 注意事项：字段数不足 19 行被跳过（兼容历史数据格式变化）；
 *           QList 在所有返回路径上都必须 q_free，避免内存泄漏。
 */
static void cmd_records(int argc, char **argv)
{
    int limit = 10, i;
    const char *ob = cmd_arg_opt(argc, argv, 1, "--batch");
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

    if (store_query("records", from, to, ob, q_push, &q) < 0) { printf("[错误] 读取记录失败\n"); q_free(&q); return; }
    if (q.n == 0) { printf("没有符合条件的运输记录\n"); q_free(&q); return; }
    printf("\n--- 运输记录 (共 %d 条, 显示最近 %d 条) ---\n", q.n, q.n < limit ? q.n : limit);
    for (i = (q.n > limit ? q.n - limit : 0); i < q.n; i++) {
        char copy[CMD_LINE_MAX], *f[24];
        int nf;

        snprintf(copy, sizeof(copy), "%s", q.lines[i]);
        nf = csv_split(copy, f, 24);
        if (nf < 19) continue;
        printf("%s | 批次:%-12s | 温度:%6s℃%s (阈值 %s~%s) | 门:%s 风扇:%s 蜂鸣:%s | 报警:%s 状态:%s | %.6f,%.6f 定位:%s | 网络:%s%s\n",
               f[0], f[1], f[2], atoi(f[3]) ? "" : "(无效)", f[5], f[4],
               atoi(f[7]) ? "开" : "关", atoi(f[8]) ? "开" : "关", atoi(f[9]) ? "开" : "关",
               f[10], f[11], atof(f[12]), atof(f[13]), atoi(f[16]) ? "有效" : "无效",
               atoi(f[17]) ? "在线" : "离线", atoi(f[18]) ? " [离线记录]" : "");
    }
    q_free(&q);
}

/* 功能：执行 events 命令，列出最近 N 条告警与操作事件。
 * 参数：argc —— int，参数个数；argv —— char *[]，参数数组（argv[0] 为 "events"）。
 * 返回值：无（结果直接打印到标准输出）。
 * 核心逻辑：1) 首个非选项参数为条数（默认 15，必须为正整数）；
 *           2) --from/--to 归一化后交给 store_query 过滤（事件不做批次过滤）；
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

    if (store_query("events", from, to, NULL, q_push, &q) < 0) { printf("[错误] 读取事件失败\n"); q_free(&q); return; }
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
 * 核心逻辑：1) argv[1] 为类型：records/events/samples/batches/all；
 *           2) argv[2]（非 "--" 开头）为输出路径；
 *           3) --from/--to 归一化后作为时间过滤，--batch 作为批次过滤；
 *           4) 未给路径时输出到 <数据目录>/exports/<类型>_<时间戳>.csv；
 *              all 类型输出到 <数据目录>/exports/all_<时间戳>/ 下的 4 个文件；
 *           5) 逐个调用 store_export 并回显行数，全部成功后再记一条事件。
 * 注意事项：all 类型需要先建目录，建不出来直接报错返回；
 *           导出文件中途失败立即停止，不继续导出后续类型。
 */
static void cmd_export(int argc, char **argv)
{
    const char *kind, *out_arg;
    const char *of = cmd_arg_opt(argc, argv, 1, "--from");
    const char *ot = cmd_arg_opt(argc, argv, 1, "--to");
    const char *ob = cmd_arg_opt(argc, argv, 1, "--batch");
    char from[32] = "", to[32] = "", ts[32], path[CMD_PATH_MAX], err[CMD_ERR_MAX];
    int total = 0, cnt;

    if (argc < 2) {
        printf("[错误] 用法: export <records|events|samples|batches|all> [输出路径] [--from 时间] [--to 时间] [--batch 批次]\n");
        return;
    }
    kind = argv[1];
    out_arg = (argc >= 3 && argv[2][0] != '-') ? argv[2] : NULL;
    if (of && !time_arg_normalize(of, from, sizeof(from), 0)) { printf("[错误] --from 时间格式错误\n"); return; }
    if (ot && !time_arg_normalize(ot, to, sizeof(to), 1)) { printf("[错误] --to 时间格式错误\n"); return; }
    fmt_compact_time(time(NULL), ts, sizeof(ts));

    if (!strcmp(kind, "all")) {
        static const char *kinds[4] = { "records", "events", "samples", "batches" };
        char dir[CMD_PATH_MAX], base[CMD_PATH_MAX];
        int i;

        if (out_arg) {
            snprintf(dir, sizeof(dir), "%s", out_arg);
        } else {
            store_path_of("exports", base, sizeof(base));
            snprintf(dir, sizeof(dir), "%s/all_%s", base, ts);
        }
        if (!ensure_dir(dir)) { printf("[错误] 无法创建导出目录: %s\n", dir); return; }
        for (i = 0; i < 4; i++) {
            snprintf(path, sizeof(path), "%s/%s.csv", dir, kinds[i]);
            cnt = store_export(kinds[i], path, from, to, ob, err, sizeof(err));
            if (cnt < 0) { printf("[导出失败] %s: %s\n", kinds[i], err); return; }
            printf("[导出] %-8s -> %s (%d 行)\n", kinds[i], path, cnt);
            total += cnt;
        }
        printf("[导出完成] 共 %d 行, 目录: %s\n", total, dir);
        store_event("INFO", "EXPORT", "EXPORT_ALL", "目录=%s 行数=%d", dir, total);
        return;
    }
    if (strcmp(kind, "records") && strcmp(kind, "events") && strcmp(kind, "samples") && strcmp(kind, "batches")) {
        printf("[错误] 未知导出类型: %s (可选 records/events/samples/batches/all)\n", kind);
        return;
    }
    if (out_arg) {
        snprintf(path, sizeof(path), "%s", out_arg);
    } else {
        char base[CMD_PATH_MAX];

        store_path_of("exports", base, sizeof(base));
        snprintf(path, sizeof(path), "%s/%s_%s.csv", base, kind, ts);
    }
    cnt = store_export(kind, path, from, to, ob, err, sizeof(err));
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
 * 核心逻辑：1) 未给参数时取默认历史轨迹文件（数据目录下 UPLOAD_HISTORY_PATH，
 *              由 upload_default_history_path() 拼出）；
 *           2) 给了参数：含 '/' 或 '\\' 时视为完整路径，否则按文件名拼到数据目录；
 *           3) 文件不存在直接报错；4) upload_path_submit 提交，已有任务时提示稍后再试。
 * 注意事项：上传期间由网络线程暂停实时位置上报，命令行只负责提交与提示；
 *           路径缓冲 600 字节，超长路径会被截断。
 */
static void cmd_uppath(int argc, char **argv)
{
    char path[CMD_PATH_MAX];

    if (argc >= 2) {
        if (strchr(argv[1], '/') || strchr(argv[1], '\\')) snprintf(path, sizeof(path), "%s", argv[1]);
        else store_path_of(argv[1], path, sizeof(path));
    } else {
        upload_default_history_path(path, sizeof(path));
    }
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

/* 功能：初始化命令行业务：数据目录下不存在演示用历史轨迹文件时写出样例。
 * 参数：无。
 * 返回值：int —— 0 成功（已存在或写出成功）；-1 路径为空或写出失败。
 * 核心逻辑：先向 upload 模块要默认历史轨迹文件路径，再用 file_exists 判断，
 *           缺失时用 write_file_atomic 原子写入 UTF-8 样例坐标（日期 时间 经度 纬度 高程）。
 * 注意事项：样例内容与旧实现的 ensure_demo_files() 完全一致，供 uppath 直接试跑；
 *           已存在同名文件时不覆盖，避免抹掉现场采集的轨迹数据。
 */
int command_init(void)
{
    char path[CMD_PATH_MAX];
    static const char hist[] =
        "# 历史路径坐标样例: 日期 时间(北京时间) 经度 纬度 高程(m), 列顺序与 path01.txt 一致\n"
        "# 用于 uppath 命令: 逐点按 0x0200 格式补传历史轨迹; 仅接受 日期 时间 经度 纬度 [高程] 格式\n"
        "20261225 090000 114.516638 38.041671 68.5\n"
        "20261225 090010 114.518450 38.042210 69.2\n"
        "20261225 090020 114.520320 38.042760 70.0\n"
        "20261225 090030 114.522180 38.043310 70.8\n"
        "20261225 090040 114.524050 38.043870 71.5\n"
        "20261225 090050 114.525930 38.044430 72.3\n"
        "20261225 090100 114.527810 38.044980 73.1\n"
        "20261225 090110 114.529690 38.045530 74.0\n";

    upload_default_history_path(path, sizeof(path));
    if (!path[0]) return -1;
    if (!file_exists(path) && !write_file_atomic(path, hist)) return -1;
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
    else if (!strcmp(args[0], "sample")) cmd_sample(n, args);
    else if (!strcmp(args[0], "batch")) cmd_batch(n, args);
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
    printf("  %s v%s\n", APP_NAME, APP_VERSION);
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
