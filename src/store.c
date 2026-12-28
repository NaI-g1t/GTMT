/* store.c —— 本地持久化：样品 / 运输批次 / 运输记录 / 事件日志 / 离线帧队列 /
 *            运行期设置 / CSV 导出 / 运行态快照（status.json）
 *
 * 文件布局（全部位于 store_init() 指定的数据目录下）：
 *   samples.csv        样品表，10 列
 *   batches.csv        批次表，10 列
 *   records.csv        运输记录表，19 列
 *   events.csv         事件表，5 列
 *   offline_frames.txt 离线帧队列，每行一帧的十六进制文本，先进先出
 *   settings.txt       key=value 运行期参数（upper/lower/phone）
 *   status.json        运行态快照，供上位机管理台轮询
 *   exports/           导出目录（仅供人工使用，导出路径由调用者决定）
 *
 * 统一写入策略：
 *   1) 表文件以 UTF-8 BOM 开头，行尾 CRLF，与上位机 / 命令行工具约定一致；
 *   2) 整表改写走 "先写 <文件>.tmp，再 rename() 覆盖" 的原子替换；
 *   3) 追加写（records/events/离线队列）直接以 "ab" 打开追加并在关闭前 fsync。
 *
 * 并发约定：
 *   模块内部持有一把互斥锁 g_store_lock，所有"写"路径与"读进内存表"的路径
 *   都在锁内完成；只读的流式遍历（store_query/store_export）不加锁，因为
 *   写路径要么是行尾追加，要么是 .tmp + rename 原子替换，读者不可能看到半张表。
 *   持锁期间除了 log_line() 之外不做任何耗时或阻塞操作。
 *   本模块不访问 g_sys_status，也不碰 g_status_mutex，因此不存在与业务层
 *   的锁嵌套顺序问题。
 */
#include "store.h"
#include "util.h"
#include "config.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* 固定文件名。 */
#define F_SAMPLES  "samples.csv"
#define F_BATCHES  "batches.csv"
#define F_RECORDS  "records.csv"
#define F_EVENTS   "events.csv"
#define F_OFFLINE  "offline_frames.txt"
#define F_SETTINGS "settings.txt"
#define F_STATUS   "status.json"

/* 表头。列顺序是与上位机 / 命令行解析的硬约定，禁止改动。 */
#define HDR_SAMPLES "sample_id,type,collection_site,collected_at,batch_id,temp_min_c,temp_max_c,status,operator,remark"
#define HDR_BATCHES "batch_id,route,vehicle,operator,temp_min_c,temp_max_c,start_time,end_time,status,sample_count"
#define HDR_RECORDS "time,batch_id,temp_c,temp_valid,temp_upper_c,temp_lower_c,temp_alarm,door_open,fan_on,buzzer_on,alarm_hex,status_hex,lat,lon,speed_kph,alt_m,gps_ok,net_ok,offline"
#define HDR_EVENTS  "time,level,source,event,detail"

/* 数据目录基址（不带结尾分隔符）。store_init() 之前为默认值，便于命令行
 * 早期只读访问（如 status.json 的路径拼接）也能拿到合法路径。 */
static char g_store_dir[256] = DEFAULT_STORE_DIR;

/* 保护全部文件操作的内部互斥锁。使用静态初始化，避免 store_init() /
 * store_deinit() 反复装载时对同一把锁重复 init/destroy。 */
static pthread_mutex_t g_store_lock = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------- 通用字段与 CSV 表 ------------------------- */

/* 功能：把 src 复制进 dst，并就地做 CSV 净化。
 * 参数：dst/sz —— 目标缓冲与长度；src —— 源字符串，可为 NULL。
 * 返回：无。
 * 逻辑：snprintf 截断复制（超长自动截断到 sz-1），随后 sanitize_csv() 把
 *       逗号换成中文逗号、换行换成空格，保证一个字段不会撑破列结构。
 * 注意：src 与 dst 重叠时结果未定义，调用者需保证两者不是同一块内存。 */
static void copy_field(char *dst, size_t sz, const char *src)
{
    if (!dst || sz == 0) return;
    if (!src) src = "";
    snprintf(dst, sz, "%s", src);
    sanitize_csv(dst);
}

/* 简易 CSV 表：一行表头 + 动态字符串行数组。 */
typedef struct {
    char  header[768];              /* 表头整行（不含 BOM 与换行） */
    char **rows;                    /* 数据行数组，每行是堆上的独立字符串 */
    int    n;                       /* 已用行数 */
    int    cap;                     /* 已分配容量（行数） */
} Csv;

/* 功能：释放整张表（逐行释放内容 + 释放行数组），并把结构体清零。
 * 参数：c —— 表指针。
 * 返回：无。
 * 逻辑：先逐行 free(rows[i])，再 free(rows)，最后 memset 复位；
 *       复位后表头为空串、行数为 0，可安全地被 csv_add() 复用。
 * 注意：c 可为空表（csv_load 失败后的状态），此时各指针为 NULL，free 无副作用。 */
static void csv_free(Csv *c)
{
    int i;
    for (i = 0; i < c->n; i++) free(c->rows[i]);
    free(c->rows);
    memset(c, 0, sizeof(*c));
}

/* 功能：向表尾追加一行（内部复制字符串）。
 * 参数：c —— 表指针；line —— 待追加的一整行文本（不含 CRLF）。
 * 返回：int —— 1 成功，0 内存不足。
 * 逻辑：容量不足时按 2 倍增长（首次 64 行）realloc，然后 strdup 一行。
 * 注意：追加失败时表保持原状；line 不会被就地修改。 */
static int csv_add(Csv *c, const char *line)
{
    char *dup;

    if (c->n >= c->cap) {
        int ncap = c->cap ? c->cap * 2 : 64;
        char **nr = (char **)realloc(c->rows, sizeof(char *) * ncap);
        if (!nr) return 0;
        c->rows = nr;
        c->cap = ncap;
    }
    dup = strdup(line);
    if (!dup) return 0;
    c->rows[c->n++] = dup;
    return 1;
}

/* 功能：把磁盘上的 CSV 表整体读入内存。
 * 参数：path —— 完整文件路径；c —— 输出表（先清零）。
 * 返回：int —— 1 读取成功（文件不存在也返回 0），0 打不开文件。
 * 逻辑：以二进制方式逐行读取；第一行作为表头，其余非空行进入行数组；
 *       read_line_strip() 负责去掉行尾 CRLF 并跳过 UTF-8 BOM。
 * 注意：文件不存在时返回 0 且表被清空，调用者据此判断"表文件缺失"；
 *       单行超过 1024 字节会被拆成多行，与字段长度约定不符时请检查数据来源。 */
static int csv_load(const char *path, Csv *c)
{
    FILE *fp;
    char buf[1024];
    int first = 1, have_header = 0;

    memset(c, 0, sizeof(*c));
    fp = fopen(path, "rb");
    if (!fp) return 0;
    while (read_line_strip(fp, buf, sizeof(buf), &first)) {
        if (buf[0] == '\0') continue;
        if (!have_header) {
            snprintf(c->header, sizeof(c->header), "%s", buf);
            have_header = 1;
            continue;
        }
        csv_add(c, buf);
    }
    fclose(fp);
    return 1;
}

/* 功能：把整张表写回磁盘（原子替换）。
 * 参数：path —— 目标文件；c —— 源表。
 * 返回：int —— 1 成功，0 无法创建 .tmp 文件。
 * 逻辑：先写 "<path>.tmp"：UTF-8 BOM + 表头行 + 每个数据行，每行以 CRLF 结束；
 *       fflush 后 rename() 覆盖正式文件，断电时旧文件仍然完整。
 * 注意：表头为空串时只写 BOM 与数据行（新建空表会得到"仅 BOM"的文件），
 *       这是 csv_load 未取到表头时的既有行为。 */
static int csv_save(const char *path, const Csv *c)
{
    char tmp[600];
    FILE *fp;
    int i;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    fp = fopen(tmp, "wb");
    if (!fp) return 0;
    fwrite("\xEF\xBB\xBF", 1, 3, fp);
    if (c->header[0]) {
        fwrite(c->header, 1, strlen(c->header), fp);
        fwrite("\r\n", 1, 2, fp);
    }
    for (i = 0; i < c->n; i++) {
        fwrite(c->rows[i], 1, strlen(c->rows[i]), fp);
        fwrite("\r\n", 1, 2, fp);
    }
    fflush(fp);
    fclose(fp);
    rename(tmp, path);
    return 1;
}

/* 功能：按文件名装载表；文件缺失时返回清空后的表，便于"新建并追加"。
 * 参数：name —— 相对文件名；c —— 输出表。
 * 返回：int —— 1 文件存在并读入，0 文件不存在（表已清零）。
 * 逻辑：拼路径后调用 csv_load()，失败时显式 memset 保证表处于干净状态。
 * 注意：返回 0 时表头为空，随后 csv_save() 会写出没有表头的文件；正常流程
 *       中 store_init() 已建好带表头的空表，因此该分支只在文件被外部删除时出现。 */
static int csv_open_or_create(const char *name, Csv *c)
{
    char path[600];

    store_path_of(name, path, sizeof(path));
    if (!csv_load(path, c)) {
        memset(c, 0, sizeof(*c));
        return 0;
    }
    return 1;
}

/* ------------------------- 模块装载 ------------------------- */

/* 功能：初始化存储模块，创建数据目录（含 exports 子目录）与全部固定文件。
 * 参数：dir —— 数据目录，NULL 或空串时使用 DEFAULT_STORE_DIR。
 * 返回：int —— 0 成功，-1 失败（目录建不出来或表文件建不出来）。
 * 逻辑：1) 规范化目录名到 g_store_dir；
 *       2) ensure_dir 建主目录，再建 exports 子目录（失败不致命）；
 *       3) 逐个检查 4 张表文件，缺失时写出 BOM + 表头 + CRLF；
 *       4) 离线队列文件缺失时建空文件。
 * 注意：重复调用会重新指定数据目录并按需补建缺失文件，已有数据不受影响；
 *       目录名超过 255 字节会被截断；本函数在业务线程启动前调用，不加锁。 */
int store_init(const char *dir)
{
    FILE *fp;
    char path[600];
    char sub[600];
    size_t i;
    static const char *files[][2] = {
        {F_SAMPLES, HDR_SAMPLES}, {F_BATCHES, HDR_BATCHES},
        {F_RECORDS, HDR_RECORDS}, {F_EVENTS,  HDR_EVENTS}
    };

    copy_field(g_store_dir, sizeof(g_store_dir), (dir && *dir) ? dir : DEFAULT_STORE_DIR);
    if (!ensure_dir(g_store_dir)) return -1;
    snprintf(sub, sizeof(sub), "%s/exports", g_store_dir);
    ensure_dir(sub);

    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        store_path_of(files[i][0], path, sizeof(path));
        if (!file_exists(path)) {
            fp = fopen(path, "wb");
            if (!fp) return -1;
            fwrite("\xEF\xBB\xBF", 1, 3, fp);
            fwrite(files[i][1], 1, strlen(files[i][1]), fp);
            fwrite("\r\n", 1, 2, fp);
            fclose(fp);
        }
    }

    store_path_of(F_OFFLINE, path, sizeof(path));
    if (!file_exists(path)) {
        fp = fopen(path, "wb");
        if (fp) fclose(fp);
    }
    return 0;
}

/* 功能：复位存储模块基址。
 * 参数：无。
 * 返回：无。
 * 逻辑：把 g_store_dir 复位为默认目录名，使模块回到"未初始化"状态。
 * 注意：不销毁 g_store_lock —— 它由静态初始化获得，且退出阶段可能仍有线程
 *       在用；也不删除任何数据文件，磁盘内容原样保留供下次启动复用。 */
void store_deinit(void)
{
    copy_field(g_store_dir, sizeof(g_store_dir), DEFAULT_STORE_DIR);
}

/* 功能：在数据目录内拼出文件的完整路径。
 * 参数：name —— 相对文件名；out/sz —— 输出缓冲与长度。
 * 返回：无。
 * 逻辑：按 "<dir>/<name>" 直接 snprintf 拼接，不访问文件系统、不加锁。
 * 注意：out 为 NULL 或 sz 为 0 时直接返回；结果超长时被截断。 */
void store_path_of(const char *name, char *out, size_t sz)
{
    if (!out || sz == 0) return;
    snprintf(out, sz, "%s/%s", g_store_dir, name ? name : "");
}

/* 功能：向文件尾部追加一整行文本，并按调用要求决定是否立即刷盘。
 * 参数：path —— 目标文件；line —— 一整行内容（不含 CRLF）；
 *       sync —— 是否在关闭前调用 fsync：1 刷盘保证断电不丢，0 只 fflush/fclose。
 * 返回：int —— 1 成功，0 打不开文件。
 * 逻辑：以 "ab" 追加方式打开，写入内容 + CRLF，fflush 后按 sync 决定是否 fsync，
 *       最后 fclose。
 * 注意：调用者必须自己持有 g_store_lock（本函数是加锁后的内部原语）；
 *       退出阶段写 APP_EXIT 时 sync 传 0，避免共享挂载上 fsync 长时间阻塞
 *       导致程序无法返回 shell；写入失败（磁盘满等）不会回滚已写内容。 */
static int append_line(const char *path, const char *line, int sync)
{
    FILE *fp = fopen(path, "ab");

    if (!fp) return 0;
    fwrite(line, 1, strlen(line), fp);
    fwrite("\r\n", 1, 2, fp);
    fflush(fp);
    if (sync) fsync(fileno(fp));
    fclose(fp);
    return 1;
}

/* 功能：确保给定路径的父目录存在（用于导出到任意子目录）。
 * 参数：path —— 文件路径。
 * 返回：无。
 * 逻辑：复制一份路径，从第二个字符起逐个把 '/' 与 '\\' 临时改成 '\0'，
 *       对得到的前缀调用 ensure_dir()，再恢复分隔符继续扫描。
 * 注意：只创建目录，不校验最终文件是否可写；出错静默忽略（后续 fopen 会报错）。 */
static void ensure_parent_dir(const char *path)
{
    char tmp[600];
    char *p;

    snprintf(tmp, sizeof(tmp), "%s", path);
    for (p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
            if (*tmp) ensure_dir(tmp);
            *p = saved;
        }
    }
}

/* ------------------------- 运行期设置 ------------------------- */

/* 功能：读取 settings.txt 中的运行期阈值与电话号码。
 * 参数：upper/lower —— 输出温度阈值（1/100℃），传 NULL 表示不关心；
 *       phone/phone_sz —— 输出电话号码缓冲与长度，传 NULL 表示不关心。
 * 返回：int —— 位掩码：bit0 取到 upper，bit1 取到 lower，bit2 取到 phone；
 *               0 表示文件不存在 / 内容全无效。
 * 逻辑：逐行 str_trim 后跳过空行与 '#' 注释，按第一个 '=' 切成 key/value，
 *       仅识别 temp_upper_centi / temp_lower_centi / phone 三个键；
 *       整数用 parse_int_strict() 严格校验，格式非法则保持调用者原值。
 * 注意：返回值非 0 即代表"读到了有效设置"，与 store.h 的 1/0 语义兼容；
 *       保留位掩码是为了让调用者区分"只读到部分键"，`ret & 1` 之类写法仍有效。 */
int store_settings_load(int *upper, int *lower, char *phone, size_t phone_sz)
{
    char path[600], line[256];
    FILE *fp;
    int found = 0;

    store_path_of(F_SETTINGS, path, sizeof(path));
    pthread_mutex_lock(&g_store_lock);
    fp = fopen(path, "rb");
    if (!fp) {
        pthread_mutex_unlock(&g_store_lock);
        return 0;
    }
    while (fgets(line, sizeof(line), fp)) {
        char *eq;
        str_trim(line);
        if (line[0] == '#' || !line[0]) continue;
        eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        if (!strcmp(line, "temp_upper_centi") && upper) {
            if (parse_int_strict(eq + 1, upper)) found |= 1;
        } else if (!strcmp(line, "temp_lower_centi") && lower) {
            if (parse_int_strict(eq + 1, lower)) found |= 2;
        } else if (!strcmp(line, "phone") && phone) {
            snprintf(phone, phone_sz, "%s", eq + 1);
            found |= 4;
        }
    }
    fclose(fp);
    pthread_mutex_unlock(&g_store_lock);
    return found;
}

/* 功能：原子写入运行期设置（settings.txt）。
 * 参数：upper/lower —— 温度阈值，1/100℃；phone —— 电话号码，可为 NULL。
 * 返回：int —— 1 成功，0 写失败。
 * 逻辑：拼出"注释行 + 三个 key=value"的完整内容，交给 write_file_atomic()
 *       先写 .tmp 再改名，保证上位机下发的中途断电不会留下半截配置。
 * 注意：内容整体覆盖，文件中原有的其它键会被清掉；phone 为 NULL 时写成空值。 */
int store_settings_save(int upper, int lower, const char *phone)
{
    char path[600], buf[512];
    int ok;

    store_path_of(F_SETTINGS, path, sizeof(path));
    snprintf(buf, sizeof(buf),
             "# 终端运行参数(平台 0x8819 / 0x8813 下发后自动保存，重启后生效)\n"
             "temp_upper_centi=%d\ntemp_lower_centi=%d\nphone=%s\n",
             upper, lower, phone ? phone : "");
    pthread_mutex_lock(&g_store_lock);
    ok = write_file_atomic(path, buf);
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

/* ------------------------- 运行态快照 ------------------------- */

/* 功能：把 SysStatus 快照转义成 JSON 字符串安全的内容。
 * 参数：dst/sz —— 输出缓冲与长度；src —— 源字符串，可为 NULL。
 * 返回：无。
 * 逻辑：'"' 与 '\' 前加反斜杠；0x20 以下控制字符转成 \u00XX；其余原样拷贝。
 * 注意：结果超出 dst 长度时截断（不会破坏转义序列的完整性）。 */
static void json_escape(char *dst, size_t sz, const char *src)
{
    const unsigned char *p = (const unsigned char *)(src ? src : "");
    size_t o = 0;

    if (!dst || sz == 0) return;
    while (*p && o + 1 < sz) {
        unsigned char ch = *p++;
        if (ch == '"' || ch == '\\') {
            if (o + 2 >= sz) break;
            dst[o++] = '\\';
            dst[o++] = (char)ch;
        } else if (ch < 0x20) {
            if (o + 6 >= sz) break;
            snprintf(dst + o, sz - o, "\\u%04X", (unsigned)ch);
            o += 6;
        } else {
            dst[o++] = (char)ch;
        }
    }
    dst[o] = '\0';
}

/* 功能：写出运行态快照 status.json（供上位机管理台轮询）。
 * 参数：s —— 当前状态快照指针（调用者负责取一致快照，模块内部不读全局状态）。
 * 返回：无。
 * 逻辑：按固定字段名与顺序拼出 JSON：温度（无效时输出 null）、报警/执行器、
 *       定位、批次与电话、运行统计；字符串字段先做 JSON 转义；
 *       最后原子写入数据目录下的 status.json。
 * 注意：写失败只记一条日志，不影响主流程（文件被占用 / 磁盘满时上位机
 *       会读到上一版本快照，字段集合与原实现完全一致）。 */
void store_write_status(const SysStatus *s)
{
    char path[600];
    char tbuf[32], tj[32], buf[2048];
    char up[16], lo[16];
    char batch[128], route[192], phone[64];
    int ok;
    time_t now = time(NULL);

    fmt_local_time(now, tbuf, sizeof(tbuf));
    if (s->temp_valid) temp_to_str(s->temp_centi, tj, sizeof(tj));
    else snprintf(tj, sizeof(tj), "null");
    temp_to_str(s->temp_upper, up, sizeof(up));
    temp_to_str(s->temp_lower, lo, sizeof(lo));
    json_escape(batch, sizeof(batch), s->active_batch);
    json_escape(route, sizeof(route), s->batch_route);
    json_escape(phone, sizeof(phone), s->phone);

    snprintf(buf, sizeof(buf),
        "{\n"
        "  \"app\": \"%s\", \"version\": \"%s\",\n"
        "  \"time\": \"%s\",\n"
        "  \"temp_c\": %s, \"temp_valid\": %d, \"temp_upper_c\": %s, \"temp_lower_c\": %s,\n"
        "  \"temp_alarm\": %d, \"temp_high\": %d, \"temp_low\": %d,\n"
        "  \"door_open\": %d, \"fan_on\": %d, \"buzzer_on\": %d, \"alarm_active\": %d,\n"
        "  \"remote_door_alarm\": %d, \"local_door_alarm\": %d, \"work_status\": %d, \"fan_remote\": %d,\n"
        "  \"alarm_bits\": \"0x%08X\", \"status_bits\": \"0x%08X\",\n"
        "  \"gps_ok\": %d, \"lat\": %.6f, \"lon\": %.6f, \"alt_m\": %d, \"speed_kph\": %.1f,\n"
        "  \"sats\": %d, \"net_ok\": %d, \"mileage_dm\": %u,\n"
        "  \"active_batch\": \"%s\", \"batch_route\": \"%s\", \"phone\": \"%s\",\n"
        "  \"uploads_ok\": %u, \"uploads_queued\": %u, \"frames_tx\": %u, \"frames_rx\": %u, \"rx_errors\": %u\n"
        "}\n",
        APP_NAME, APP_VERSION, tbuf, tj, s->temp_valid, up, lo,
        s->temp_alarm, s->temp_high, s->temp_low,
        s->door_open, s->fan_on, s->buzzer_on, s->alarm_active,
        s->remote_door_alarm, s->local_door_alarm, s->work_status, s->fan_remote,
        (unsigned)s->alarm_bits, (unsigned)s->status_bits,
        s->gps_ok, s->lat, s->lon, s->alt_m, s->speed_kph,
        s->sats, s->net_ok, (unsigned)s->mileage_dm,
        batch, route, phone,
        (unsigned)s->uploads_ok, (unsigned)s->uploads_queued,
        (unsigned)s->frames_tx, (unsigned)s->frames_rx, (unsigned)s->rx_errors);
    store_path_of(F_STATUS, path, sizeof(path));
    pthread_mutex_lock(&g_store_lock);
    ok = write_file_atomic(path, buf);
    pthread_mutex_unlock(&g_store_lock);
    if (!ok) log_line("存储: 写入 %s 失败", path);
}

/* ------------------------- 运输记录 / 事件 ------------------------- */

/* 功能：追加一条运输记录到 records.csv。
 * 参数：s —— 当次采样快照；now —— 记录时间戳；offline —— 1 表示离线期间产生。
 * 返回：int —— 1 成功，0 写失败。
 * 逻辑：19 列固定顺序：time,batch_id,temp_c,temp_valid,temp_upper_c,
 *       temp_lower_c,temp_alarm,door_open,fan_on,buzzer_on,alarm_hex,status_hex,
 *       lat,lon,speed_kph,alt_m,gps_ok,net_ok,offline。
 *       温度无效时温度列写 "0.00"（保持 19 列不变形），lat/lon 保留 6 位小数、
 *       速度保留 1 位小数，与上位机解析格式一致。
 * 注意：列数变化会直接破坏上位机与命令行的解析，禁止增删列；
 *       记录以追加方式写入，不做去重。 */
int store_record_append(const SysStatus *s, time_t now, int offline)
{
    char path[600], tbuf[32], line[768];
    char temp[16], up[16], lo[16];
    int ok;

    if (s->temp_valid) temp_to_str(s->temp_centi, temp, sizeof(temp));
    else snprintf(temp, sizeof(temp), "0.00");
    temp_to_str(s->temp_upper, up, sizeof(up));
    temp_to_str(s->temp_lower, lo, sizeof(lo));
    fmt_local_time(now, tbuf, sizeof(tbuf));

    snprintf(line, sizeof(line),
        "%s,%s,%s,%d,%s,%s,%d,%d,%d,%d,0x%08X,0x%08X,%.6f,%.6f,%.1f,%d,%d,%d,%d",
        tbuf, s->active_batch, temp, s->temp_valid, up, lo,
        s->temp_alarm, s->door_open, s->fan_on, s->buzzer_on,
        (unsigned)s->alarm_bits, (unsigned)s->status_bits,
        s->lat, s->lon, s->speed_kph, s->alt_m,
        s->gps_ok, s->net_ok, offline);
    store_path_of(F_RECORDS, path, sizeof(path));
    pthread_mutex_lock(&g_store_lock);
    ok = append_line(path, line, 1);
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

/* 功能：追加一条事件日志到 events.csv。
 * 参数：level  —— 级别，INFO / WARN / ALARM；
 *       source —— 事件源模块名；
 *       event  —— 事件码；
 *       fmt    —— printf 风格描述格式串，后可接可变参数。
 * 返回：int —— 1 成功，0 写失败。
 * 逻辑：时间取当前系统时间，描述用 vsnprintf 展开后做 CSV 净化（逗号转中文
 *       逗号、换行转空格），拼成 5 列：time,level,source,event,detail。
 * 注意：detail 超过 511 字节被截断；level/source/event 由调用者保证不含
 *       逗号与换行（都是常量事件码，不做额外净化以保持与原实现一致）。 */
int store_event(const char *level, const char *source, const char *event,
                const char *fmt, ...)
{
    char path[600], tbuf[32], detail[512], line[768];
    va_list ap;
    time_t now = time(NULL);
    int ok;

    fmt_local_time(now, tbuf, sizeof(tbuf));
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    sanitize_csv(detail);
    snprintf(line, sizeof(line), "%s,%s,%s,%s,%s", tbuf, level, source, event, detail);
    store_path_of(F_EVENTS, path, sizeof(path));
    pthread_mutex_lock(&g_store_lock);
    ok = append_line(path, line, 1);
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

/* 功能：追加一条事件日志到 events.csv，但不调用 fsync。
 * 参数：level  —— 级别，INFO / WARN / ALARM；
 *       source —— 事件源模块名；
 *       event  —— 事件码；
 *       fmt    —— printf 风格描述格式串，后可接可变参数。
 * 返回：int —— 1 成功，0 写失败。
 * 逻辑：格式化与 store_event() 完全一致，唯一区别是 append_line() 的 sync 传 0。
 * 边界：用于退出阶段写 APP_EXIT；共享挂载上 fsync 可能长时间阻塞，导致主线程
 *       无法返回 shell，因此退出事件只做 fwrite/fflush/fclose，不强制刷盘。
 * 注意：该函数仍会持有 g_store_lock，极端情况下 fopen/fwrite/fclose 仍可能被
 *       文件系统拖住；但比 fsync 的不可中断等待概率低得多。 */
int store_event_nosync(const char *level, const char *source, const char *event,
                       const char *fmt, ...)
{
    char path[600], tbuf[32], detail[512], line[768];
    va_list ap;
    time_t now = time(NULL);
    int ok;

    fmt_local_time(now, tbuf, sizeof(tbuf));
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    sanitize_csv(detail);
    snprintf(line, sizeof(line), "%s,%s,%s,%s,%s", tbuf, level, source, event, detail);
    store_path_of(F_EVENTS, path, sizeof(path));
    pthread_mutex_lock(&g_store_lock);
    ok = append_line(path, line, 0);
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

/* ------------------------- 离线帧队列 ------------------------- */

/* 功能：统计离线队列文件中的帧数（不加锁的内部版本）。
 * 参数：无（文件路径由 g_store_dir 拼出）。
 * 返回：int —— 非空行数；文件不存在返回 0。
 * 逻辑：逐行 fgets，跳过以 '\n' / '\r' 开头的空行，其余行计数。
 * 注意：调用者必须持有 g_store_lock；单行超过 2399 字节会被拆行从而多计。 */
static int offline_count_locked(void)
{
    char path[600], line[2400];
    FILE *fp;
    int n = 0;

    store_path_of(F_OFFLINE, path, sizeof(path));
    fp = fopen(path, "rb");
    if (!fp) return 0;
    while (fgets(line, sizeof(line), fp)) {
        if (line[0] && line[0] != '\n' && line[0] != '\r') n++;
    }
    fclose(fp);
    return n;
}

/* 功能：查询离线队列当前缓存的帧数。
 * 参数：无。
 * 返回：int —— 帧数，文件缺失或为空时为 0。
 * 逻辑：加锁后调用 offline_count_locked()。
 * 注意：统计以行为单位，队列文件被外部改写时结果随之变化。 */
int store_offline_count(void)
{
    int n;

    pthread_mutex_lock(&g_store_lock);
    n = offline_count_locked();
    pthread_mutex_unlock(&g_store_lock);
    return n;
}

/* 功能：把一帧报文以十六进制文本追加到离线队列尾部。
 * 参数：frame —— 帧字节；n —— 字节数。
 * 返回：int —— 1 入队成功，0 队列已满（已达 g_cfg.offline_max）或写失败。
 * 逻辑：先转成大写十六进制文本（每字节 2 字符），加锁后统计当前帧数，
 *       未达上限才追加一行并 fsync。
 * 注意：n 为 0 直接拒绝；队列满时"拒绝入队"而非丢弃最旧帧，调用者据此
 *       决定是否记事件；单帧最长 1199 字节（hex 缓冲 2400）。 */
int store_offline_push(const uint8_t *frame, size_t n)
{
    char path[600], hex[2400];
    int count, ok;

    if (n == 0) return 0;
    bytes_to_hex(frame, n, hex, sizeof(hex));
    store_path_of(F_OFFLINE, path, sizeof(path));
    pthread_mutex_lock(&g_store_lock);
    count = offline_count_locked();
    if (count >= g_cfg.offline_max) ok = 0;
    else ok = append_line(path, hex, 1);
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

/* 功能：从离线队列头部弹出一帧（先进先出）。
 * 参数：frame —— 输出字节缓冲；n —— 输入缓冲容量，输出实际字节数。
 * 返回：int —— 1 弹出一帧，0 队列为空或文件不可用。
 * 逻辑：加锁后把队列重写进 .tmp：第一行有效十六进制解成字节写入 frame，
 *       其余行原样搬回；最后 rename 覆盖原文件，实现"出队"。
 * 注意：首行解析失败（长度非法 / 缓冲不够）时该行被直接丢弃并继续看下一行，
 *       不会阻塞后续帧；*n 被改写为本次解出的字节数；空行不写回。 */
int store_offline_pop(uint8_t *frame, size_t *n)
{
    char path[600], tmp[600], line[2400];
    FILE *fp, *out;
    int got = 0;

    if (!frame || !n || *n == 0) return 0;
    store_path_of(F_OFFLINE, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    pthread_mutex_lock(&g_store_lock);
    fp = fopen(path, "rb");
    if (!fp) {
        pthread_mutex_unlock(&g_store_lock);
        return 0;
    }
    out = fopen(tmp, "wb");
    if (!out) {
        fclose(fp);
        pthread_mutex_unlock(&g_store_lock);
        return 0;
    }
    while (fgets(line, sizeof(line), fp)) {
        size_t l = strlen(line);
        int blen;
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
        if (l == 0) continue;
        if (!got) {
            blen = hex_to_bytes(line, frame, *n);
            if (blen > 0) {
                *n = (size_t)blen;
                got = 1;
            }
            continue;
        }
        fwrite(line, 1, l, out);
        fwrite("\r\n", 1, 2, out);
    }
    fclose(fp);
    fflush(out);
    fclose(out);
    rename(tmp, path);
    pthread_mutex_unlock(&g_store_lock);
    return got;
}

/* ------------------------- 样品 ------------------------- */

/* 功能：把 samples.csv 的一行解析成 Sample。
 * 参数：row —— 待解析行（会被就地按逗号切分而修改）；s —— 输出结构（先清零）。
 * 返回：无。字段不足 10 个时 s 保持全零。
 * 逻辑：按固定列序解析：sample_id,type,collection_site,collected_at,batch_id,
 *       temp_min_c,temp_max_c,status,operator,remark；温度列用 temp_parse 转回 1/100℃。
 * 注意：row 必须可写（通常是 strdup 出来的副本）；温度列非法时该字段保持 0。 */
static void sample_parse_row(char *row, Sample *s)
{
    char *f[12];
    int n;

    memset(s, 0, sizeof(*s));
    n = csv_split(row, f, 12);
    if (n < 10) return;
    copy_field(s->id, sizeof(s->id), f[0]);
    copy_field(s->type, sizeof(s->type), f[1]);
    copy_field(s->site, sizeof(s->site), f[2]);
    copy_field(s->collected_at, sizeof(s->collected_at), f[3]);
    copy_field(s->batch, sizeof(s->batch), f[4]);
    temp_parse(f[5], &s->temp_min);
    temp_parse(f[6], &s->temp_max);
    copy_field(s->status, sizeof(s->status), f[7]);
    copy_field(s->oper, sizeof(s->oper), f[8]);
    copy_field(s->remark, sizeof(s->remark), f[9]);
}

/* 功能：把 Sample 格式化成 samples.csv 的一行。
 * 参数：s —— 源结构；out/sz —— 输出缓冲与长度。
 * 返回：无。
 * 逻辑：温度以 "12.50" / "-6.00" 形式输出，其余字段按列序用逗号连接。
 * 注意：字段超长由 snprintf 截断；调用者负责保证字段内不含逗号（输入侧已净化）。 */
static void sample_format_row(const Sample *s, char *out, size_t sz)
{
    char tmin[16], tmax[16];

    temp_to_str(s->temp_min, tmin, sizeof(tmin));
    temp_to_str(s->temp_max, tmax, sizeof(tmax));
    snprintf(out, sz, "%s,%s,%s,%s,%s,%s,%s,%s,%s,%s",
             s->id, s->type, s->site, s->collected_at, s->batch,
             tmin, tmax, s->status, s->oper, s->remark);
}

/* 功能：重算每个批次的样品数并写回 batches.csv 的 sample_count 列。
 * 参数：无（要求调用者已持有 g_store_lock）。
 * 返回：int —— 实际改写成功的批次行数；batches.csv 读不到时返回 0。
 * 逻辑：装载批次表与样品表，对每个批次统计 samples.batch 等于其 batch_id 的
 *       行数，重新格式化整行后替换，最后整表原子保存。
 * 注意：统计的是"该批次名下全部样品"，与样品状态无关；本函数不改变批次状态。 */
static int batch_refresh_counts_locked(void)
{
    char bp[600];
    Csv batches, samples;
    int i, j, updated = 0;

    store_path_of(F_BATCHES, bp, sizeof(bp));
    if (!csv_load(bp, &batches)) return 0;
    csv_open_or_create(F_SAMPLES, &samples);
    for (i = 0; i < batches.n; i++) {
        char *bf[12];
        char *rowcopy;
        char newrow[768];
        char *newdup;
        int cnt = 0;

        rowcopy = strdup(batches.rows[i]);
        if (!rowcopy) continue;
        if (csv_split(rowcopy, bf, 12) < 10) {
            free(rowcopy);
            continue;
        }
        for (j = 0; j < samples.n; j++) {
            char *sf[12];
            char *sc = strdup(samples.rows[j]);
            if (!sc) continue;
            if (csv_split(sc, sf, 12) >= 10 && strcmp(sf[4], bf[0]) == 0) cnt++;
            free(sc);
        }
        snprintf(newrow, sizeof(newrow), "%s,%s,%s,%s,%s,%s,%s,%s,%s,%d",
                 bf[0], bf[1], bf[2], bf[3], bf[4], bf[5], bf[6], bf[7], bf[8], cnt);
        newdup = strdup(newrow);
        if (newdup) {
            free(batches.rows[i]);
            batches.rows[i] = newdup;
            updated++;
        }
        free(rowcopy);
    }
    if (updated) csv_save(bp, &batches);
    csv_free(&batches);
    csv_free(&samples);
    return updated;
}

/* 功能：把某批次名下的样品批量切换状态。
 * 参数：batch —— 批次号；from1/from2 —— 允许被改写的原状态（from2 可为 NULL）；
 *       to —— 目标状态。
 * 返回：int —— 被改写的样品行数；samples.csv 读不到时返回 0。
 * 逻辑：装载样品表，逐行解析，命中"批次相同且状态是 from1 或 from2"的行时
 *       改状态并重新格式化；有改动才整表原子保存。
 * 注意：要求调用者已持有 g_store_lock；未命中任何行时不会重写文件。 */
static int samples_mark_status_locked(const char *batch, const char *from1,
                                      const char *from2, const char *to)
{
    char sp[600];
    Csv samples;
    int i, changed = 0;

    store_path_of(F_SAMPLES, sp, sizeof(sp));
    if (!csv_load(sp, &samples)) return 0;
    for (i = 0; i < samples.n; i++) {
        char *sc = strdup(samples.rows[i]);
        Sample s;

        if (!sc) continue;
        /* sample_parse_row() 会就地切分 sc，只调用一次；字段不足时 s.id 为空串 */
        sample_parse_row(sc, &s);
        if (s.id[0] && !strcmp(s.batch, batch) &&
            (!strcmp(s.status, from1) || (from2 && !strcmp(s.status, from2)))) {
            char newrow[768];
            char *newdup;
            copy_field(s.status, sizeof(s.status), to);
            sample_format_row(&s, newrow, sizeof(newrow));
            newdup = strdup(newrow);
            if (newdup) {
                free(samples.rows[i]);
                samples.rows[i] = newdup;
                changed++;
            }
        }
        free(sc);
    }
    if (changed) csv_save(sp, &samples);
    csv_free(&samples);
    return changed;
}

/* 功能：登记一条样品记录。
 * 参数：s —— 待登记样品（按值拷贝，不修改调用者数据）；err/errsz —— 失败原因输出。
 * 返回：int —— 1 成功，0 失败（err 中写入中文原因）。
 * 逻辑：1) 依次校验：编号非空、编号长度 < SAMPLE_ID_LEN、类型属于
 *          "岩芯 / 冻土 / 油气藏流体"、采样地点非空、温区下限 < 上限；
 *       2) batch 为空时填 "-"，采样时间为空时取当前时间；
 *       3) 加锁后查重：编号已存在直接拒绝；
 *       4) 指定了批次时校验批次存在，并按批次状态定初值：
 *          ACTIVE → IN_TRANSIT，否则 → REGISTERED；未指定批次 → REGISTERED；
 *       5) 追加一行、整表保存，并刷新各批次样品数。
 * 注意：校验顺序决定报错优先级，保持与原实现一致；字段超长会被截断存储
 *       （编号长度例外，超长直接拒绝）；重复编号不会覆盖已有记录。 */
int store_sample_add(const Sample *in, char *err, size_t errsz)
{
    char sp[600], bp[600];
    Csv samples, batches;
    Sample s = *in;
    char row[768];
    int i;

    if (!s.id[0]) {
        snprintf(err, errsz, "样品编号不能为空");
        return 0;
    }
    if (strlen(s.id) >= SAMPLE_ID_LEN) {
        snprintf(err, errsz, "样品编号过长(最多23字符)");
        return 0;
    }
    if (strcmp(s.type, "岩芯") && strcmp(s.type, "冻土") && strcmp(s.type, "油气藏流体")) {
        snprintf(err, errsz, "样品类型仅支持: 岩芯 / 冻土 / 油气藏流体");
        return 0;
    }
    if (!s.site[0]) {
        snprintf(err, errsz, "采样地点不能为空");
        return 0;
    }
    if (s.temp_min >= s.temp_max) {
        snprintf(err, errsz, "温区下限必须小于上限");
        return 0;
    }
    if (!s.batch[0]) snprintf(s.batch, sizeof(s.batch), "-");
    if (!s.collected_at[0]) fmt_local_time(time(NULL), s.collected_at, sizeof(s.collected_at));

    pthread_mutex_lock(&g_store_lock);
    csv_open_or_create(F_SAMPLES, &samples);
    for (i = 0; i < samples.n; i++) {
        char *sf[12];
        char *sc = strdup(samples.rows[i]);
        int dup = 0;

        if (sc && csv_split(sc, sf, 12) >= 10 && !strcmp(sf[0], s.id)) dup = 1;
        free(sc);
        if (dup) {
            csv_free(&samples);
            pthread_mutex_unlock(&g_store_lock);
            snprintf(err, errsz, "样品编号已存在: %s", s.id);
            return 0;
        }
    }

    /* 批次存在性与状态校验：批次进行中则样品直接进入运输中。 */
    if (strcmp(s.batch, "-")) {
        int found = 0;

        store_path_of(F_BATCHES, bp, sizeof(bp));
        csv_load(bp, &batches);
        for (i = 0; i < batches.n; i++) {
            char *bf[12];
            char *bc = strdup(batches.rows[i]);
            int hit = 0;

            if (bc && csv_split(bc, bf, 12) >= 10 && !strcmp(bf[0], s.batch)) {
                hit = 1;
                found = 1;
                copy_field(s.status, sizeof(s.status),
                           !strcmp(bf[8], "ACTIVE") ? "IN_TRANSIT" : "REGISTERED");
            }
            free(bc);
            if (hit) break;
        }
        csv_free(&batches);
        if (!found) {
            csv_free(&samples);
            pthread_mutex_unlock(&g_store_lock);
            snprintf(err, errsz, "批次不存在: %s (请先 batch start 或省略 --batch)", s.batch);
            return 0;
        }
    } else {
        copy_field(s.status, sizeof(s.status), "REGISTERED");
    }

    sample_format_row(&s, row, sizeof(row));
    csv_add(&samples, row);
    store_path_of(F_SAMPLES, sp, sizeof(sp));
    csv_save(sp, &samples);
    csv_free(&samples);
    batch_refresh_counts_locked();
    pthread_mutex_unlock(&g_store_lock);
    return 1;
}

/* 功能：按编号查询单条样品。
 * 参数：id —— 样品编号；out —— 输出结构。
 * 返回：int —— 1 找到，0 不存在。
 * 逻辑：加锁装载样品表，逐行解析后比较 id，命中即写 out 并停止。
 * 注意：空行 / 字段不足 10 的行被跳过（解析结果全零，id 为空不会误命中）。 */
int store_sample_get(const char *id, Sample *out)
{
    char sp[600];
    Csv samples;
    int i, found = 0;

    store_path_of(F_SAMPLES, sp, sizeof(sp));
    pthread_mutex_lock(&g_store_lock);
    csv_load(sp, &samples);
    for (i = 0; i < samples.n; i++) {
        char *sc = strdup(samples.rows[i]);

        if (sc) {
            Sample tmp;
            sample_parse_row(sc, &tmp);
            if (tmp.id[0] && !strcmp(tmp.id, id)) {
                *out = tmp;
                found = 1;
            }
            free(sc);
        }
        if (found) break;
    }
    csv_free(&samples);
    pthread_mutex_unlock(&g_store_lock);
    return found;
}

/* 功能：列出样品（可按批次过滤）。
 * 参数：out —— 输出数组；max —— 数组容量；batch_filter —— 批次号，NULL 或空串表示全部。
 * 返回：int —— 实际写入的条数（不超过 max）。
 * 逻辑：加锁装载样品表，逐行解析，过滤后按文件顺序（即登记顺序）拷进 out。
 * 注意：max 为 0 或负数时返回 0；输出不做排序。 */
int store_sample_list(Sample *out, int max, const char *batch_filter)
{
    char sp[600];
    Csv samples;
    int i, cnt = 0;

    store_path_of(F_SAMPLES, sp, sizeof(sp));
    pthread_mutex_lock(&g_store_lock);
    csv_load(sp, &samples);
    for (i = 0; i < samples.n && cnt < max; i++) {
        char *sc = strdup(samples.rows[i]);
        Sample s;

        if (!sc) continue;
        sample_parse_row(sc, &s);
        free(sc);
        if (batch_filter && *batch_filter && strcmp(s.batch, batch_filter) != 0) continue;
        out[cnt++] = s;
    }
    csv_free(&samples);
    pthread_mutex_unlock(&g_store_lock);
    return cnt;
}

/* 功能：删除一条尚未开始运输的样品。
 * 参数：id —— 样品编号；err/errsz —— 失败原因输出。
 * 返回：int —— 1 删除成功，0 失败（不存在 / 状态不允许）。
 * 逻辑：加锁装载样品表，定位行号后校验状态；只有 REGISTERED 允许删除，
 *       删除后整体前移、条数减一、整表保存，并刷新批次样品数。
 * 注意：状态为 IN_TRANSIT / DELIVERED 时报"已开始运输/已交付，不允许删除"；
 *       删除的是行指针，行数组尾部槽位在条数减一后不再被访问。 */
int store_sample_remove(const char *id, char *err, size_t errsz)
{
    char sp[600];
    Csv samples;
    int i, idx = -1;
    Sample s;

    pthread_mutex_lock(&g_store_lock);
    store_path_of(F_SAMPLES, sp, sizeof(sp));
    csv_load(sp, &samples);
    for (i = 0; i < samples.n; i++) {
        char *sc = strdup(samples.rows[i]);

        if (sc) {
            Sample tmp;
            sample_parse_row(sc, &tmp);
            if (tmp.id[0] && !strcmp(tmp.id, id)) {
                s = tmp;
                idx = i;
            }
            free(sc);
            if (idx >= 0) break;
        }
    }
    if (idx < 0) {
        csv_free(&samples);
        pthread_mutex_unlock(&g_store_lock);
        snprintf(err, errsz, "样品不存在: %s", id);
        return 0;
    }
    if (strcmp(s.status, "REGISTERED") != 0) {
        csv_free(&samples);
        pthread_mutex_unlock(&g_store_lock);
        snprintf(err, errsz, "样品 %s 状态为 %s，已开始运输/已交付，不允许删除", id, s.status);
        return 0;
    }
    free(samples.rows[idx]);
    for (i = idx; i < samples.n - 1; i++) samples.rows[i] = samples.rows[i + 1];
    samples.n--;
    csv_save(sp, &samples);
    csv_free(&samples);
    batch_refresh_counts_locked();
    pthread_mutex_unlock(&g_store_lock);
    return 1;
}

/* ------------------------- 批次 ------------------------- */

/* 功能：把 batches.csv 的一行解析成 Batch。
 * 参数：row —— 待解析行（会被就地切分而修改）；b —— 输出结构（先清零）。
 * 返回：无。字段不足 10 个时 b 保持全零。
 * 逻辑：列序 batch_id,route,vehicle,operator,temp_min_c,temp_max_c,start_time,
 *       end_time,status,sample_count。
 * 注意：row 必须可写；sample_count 用 parse_int_strict 解析，非法则为 0。 */
static void batch_parse_row(char *row, Batch *b)
{
    char *f[12];

    memset(b, 0, sizeof(*b));
    if (csv_split(row, f, 12) < 10) return;
    copy_field(b->id, sizeof(b->id), f[0]);
    copy_field(b->route, sizeof(b->route), f[1]);
    copy_field(b->vehicle, sizeof(b->vehicle), f[2]);
    copy_field(b->oper, sizeof(b->oper), f[3]);
    temp_parse(f[4], &b->temp_min);
    temp_parse(f[5], &b->temp_max);
    copy_field(b->start_time, sizeof(b->start_time), f[6]);
    copy_field(b->end_time, sizeof(b->end_time), f[7]);
    copy_field(b->status, sizeof(b->status), f[8]);
    parse_int_strict(f[9], &b->sample_count);
}

/* 功能：把 Batch 格式化成 batches.csv 的一行。
 * 参数：b —— 源结构；out/sz —— 输出缓冲与长度。
 * 返回：无。
 * 逻辑：温度格式化后按 10 列顺序用逗号连接，末列是 sample_count。
 * 注意：字段超长由 snprintf 截断。 */
static void batch_format_row(const Batch *b, char *out, size_t sz)
{
    char tmin[16], tmax[16];

    temp_to_str(b->temp_min, tmin, sizeof(tmin));
    temp_to_str(b->temp_max, tmax, sizeof(tmax));
    snprintf(out, sz, "%s,%s,%s,%s,%s,%s,%s,%s,%s,%d",
             b->id, b->route, b->vehicle, b->oper, tmin, tmax,
             b->start_time, b->end_time, b->status, b->sample_count);
}

/* 功能：开启一个新的运输批次。
 * 参数：b —— 待开启批次（按值拷贝）；err/errsz —— 失败原因输出。
 * 返回：int —— 1 成功，0 失败。
 * 逻辑：1) 依次校验：批次号非空、长度 < BATCH_ID_LEN、路线非空、温区下限 < 上限；
 *       2) 开始时间为空时取当前时间，状态强制 ACTIVE，样品计数清零；
 *       3) 加锁后遍历批次表：批次号重复 → 拒绝；已存在 ACTIVE 批次 → 拒绝；
 *       4) 追加行、整表保存；
 *       5) 把该批次名下 REGISTERED 样品批量置为 IN_TRANSIT，并刷新样品数。
 * 注意：单批次运行是本模块的硬约束（"已有进行中的批次"），必须先 batch end；
 *       校验顺序决定报错优先级，与原实现一致。 */
int store_batch_start(const Batch *in, char *err, size_t errsz)
{
    char bp[600];
    Csv batches;
    Batch b = *in;
    char row[768];
    int i;

    if (!b.id[0]) {
        snprintf(err, errsz, "批次号不能为空");
        return 0;
    }
    if (strlen(b.id) >= BATCH_ID_LEN) {
        snprintf(err, errsz, "批次号过长(最多31字符)");
        return 0;
    }
    if (!b.route[0]) {
        snprintf(err, errsz, "运输路线/目的地不能为空");
        return 0;
    }
    if (b.temp_min >= b.temp_max) {
        snprintf(err, errsz, "计划温区下限必须小于上限");
        return 0;
    }
    if (!b.start_time[0]) fmt_local_time(time(NULL), b.start_time, sizeof(b.start_time));
    snprintf(b.status, sizeof(b.status), "ACTIVE");
    b.sample_count = 0;

    pthread_mutex_lock(&g_store_lock);
    store_path_of(F_BATCHES, bp, sizeof(bp));
    csv_open_or_create(F_BATCHES, &batches);
    for (i = 0; i < batches.n; i++) {
        char *bc = strdup(batches.rows[i]);
        Batch x;

        if (bc) {
            batch_parse_row(bc, &x);
            free(bc);
            if (!strcmp(x.id, b.id)) {
                csv_free(&batches);
                pthread_mutex_unlock(&g_store_lock);
                snprintf(err, errsz, "批次号已存在: %s", b.id);
                return 0;
            }
            if (!strcmp(x.status, "ACTIVE")) {
                csv_free(&batches);
                pthread_mutex_unlock(&g_store_lock);
                snprintf(err, errsz, "已有进行中的批次: %s，请先执行 batch end", x.id);
                return 0;
            }
        }
    }
    batch_format_row(&b, row, sizeof(row));
    csv_add(&batches, row);
    csv_save(bp, &batches);
    csv_free(&batches);
    samples_mark_status_locked(b.id, "REGISTERED", NULL, "IN_TRANSIT");
    batch_refresh_counts_locked();
    pthread_mutex_unlock(&g_store_lock);
    return 1;
}

/* 功能：结束一个运输批次。
 * 参数：id —— 批次号；为空串或 NULL 表示"结束当前进行中的批次"；
 *       ended —— 输出结束后的批次快照，可为 NULL；err/errsz —— 失败原因输出。
 * 返回：int —— 1 成功，0 失败（批次不存在 / 已经结束）。
 * 逻辑：加锁后遍历批次表定位目标行；写入结束时间、状态改 CLOSED、整表保存；
 *       随后把该批次名下 REGISTERED / IN_TRANSIT 的样品统一置为 DELIVERED，
 *       并刷新各批次样品数。
 * 注意："已经是 CLOSED" 的批次不允许重复结束；ended 在解锁之后才写出，
 *       避免把内部结构暴露在锁外。 */
int store_batch_end(const char *id, Batch *ended, char *err, size_t errsz)
{
    char bp[600];
    Csv batches;
    int i, idx = -1;
    Batch b;

    pthread_mutex_lock(&g_store_lock);
    store_path_of(F_BATCHES, bp, sizeof(bp));
    csv_load(bp, &batches);
    for (i = 0; i < batches.n; i++) {
        char *bc = strdup(batches.rows[i]);

        if (bc) {
            batch_parse_row(bc, &b);
            free(bc);
            if (id && *id) {
                if (!strcmp(b.id, id)) {
                    idx = i;
                    break;
                }
            } else if (!strcmp(b.status, "ACTIVE")) {
                idx = i;
                break;
            }
        }
    }
    if (idx < 0) {
        csv_free(&batches);
        pthread_mutex_unlock(&g_store_lock);
        if (id && *id) snprintf(err, errsz, "批次不存在: %s", id);
        else snprintf(err, errsz, "当前没有进行中的批次");
        return 0;
    }
    if (!strcmp(b.status, "CLOSED")) {
        csv_free(&batches);
        pthread_mutex_unlock(&g_store_lock);
        snprintf(err, errsz, "批次 %s 已经结束", b.id);
        return 0;
    }
    fmt_local_time(time(NULL), b.end_time, sizeof(b.end_time));
    snprintf(b.status, sizeof(b.status), "CLOSED");
    {
        char row[768];
        char *newdup;

        batch_format_row(&b, row, sizeof(row));
        newdup = strdup(row);
        if (newdup) {
            free(batches.rows[idx]);
            batches.rows[idx] = newdup;
        }
    }
    csv_save(bp, &batches);
    csv_free(&batches);
    samples_mark_status_locked(b.id, "REGISTERED", "IN_TRANSIT", "DELIVERED");
    batch_refresh_counts_locked();
    pthread_mutex_unlock(&g_store_lock);
    if (ended) *ended = b;
    return 1;
}

/* 功能：按批次号查询批次。
 * 参数：id —— 批次号；out —— 输出结构。
 * 返回：int —— 1 找到，0 不存在。
 * 逻辑：加锁装载批次表，逐行解析后比较 id，命中即写 out 并停止。
 * 注意：空行 / 字段不足 10 的行解析后 id 为空，不会误命中。 */
int store_batch_get(const char *id, Batch *out)
{
    char bp[600];
    Csv batches;
    int i, found = 0;

    store_path_of(F_BATCHES, bp, sizeof(bp));
    pthread_mutex_lock(&g_store_lock);
    csv_load(bp, &batches);
    for (i = 0; i < batches.n; i++) {
        char *bc = strdup(batches.rows[i]);

        if (bc) {
            Batch b;
            batch_parse_row(bc, &b);
            free(bc);
            if (!strcmp(b.id, id)) {
                *out = b;
                found = 1;
                break;
            }
        }
    }
    csv_free(&batches);
    pthread_mutex_unlock(&g_store_lock);
    return found;
}

/* 功能：列出全部批次。
 * 参数：out —— 输出数组；max —— 数组容量。
 * 返回：int —— 实际写入的条数（不超过 max）。
 * 逻辑：加锁装载批次表，按文件顺序（开启顺序）逐行解析拷出。
 * 注意：max 为 0 或负数时返回 0；输出不做排序；strdup 失败的行被跳过且不计数。 */
int store_batch_list(Batch *out, int max)
{
    char bp[600];
    Csv batches;
    int i, cnt = 0;

    store_path_of(F_BATCHES, bp, sizeof(bp));
    pthread_mutex_lock(&g_store_lock);
    csv_load(bp, &batches);
    for (i = 0; i < batches.n && cnt < max; i++) {
        char *bc = strdup(batches.rows[i]);

        if (bc) {
            batch_parse_row(bc, &out[cnt]);
            free(bc);
            cnt++;
        }
    }
    csv_free(&batches);
    pthread_mutex_unlock(&g_store_lock);
    return cnt;
}

/* 功能：取当前进行中的批次。
 * 参数：out —— 输出结构，可为 NULL（只判断有无）。
 * 返回：int —— 1 存在进行中批次，0 无。
 * 逻辑：加锁装载批次表，找到第一条 status 为 ACTIVE 的记录即返回。
 * 注意：正常情况下至多一条 ACTIVE；历史数据异常时只返回最早的一条。 */
int store_batch_active(Batch *out)
{
    char bp[600];
    Csv batches;
    int i, found = 0;

    store_path_of(F_BATCHES, bp, sizeof(bp));
    pthread_mutex_lock(&g_store_lock);
    csv_load(bp, &batches);
    for (i = 0; i < batches.n; i++) {
        char *bc = strdup(batches.rows[i]);

        if (bc) {
            Batch b;
            batch_parse_row(bc, &b);
            free(bc);
            if (!strcmp(b.status, "ACTIVE")) {
                if (out) *out = b;
                found = 1;
                break;
            }
        }
    }
    csv_free(&batches);
    pthread_mutex_unlock(&g_store_lock);
    return found;
}

/* 功能：对外提供批次样品数刷新（加锁包装）。
 * 参数：无。
 * 返回：int —— 改写的批次行数（批次表为空时为 0）。
 * 逻辑：加锁后调用 batch_refresh_counts_locked()。
 * 注意：批次表读不到（文件缺失）时返回 0，不会凭空创建空表。 */
int store_batch_refresh_counts(void)
{
    int r;

    pthread_mutex_lock(&g_store_lock);
    r = batch_refresh_counts_locked();
    pthread_mutex_unlock(&g_store_lock);
    return r;
}

/* ------------------------- 查询与导出 ------------------------- */

/* 功能：判断一行 CSV 是否满足时间与批次过滤条件。
 * 参数：file_kind —— "records"/"events"/"samples"/"batches"；
 *       f —— 已切分的字段指针数组；nf —— 字段个数；
 *       from/to —— 时间区间（闭区间，空串/NULL 表示不限）；
 *       batch —— 批次过滤值（空串/NULL 表示不限）。
 * 返回：int —— 1 命中，0 不命中。
 * 逻辑：时间列位置随类型不同：records/events 取第 0 列，samples 取第 3 列
 *       （collected_at），batches 无时间列因此时间过滤对它不生效；
 *       比较使用字符串比较（"YYYY-MM-DD HH:MM:SS" 定长格式天然有序）；
 *       批次列：records 第 1 列、samples 第 4 列、batches 第 0 列，events 不过滤。
 * 注意：字段数不足时按"不命中"处理；调用者需保证 from/to 已归一化为
 *       完整时间串（见 time_arg_normalize）。 */
static int export_match_row(const char *file_kind, char **f, int nf,
                           const char *from, const char *to, const char *batch)
{
    const char *tval = NULL;
    int bidx = -1;

    if ((from && *from) || (to && *to)) {
        if (!strcmp(file_kind, "records") || !strcmp(file_kind, "events")) tval = f[0];
        else if (!strcmp(file_kind, "samples")) tval = (nf > 3) ? f[3] : NULL;
        if (tval) {
            if (from && *from && strcmp(tval, from) < 0) return 0;
            if (to && *to && strcmp(tval, to) > 0) return 0;
        }
    }
    if (batch && *batch) {
        if (!strcmp(file_kind, "records")) bidx = 1;
        else if (!strcmp(file_kind, "samples")) bidx = 4;
        else if (!strcmp(file_kind, "batches")) bidx = 0;
        if (bidx >= 0) {
            if (nf <= bidx || strcmp(f[bidx], batch) != 0) return 0;
        }
    }
    return 1;
}

/* 功能：流式查询 CSV 行，命中即回调（不做格式化，交给调用者解析）。
 * 参数：kind —— "records"/"events"/"samples"/"batches"；
 *       from/to —— 时间过滤（空串或 NULL 表示不限）；batch —— 批次过滤（仅
 *       records / samples / batches 生效）；cb —— 回调，可为 NULL；ud —— 用户数据。
 * 返回：int —— 命中行数（回调中止时为已命中行数）；-1 表示类型未知或文件打不开。
 * 逻辑：打开表文件后先丢一行表头，再逐行读取；每行复制一份用于切分（原行
 *       交给回调），过滤命中则调用 cb 并计数。
 * 注意：回调返回非 0 立即中止遍历；回调在主线程调用，期间不持 g_store_lock，
 *       因此回调里再调用本模块的其它接口不会死锁；行内容为文件原始顺序
 *       （即时间正序），需要"最近 N 条"的调用者自行取尾部。 */
int store_query(const char *kind, const char *from, const char *to,
                const char *batch, store_row_cb cb, void *ud)
{
    const char *file = NULL;
    char src[600], line[1024];
    FILE *in;
    int n = 0, first = 1, stop = 0;

    if (!strcmp(kind, "records")) file = F_RECORDS;
    else if (!strcmp(kind, "events")) file = F_EVENTS;
    else if (!strcmp(kind, "samples")) file = F_SAMPLES;
    else if (!strcmp(kind, "batches")) file = F_BATCHES;
    else return -1;
    store_path_of(file, src, sizeof(src));
    in = fopen(src, "rb");
    if (!in) return -1;
    read_line_strip(in, line, sizeof(line), &first);   /* 跳过表头（同时吃掉 BOM） */
    while (!stop && read_line_strip(in, line, sizeof(line), &first)) {
        char copy[1024], *f[32];
        int nf;

        if (line[0] == '\0') continue;
        snprintf(copy, sizeof(copy), "%s", line);
        nf = csv_split(copy, f, 32);
        if (export_match_row(kind, f, nf, from, to, batch)) {
            n++;
            if (cb && cb(line, ud) != 0) stop = 1;
        }
    }
    fclose(in);
    return n;
}

/* 功能：把指定表按过滤条件导出成 CSV 文件。
 * 参数：kind —— "records"/"events"/"samples"/"batches"；
 *       out_path —— 输出文件路径（父目录会自动创建）；
 *       from/to —— 时间过滤，空串或 NULL 表示不限；batch —— 批次过滤
 *       （仅 records / samples / batches 生效，events 忽略）；
 *       err/errsz —— 失败原因输出。
 * 返回：int —— 导出的数据行数（不含表头）；-1 失败。
 * 逻辑：1) 按 kind 映射到源文件，未知类型直接报错；
 *       2) 建父目录、打开输出文件、先写 UTF-8 BOM；
 *       3) 原样拷贝源文件表头（含列顺序），再逐行过滤，命中行以 CRLF 写出；
 *       4) 返回命中行数，供命令行回显。
 * 注意：导出文件同样带 BOM + CRLF，与源表格式一致；过滤是"边读边写"的流式
 *       处理，内存占用与文件大小无关；输出文件已存在时会被直接覆盖。 */
int store_export(const char *kind, const char *out_path, const char *from, const char *to,
                 const char *batch, char *err, size_t errsz)
{
    static const struct {
        const char *kind;
        const char *file;
    } map[] = {
        {"records", F_RECORDS}, {"events", F_EVENTS},
        {"samples", F_SAMPLES}, {"batches", F_BATCHES}
    };
    const char *file = NULL;
    char src[600];
    char line[1024];
    FILE *out;
    size_t i;
    int exported = 0, header_done = 0;

    for (i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (!strcmp(map[i].kind, kind)) {
            file = map[i].file;
            break;
        }
    }
    if (!file) {
        snprintf(err, errsz, "未知导出类型: %s", kind);
        return -1;
    }
    if (!out_path || !*out_path) {
        snprintf(err, errsz, "导出文件路径为空");
        return -1;
    }

    store_path_of(file, src, sizeof(src));
    ensure_parent_dir(out_path);
    out = fopen(out_path, "wb");
    if (!out) {
        snprintf(err, errsz, "无法写入文件: %s", out_path);
        return -1;
    }
    fwrite("\xEF\xBB\xBF", 1, 3, out);
    {
        FILE *in = fopen(src, "rb");

        if (!in) {
            fclose(out);
            snprintf(err, errsz, "无法读取数据文件: %s", src);
            return -1;
        }
        while (fgets(line, sizeof(line), in)) {
            size_t l = strlen(line);
            char copy[1024], *f[32];
            int nf;

            while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
            if (l == 0) continue;
            if (!header_done) {
                /* 表头无条件保留。源文件首行自带 UTF-8 BOM，而输出已经写过一次
                 * BOM，这里先跳过源行开头的 BOM，保证导出文件只有一个 BOM。 */
                const char *h = line;
                size_t hl = l;

                if (hl >= 3 && (unsigned char)h[0] == 0xEF &&
                    (unsigned char)h[1] == 0xBB && (unsigned char)h[2] == 0xBF) {
                    h += 3;
                    hl -= 3;
                }
                fwrite(h, 1, hl, out);
                fwrite("\r\n", 1, 2, out);
                header_done = 1;
                continue;
            }
            snprintf(copy, sizeof(copy), "%s", line);
            nf = csv_split(copy, f, 32);
            if (export_match_row(kind, f, nf, from, to, batch)) {
                fwrite(line, 1, l, out);
                fwrite("\r\n", 1, 2, out);
                exported++;
            }
        }
        fclose(in);
    }
    fflush(out);
    fclose(out);
    return exported;
}
