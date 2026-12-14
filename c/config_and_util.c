#include "lan_share.h"
#include <ctype.h>
#include <stdarg.h>

/* ============================================================================
 *  Basic String & Dynamic Buffer Helpers
 * ============================================================================ */

void str_copy(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= dst_sz) n = dst_sz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

int str_icmp(const char *a, const char *b) {
    if (!a) a = "";
    if (!b) b = "";
    while (*a && *b) {
        int ca = tolower((unsigned char)*a++);
        int cb = tolower((unsigned char)*b++);
        if (ca != cb) return ca - cb;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

bool str_istarts(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (!*s) return false;
        if (tolower((unsigned char)*s++) != tolower((unsigned char)*prefix++)) return false;
    }
    return true;
}

void buf_append(char **buf, size_t *len, size_t *cap, const char *data, size_t n) {
    if (n == 0) return;
    if (*len + n + 1 > *cap) {
        size_t new_cap = (*cap == 0) ? 4096 : (*cap * 2);
        while (new_cap < *len + n + 1) new_cap *= 2;
        char *p = (char *)realloc(*buf, new_cap);
        if (!p) return;
        *buf = p;
        *cap = new_cap;
    }
    memcpy(*buf + *len, data, n);
    *len += n;
    (*buf)[*len] = '\0';
}

void buf_append_str(char **buf, size_t *len, size_t *cap, const char *s) {
    if (!s) return;
    buf_append(buf, len, cap, s, strlen(s));
}

void buf_append_fmt(char **buf, size_t *len, size_t *cap, const char *fmt, ...) {
    char stack_buf[1024];
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap);
    va_end(ap);
    if (need < 0) { va_end(ap2); return; }
    if ((size_t)need < sizeof(stack_buf)) {
        buf_append(buf, len, cap, stack_buf, (size_t)need);
    } else {
        char *heap = (char *)malloc((size_t)need + 1);
        if (heap) {
            vsnprintf(heap, (size_t)need + 1, fmt, ap2);
            buf_append(buf, len, cap, heap, (size_t)need);
            free(heap);
        }
    }
    va_end(ap2);
}

/* ============================================================================
 *  UTF-8 <-> UTF-16 & Monotonic Time
 * ============================================================================ */

wchar_t *utf8_to_wide(const char *s) {
    if (!s) return NULL;
    int len = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (len <= 0) return NULL;
    wchar_t *ws = (wchar_t *)malloc((size_t)len * sizeof(wchar_t));
    if (!ws) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, ws, len);
    return ws;
}

char *wide_to_utf8(const wchar_t *ws) {
    if (!ws) return NULL;
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, NULL, 0, NULL, NULL);
    if (len <= 0) return NULL;
    char *s = (char *)malloc((size_t)len);
    if (!s) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, s, len, NULL, NULL);
    return s;
}

double monotonic_sec(void) {
    static LARGE_INTEGER freq = {0};
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)freq.QuadPart;
}

uint64_t monotonic_ms(void) {
    return (uint64_t)GetTickCount64();
}

/* ============================================================================
 *  Formatting & UTF-8 East Asian Display Width
 * ============================================================================ */

void format_bytes(double num, char *out, size_t sz) {
    static const char *units[] = {"B", "KB", "MB", "GB", "TB"};
    if (num < 0) num = 0;
    int u = 0;
    while (num >= 1024.0 && u < 4) { num /= 1024.0; u++; }
    if (u == 0) snprintf(out, sz, "%llu B", (unsigned long long)num);
    else if (num < 100.0) snprintf(out, sz, "%.2f %s", num, units[u]);
    else snprintf(out, sz, "%.1f %s", num, units[u]);
}

void format_speed(double bps, char *out, size_t sz) {
    if (bps <= 0.5) { str_copy(out, sz, "0 B/s"); return; }
    char tmp[64];
    format_bytes(bps, tmp, sizeof(tmp));
    snprintf(out, sz, "%s/s", tmp);
}

void format_duration(double sec, char *out, size_t sz) {
    if (sec < 0) sec = 0;
    uint64_t s = (uint64_t)sec;
    uint64_t d = s / 86400; s %= 86400;
    uint64_t h = s / 3600;  s %= 3600;
    uint64_t m = s / 60;    s %= 60;
    if (d > 0) snprintf(out, sz, "%llud %02llu:%02llu:%02llu",
                        (unsigned long long)d, (unsigned long long)h,
                        (unsigned long long)m, (unsigned long long)s);
    else snprintf(out, sz, "%02llu:%02llu:%02llu",
                  (unsigned long long)h, (unsigned long long)m, (unsigned long long)s);
}

void format_http_date(time_t t, char *out, size_t sz) {
    struct tm gmt;
    if (gmtime_s(&gmt, &t) != 0) { str_copy(out, sz, "Thu, 01 Jan 1970 00:00:00 GMT"); return; }
    static const char *wdays[] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
    static const char *mons[] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
    snprintf(out, sz, "%s, %02d %s %04d %02d:%02d:%02d GMT",
             wdays[gmt.tm_wday % 7], gmt.tm_mday, mons[gmt.tm_mon % 12],
             gmt.tm_year + 1900, gmt.tm_hour, gmt.tm_min, gmt.tm_sec);
}

static uint32_t next_utf8_cp(const char **p) {
    const unsigned char *s = (const unsigned char *)(*p);
    if (!*s) return 0;
    uint32_t cp = 0;
    if (s[0] < 0x80) { cp = s[0]; *p += 1; }
    else if ((s[0] & 0xE0) == 0xC0 && s[1]) {
        cp = ((s[0] & 0x1F) << 6) | (s[1] & 0x3F); *p += 2;
    } else if ((s[0] & 0xF0) == 0xE0 && s[1] && s[2]) {
        cp = ((s[0] & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); *p += 3;
    } else if ((s[0] & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        cp = ((s[0] & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F); *p += 4;
    } else {
        cp = s[0]; *p += 1;
    }
    return cp;
}

static int cp_width(uint32_t cp) {
    if (cp < 32) return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x20000 && cp <= 0x3FFFD)) {
        return 2;
    }
    return 1;
}

int utf8_display_width(const char *s) {
    int w = 0;
    while (s && *s) {
        if (*s == '\x1b' && s[1] == '[') {
            s += 2;
            while (*s && !((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z'))) s++;
            if (*s) s++;
            continue;
        }
        uint32_t cp = next_utf8_cp(&s);
        w += cp_width(cp);
    }
    return w;
}

void fit_text_u8(const char *src, int max_cols, bool align_right, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    if (!src) src = "";
    if (max_cols <= 0) { out[0] = '\0'; return; }

    char tmp[1024];
    size_t ti = 0;
    int w = 0;
    bool truncated = false;
    const char *p = src;

    while (*p) {
        const char *prev = p;
        uint32_t cp = next_utf8_cp(&p);
        int cw = cp_width(cp);
        size_t clen = (size_t)(p - prev);
        if (w + cw > max_cols) {
            truncated = true;
            break;
        }
        if (ti + clen + 4 >= sizeof(tmp)) break;
        memcpy(tmp + ti, prev, clen);
        ti += clen;
        w += cw;
    }
    if (truncated && max_cols >= 2) {
        /* Backtrack to leave 1 col for '~' */
        while (ti > 0 && w > max_cols - 1) {
            /* Step back one UTF-8 char */
            size_t k = ti - 1;
            while (k > 0 && (((unsigned char)tmp[k] & 0xC0) == 0x80)) k--;
            const char *q = tmp + k;
            uint32_t cp = next_utf8_cp(&q);
            w -= cp_width(cp);
            ti = k;
        }
        tmp[ti++] = '~';
        w += 1;
    }
    tmp[ti] = '\0';

    int pad = max_cols - w;
    if (pad < 0) pad = 0;
    size_t oi = 0;
    if (align_right) {
        for (int i = 0; i < pad && oi + 1 < out_sz; i++) out[oi++] = ' ';
    }
    for (size_t i = 0; i < ti && oi + 1 < out_sz; i++) out[oi++] = tmp[i];
    if (!align_right) {
        for (int i = 0; i < pad && oi + 1 < out_sz; i++) out[oi++] = ' ';
    }
    out[oi] = '\0';
}

/* ============================================================================
 *  Configuration Engine (92 Settings - 100% Parity with Python Edition)
 * ============================================================================ */

typedef enum { FT_BOOL, FT_INT, FT_STR } FieldType;

typedef struct {
    const char *section;
    const char *key;
    FieldType   type;
    size_t      offset;
    size_t      size;
    const char *comment;
} ConfigFieldDesc;

#define CF_BOOL(sec, k, c) { sec, #k, FT_BOOL, offsetof(Config, k), sizeof(bool), c }
#define CF_INT(sec, k, c)  { sec, #k, FT_INT,  offsetof(Config, k), sizeof(int), c }
#define CF_STR(sec, k, c)  { sec, #k, FT_STR,  offsetof(Config, k), sizeof(((Config*)0)->k), c }

static const ConfigFieldDesc CONFIG_FIELDS[] = {
    /* [network] */
    CF_BOOL("network", enable_ipv4, "启用 IPv4 监听"),
    CF_BOOL("network", enable_ipv6, "启用 IPv6 监听"),
    CF_STR ("network", bind_ipv4, "IPv4 绑定地址 (0.0.0.0 表示所有网卡)"),
    CF_STR ("network", bind_ipv6, "IPv6 绑定地址 (:: 表示所有网卡)"),
    CF_INT ("network", port, "默认共享端口（IPv4/IPv6 共用）"),
    CF_INT ("network", ipv4_port, "IPv4 独立端口（0 表示使用 port）"),
    CF_INT ("network", ipv6_port, "IPv6 独立端口（0 表示使用 port）"),
    CF_INT ("network", listen_backlog, "Socket listen 队列长度"),
    CF_INT ("network", max_connections, "最大总并发连接数"),
    CF_INT ("network", max_connections_per_ip, "单 IP 最大并发连接数（0 不限制）"),
    CF_INT ("network", socket_timeout_sec, "Socket 读写超时（秒）"),
    CF_BOOL("network", keep_alive, "启用 HTTP Keep-Alive 长连接复用"),
    CF_INT ("network", keep_alive_timeout_sec, "Keep-Alive 空闲超时（秒）"),
    CF_BOOL("network", tcp_nodelay, "启用 TCP_NODELAY 降低小包延迟"),
    CF_BOOL("network", reuse_addr, "启用 SO_REUSEADDR"),
    CF_INT ("network", socket_send_buf_kb, "Socket 发送缓冲区（KB，0 默认）"),
    CF_INT ("network", socket_recv_buf_kb, "Socket 接收缓冲区（KB，0 默认）"),

    /* [directory] */
    CF_STR ("directory", root_dir, "共享根目录（. 为当前启动目录）"),
    CF_BOOL("directory", allow_subdirectories, "允许浏览子文件夹"),
    CF_BOOL("directory", show_hidden_files, "显示隐藏文件/文件夹"),
    CF_BOOL("directory", hide_config_file, "网页列表中隐藏本配置文件"),
    CF_BOOL("directory", hide_self_executable, "网页列表中隐藏程序自身文件"),
    CF_BOOL("directory", follow_symlinks, "允许跟随符号链接（默认关）"),
    CF_BOOL("directory", folders_first, "文件夹始终排在文件前面"),
    CF_STR ("directory", default_sort_by, "默认排序字段: name / size / mtime / ext"),
    CF_STR ("directory", default_sort_order, "默认排序方向: asc / desc"),
    CF_STR ("directory", exclude_patterns, "额外隐藏通配符（逗号分隔，如 *.tmp,*.bak）"),
    CF_BOOL("directory", calculate_folder_count, "统计子文件夹项目数（大目录建议关闭）"),

    /* [features] */
    CF_BOOL("features", enable_download, "允许下载文件"),
    CF_BOOL("features", enable_upload, "允许上传文件"),
    CF_BOOL("features", enable_multi_upload, "网页端允许多文件同时选择上传"),
    CF_BOOL("features", enable_drag_upload, "网页端允许拖拽文件上传"),
    CF_BOOL("features", enable_range_requests, "启用 HTTP Range 断点续传与流媒体拖动"),
    CF_BOOL("features", force_download, "强制下载文件（false 允许浏览器预览）"),
    CF_BOOL("features", enable_mkdir, "允许网页端新建文件夹"),
    CF_BOOL("features", enable_delete, "允许网页端删除文件/空目录（危险，默认关）"),
    CF_BOOL("features", enable_rename, "允许网页端重命名文件/目录（默认关）"),
    CF_BOOL("features", enable_search, "网页端显示实时搜索框"),
    CF_BOOL("features", enable_preview_links, "为图片/视频/文本显示在线预览按钮"),

    /* [upload] */
    CF_STR ("upload", upload_dir, "上传保存子目录（留空则保存到当前浏览目录）"),
    CF_STR ("upload", upload_conflict_policy, "同名策略: rename / overwrite / reject"),
    CF_BOOL("upload", upload_atomic_part_file, "先写 .lanshare.part 再改名（false 直接写目标文件）"),
    CF_BOOL("upload", upload_delete_incomplete, "上传中断时自动删除未写完的残缺文件"),
    CF_INT ("upload", max_upload_size_mb, "单文件最大上传体积（MB，0 不限制）"),
    CF_INT ("upload", min_free_disk_mb, "磁盘剩余空间保护阈值（MB，0 不检查）"),
    CF_STR ("upload", allowed_extensions, "上传扩展名白名单（如 .jpg,.png，留空不限）"),
    CF_STR ("upload", blocked_extensions, "上传扩展名黑名单（如 .exe,.bat，留空不限）"),
    CF_BOOL("upload", sanitize_filename, "自动清理非法文件名字符"),
    CF_INT ("upload", io_buffer_size_kb, "磁盘与网络流传输块大小（KB）"),
    CF_INT ("upload", disk_flush_interval_kb, "每写入多少 KB 主动刷盘（0 由系统管理）"),

    /* [transfer] */
    CF_INT ("transfer", download_speed_limit_kbps, "单连接下载限速（KB/s，0 不限）"),
    CF_INT ("transfer", upload_speed_limit_kbps, "单连接上传限速（KB/s，0 不限）"),
    CF_INT ("transfer", total_download_limit_kbps, "全局总下载限速（KB/s，0 不限）"),
    CF_INT ("transfer", total_upload_limit_kbps, "全局总上传限速（KB/s，0 不限）"),
    CF_BOOL("transfer", enable_etag, "启用 ETag / Last-Modified 304 缓存"),
    CF_INT ("transfer", cache_control_max_age, "Cache-Control max-age 秒数"),

    /* [security] */
    CF_BOOL("security", enable_auth, "启用 HTTP Basic 账号密码认证"),
    CF_STR ("security", auth_username, "认证用户名"),
    CF_STR ("security", auth_password, "认证密码"),
    CF_BOOL("security", auth_protect_upload_only, "仅写操作（上传等）要求密码，下载免密"),
    CF_STR ("security", ip_filter_mode, "IP 过滤模式: off / whitelist / blacklist"),
    CF_STR ("security", ip_whitelist, "IP 白名单（逗号分隔，支持前缀如 192.168.）"),
    CF_STR ("security", ip_blacklist, "IP 黑名单（逗号分隔，支持前缀）"),
    CF_BOOL("security", enable_cors, "启用跨域 CORS 响应头"),
    CF_STR ("security", cors_allow_origin, "CORS Access-Control-Allow-Origin"),
    CF_BOOL("security", send_security_headers, "发送安全响应头"),

    /* [web] */
    CF_STR ("web", web_title, "网页标题"),
    CF_STR ("web", web_theme, "网页主题: auto / light / dark"),
    CF_BOOL("web", show_server_info, "网页端显示路径与统计信息条"),
    CF_BOOL("web", show_file_size, "网页列表显示文件大小列"),
    CF_BOOL("web", show_file_mtime, "网页列表显示修改时间列"),
    CF_BOOL("web", show_file_ext_badge, "网页列表显示扩展名徽章"),
    CF_STR ("web", date_time_format, "日期时间格式"),
    CF_STR ("web", page_footer, "网页底部自定义说明文字"),

    /* [console] */
    CF_BOOL("console", enable_dashboard, "启用全屏实时终端仪表盘（false 滚动日志）"),
    CF_BOOL("console", enable_color, "启用 ANSI 彩色输出"),
    CF_INT ("console", refresh_interval_ms, "仪表盘刷新间隔（毫秒）"),
    CF_BOOL("console", show_config_panel, "仪表盘显示配置摘要区"),
    CF_BOOL("console", show_network_panel, "仪表盘显示 IPv4/IPv6 地址区"),
    CF_BOOL("console", show_transfers_panel, "仪表盘显示实时传输速度区"),
    CF_BOOL("console", show_clients_panel, "仪表盘显示访客统计区"),
    CF_BOOL("console", show_logs_panel, "仪表盘显示实时日志区"),
    CF_INT ("console", max_visible_transfers, "仪表盘最多显示传输行数"),
    CF_INT ("console", max_visible_clients, "仪表盘最多显示访客行数"),
    CF_INT ("console", max_visible_logs, "仪表盘最多显示日志行数"),
    CF_STR ("console", log_level, "日志级别: debug / info / warn / error"),
    CF_BOOL("console", log_user_agent, "解析并展示访客设备/浏览器信息"),
    CF_BOOL("console", log_to_file, "同步写入访问日志文件（默认关）"),
    CF_STR ("console", log_file_path, "访问日志文件路径"),
    CF_BOOL("console", open_browser_on_start, "启动后自动打开本机浏览器"),
    CF_BOOL("console", pause_on_exit, "退出或出错时暂停按键防闪退"),
    CF_STR ("console", console_title, "终端窗口标题"),
};

#define NUM_CONFIG_FIELDS ((int)(sizeof(CONFIG_FIELDS) / sizeof(CONFIG_FIELDS[0])))

static void resolve_full_path_u8(const char *path, char *out, size_t out_sz) {
    wchar_t *wp = utf8_to_wide(path && *path ? path : ".");
    if (!wp) { str_copy(out, out_sz, path ? path : "."); return; }
    wchar_t full[4096];
    DWORD n = GetFullPathNameW(wp, 4096, full, NULL);
    free(wp);
    if (n > 0 && n < 4096) {
        /* Strip trailing backslash unless drive root like C:\ */
        while (n > 3 && (full[n - 1] == L'\\' || full[n - 1] == L'/')) {
            full[--n] = L'\0';
        }
        char *u8 = wide_to_utf8(full);
        if (u8) { str_copy(out, out_sz, u8); free(u8); return; }
    }
    str_copy(out, out_sz, path ? path : ".");
}

void config_set_defaults(Config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    /* [network] */
    cfg->enable_ipv4 = true;
    cfg->enable_ipv6 = true;
    str_copy(cfg->bind_ipv4, sizeof(cfg->bind_ipv4), "0.0.0.0");
    str_copy(cfg->bind_ipv6, sizeof(cfg->bind_ipv6), "::");
    cfg->port = 8080;
    cfg->ipv4_port = 0;
    cfg->ipv6_port = 0;
    cfg->listen_backlog = 128;
    cfg->max_connections = 64;
    cfg->max_connections_per_ip = 16;
    cfg->socket_timeout_sec = 30;
    cfg->keep_alive = true;
    cfg->keep_alive_timeout_sec = 15;
    cfg->tcp_nodelay = true;
    cfg->reuse_addr = true;
    cfg->socket_send_buf_kb = 256;
    cfg->socket_recv_buf_kb = 256;

    /* [directory] */
    str_copy(cfg->root_dir, sizeof(cfg->root_dir), ".");
    cfg->allow_subdirectories = true;
    cfg->show_hidden_files = false;
    cfg->hide_config_file = true;
    cfg->hide_self_executable = true;
    cfg->follow_symlinks = false;
    cfg->folders_first = true;
    str_copy(cfg->default_sort_by, sizeof(cfg->default_sort_by), "name");
    str_copy(cfg->default_sort_order, sizeof(cfg->default_sort_order), "asc");
    cfg->exclude_patterns[0] = '\0';
    cfg->calculate_folder_count = false;

    /* [features] */
    cfg->enable_download = true;
    cfg->enable_upload = true;
    cfg->enable_multi_upload = true;
    cfg->enable_drag_upload = true;
    cfg->enable_range_requests = true;
    cfg->force_download = false;
    cfg->enable_mkdir = false;
    cfg->enable_delete = false;
    cfg->enable_rename = false;
    cfg->enable_search = true;
    cfg->enable_preview_links = true;

    /* [upload] */
    cfg->upload_dir[0] = '\0';
    str_copy(cfg->upload_conflict_policy, sizeof(cfg->upload_conflict_policy), "rename");
    cfg->upload_atomic_part_file = false;
    cfg->upload_delete_incomplete = true;
    cfg->max_upload_size_mb = 0;
    cfg->min_free_disk_mb = 50;
    cfg->allowed_extensions[0] = '\0';
    cfg->blocked_extensions[0] = '\0';
    cfg->sanitize_filename = true;
    cfg->io_buffer_size_kb = 256;
    cfg->disk_flush_interval_kb = 0;

    /* [transfer] */
    cfg->download_speed_limit_kbps = 0;
    cfg->upload_speed_limit_kbps = 0;
    cfg->total_download_limit_kbps = 0;
    cfg->total_upload_limit_kbps = 0;
    cfg->enable_etag = true;
    cfg->cache_control_max_age = 0;

    /* [security] */
    cfg->enable_auth = false;
    str_copy(cfg->auth_username, sizeof(cfg->auth_username), "admin");
    cfg->auth_password[0] = '\0';
    cfg->auth_protect_upload_only = false;
    str_copy(cfg->ip_filter_mode, sizeof(cfg->ip_filter_mode), "off");
    str_copy(cfg->ip_whitelist, sizeof(cfg->ip_whitelist), "127.0.0.1,::1");
    cfg->ip_blacklist[0] = '\0';
    cfg->enable_cors = false;
    str_copy(cfg->cors_allow_origin, sizeof(cfg->cors_allow_origin), "*");
    cfg->send_security_headers = true;

    /* [web] */
    str_copy(cfg->web_title, sizeof(cfg->web_title), "局域网文件互传");
    str_copy(cfg->web_theme, sizeof(cfg->web_theme), "auto");
    cfg->show_server_info = true;
    cfg->show_file_size = true;
    cfg->show_file_mtime = true;
    cfg->show_file_ext_badge = true;
    str_copy(cfg->date_time_format, sizeof(cfg->date_time_format), "%Y-%m-%d %H:%M:%S");
    cfg->page_footer[0] = '\0';

    /* [console] */
    cfg->enable_dashboard = true;
    cfg->enable_color = true;
    cfg->refresh_interval_ms = 500;
    cfg->show_config_panel = true;
    cfg->show_network_panel = true;
    cfg->show_transfers_panel = true;
    cfg->show_clients_panel = true;
    cfg->show_logs_panel = true;
    cfg->max_visible_transfers = 8;
    cfg->max_visible_clients = 8;
    cfg->max_visible_logs = 12;
    str_copy(cfg->log_level, sizeof(cfg->log_level), "info");
    cfg->log_user_agent = true;
    cfg->log_to_file = false;
    str_copy(cfg->log_file_path, sizeof(cfg->log_file_path), "__LANSHARE_ACCESS__.log");
    cfg->open_browser_on_start = false;
    cfg->pause_on_exit = true;
    str_copy(cfg->console_title, sizeof(cfg->console_title), "LAN File Share Server");

    resolve_full_path_u8(cfg->root_dir, cfg->resolved_root, sizeof(cfg->resolved_root));
}

static char *trim_inplace(char *s) {
    while (*s && ((unsigned char)*s <= ' ')) s++;
    size_t n = strlen(s);
    while (n > 0 && ((unsigned char)s[n - 1] <= ' ')) s[--n] = '\0';
    return s;
}

static bool parse_bool_val(const char *s, bool *out) {
    if (!str_icmp(s, "1") || !str_icmp(s, "true") || !str_icmp(s, "yes") ||
        !str_icmp(s, "on") || !str_icmp(s, "y") || !str_icmp(s, "enable") || !str_icmp(s, "enabled")) {
        *out = true; return true;
    }
    if (!str_icmp(s, "0") || !str_icmp(s, "false") || !str_icmp(s, "no") ||
        !str_icmp(s, "off") || !str_icmp(s, "n") || !str_icmp(s, "disable") || !str_icmp(s, "disabled")) {
        *out = false; return true;
    }
    return false;
}

void config_load(Config *cfg, const char *cli_path, char *warn_buf, size_t warn_sz) {
    config_set_defaults(cfg);
    if (warn_buf && warn_sz > 0) warn_buf[0] = '\0';

    char target[MAX_PATH_U8];
    if (cli_path && *cli_path) {
        str_copy(target, sizeof(target), cli_path);
    } else {
        str_copy(target, sizeof(target), CONFIG_FILENAME);
    }
    resolve_full_path_u8(target, cfg->config_source_path, sizeof(cfg->config_source_path));

    /* STRICT RULE: If config file does NOT exist, DO NOT create it! */
    if (!file_exists_u8(cfg->config_source_path) || is_dir_u8(cfg->config_source_path)) {
        cfg->config_loaded = false;
        return;
    }

    wchar_t *wpath = utf8_to_wide(cfg->config_source_path);
    FILE *fp = wpath ? _wfopen(wpath, L"rb") : NULL;
    free(wpath);
    if (!fp) {
        cfg->config_loaded = false;
        return;
    }

    char line[2048];
    int lineno = 0;
    int loaded = 0;
    while (fgets(line, sizeof(line), fp)) {
        lineno++;
        char *p = line;
        if (lineno == 1 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
            p += 3; /* strip UTF-8 BOM */
        }
        p = trim_inplace(p);
        if (!*p || *p == '#' || *p == ';') continue;
        if (*p == '[' && p[strlen(p) - 1] == ']') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trim_inplace(p);
        char *val = trim_inplace(eq + 1);
        size_t vlen = strlen(val);
        if (vlen >= 2 && ((val[0] == '"' && val[vlen - 1] == '"') || (val[0] == '\'' && val[vlen - 1] == '\''))) {
            val[vlen - 1] = '\0';
            val++;
        }

        bool found = false;
        for (int i = 0; i < NUM_CONFIG_FIELDS; i++) {
            if (str_icmp(key, CONFIG_FIELDS[i].key) == 0) {
                found = true;
                char *base = (char *)cfg + CONFIG_FIELDS[i].offset;
                if (CONFIG_FIELDS[i].type == FT_BOOL) {
                    bool bv = false;
                    if (parse_bool_val(val, &bv)) { *(bool *)base = bv; loaded++; }
                } else if (CONFIG_FIELDS[i].type == FT_INT) {
                    char *endp = NULL;
                    long iv = strtol(val, &endp, 10);
                    if (endp && endp != val) { *(int *)base = (int)iv; loaded++; }
                } else {
                    str_copy(base, CONFIG_FIELDS[i].size, val);
                    loaded++;
                }
                break;
            }
        }
        if (!found && warn_buf && warn_sz > 0 && warn_buf[0] == '\0') {
            snprintf(warn_buf, warn_sz, "未知配置项(第%d行): %s", lineno, key);
        }
    }
    fclose(fp);

    /* Sanitize bounds & enums */
    if (cfg->port < 1) cfg->port = 1;
    if (cfg->port > 65535) cfg->port = 65535;
    if (cfg->ipv4_port < 0 || cfg->ipv4_port > 65535) cfg->ipv4_port = 0;
    if (cfg->ipv6_port < 0 || cfg->ipv6_port > 65535) cfg->ipv6_port = 0;
    if (cfg->max_connections < 1) cfg->max_connections = 1;
    if (cfg->max_connections > 2048) cfg->max_connections = 2048;
    if (cfg->max_connections_per_ip < 0) cfg->max_connections_per_ip = 0;
    if (cfg->socket_timeout_sec < 3) cfg->socket_timeout_sec = 3;
    if (cfg->keep_alive_timeout_sec < 1) cfg->keep_alive_timeout_sec = 1;
    if (cfg->io_buffer_size_kb < 4) cfg->io_buffer_size_kb = 4;
    if (cfg->io_buffer_size_kb > 4096) cfg->io_buffer_size_kb = 4096;
    if (cfg->refresh_interval_ms < 150) cfg->refresh_interval_ms = 150;
    if (cfg->refresh_interval_ms > 10000) cfg->refresh_interval_ms = 10000;

    if (str_icmp(cfg->default_sort_by, "name") && str_icmp(cfg->default_sort_by, "size") &&
        str_icmp(cfg->default_sort_by, "mtime") && str_icmp(cfg->default_sort_by, "ext")) {
        str_copy(cfg->default_sort_by, sizeof(cfg->default_sort_by), "name");
    }
    if (str_icmp(cfg->default_sort_order, "asc") && str_icmp(cfg->default_sort_order, "desc")) {
        str_copy(cfg->default_sort_order, sizeof(cfg->default_sort_order), "asc");
    }
    if (str_icmp(cfg->upload_conflict_policy, "rename") && str_icmp(cfg->upload_conflict_policy, "overwrite") &&
        str_icmp(cfg->upload_conflict_policy, "reject")) {
        str_copy(cfg->upload_conflict_policy, sizeof(cfg->upload_conflict_policy), "rename");
    }
    if (str_icmp(cfg->ip_filter_mode, "off") && str_icmp(cfg->ip_filter_mode, "whitelist") &&
        str_icmp(cfg->ip_filter_mode, "blacklist")) {
        str_copy(cfg->ip_filter_mode, sizeof(cfg->ip_filter_mode), "off");
    }
    if (str_icmp(cfg->web_theme, "auto") && str_icmp(cfg->web_theme, "light") &&
        str_icmp(cfg->web_theme, "dark")) {
        str_copy(cfg->web_theme, sizeof(cfg->web_theme), "auto");
    }

    resolve_full_path_u8(cfg->root_dir, cfg->resolved_root, sizeof(cfg->resolved_root));
    cfg->config_loaded = true;
    cfg->config_loaded_keys = loaded;
}

bool config_generate_file(const char *target_path) {
    Config def;
    config_set_defaults(&def);
    wchar_t *wpath = utf8_to_wide(target_path);
    FILE *fp = wpath ? _wfopen(wpath, L"wb") : NULL;
    free(wpath);
    if (!fp) return false;

    fprintf(fp, "# ==============================================================================\n");
    fprintf(fp, "#  %s 配置文件 (%s)\n", APP_NAME, CONFIG_FILENAME);
    fprintf(fp, "#  Python 版与 C 语言版共用此配置格式；不存在本文件时程序不会自动创建。\n");
    fprintf(fp, "# ==============================================================================\n\n");

    const char *cur_sec = "";
    for (int i = 0; i < NUM_CONFIG_FIELDS; i++) {
        const ConfigFieldDesc *f = &CONFIG_FIELDS[i];
        if (strcmp(cur_sec, f->section) != 0) {
            if (*cur_sec) fprintf(fp, "\n");
            fprintf(fp, "[%s]\n", f->section);
            cur_sec = f->section;
        }
        fprintf(fp, "# %s\n", f->comment);
        const char *base = (const char *)&def + f->offset;
        if (f->type == FT_BOOL) {
            fprintf(fp, "%s = %s\n", f->key, (*(const bool *)base) ? "true" : "false");
        } else if (f->type == FT_INT) {
            fprintf(fp, "%s = %d\n", f->key, *(const int *)base);
        } else {
            fprintf(fp, "%s = %s\n", f->key, base);
        }
    }
    fclose(fp);
    return true;
}

int config_effective_ipv4_port(const Config *cfg) {
    return cfg->ipv4_port > 0 ? cfg->ipv4_port : cfg->port;
}

int config_effective_ipv6_port(const Config *cfg) {
    return cfg->ipv6_port > 0 ? cfg->ipv6_port : cfg->port;
}

size_t config_io_chunk_bytes(const Config *cfg) {
    int kb = cfg->io_buffer_size_kb;
    if (kb < 4) kb = 4;
    if (kb > 4096) kb = 4096;
    return (size_t)kb * 1024;
}

int config_log_level_num(const Config *cfg) {
    if (!str_icmp(cfg->log_level, "debug")) return LOG_LV_DEBUG;
    if (!str_icmp(cfg->log_level, "warn") || !str_icmp(cfg->log_level, "warning")) return LOG_LV_WARN;
    if (!str_icmp(cfg->log_level, "error")) return LOG_LV_ERROR;
    return LOG_LV_INFO;
}

int config_dump_all_lines(const Config *cfg, char out_lines[][256], int max_lines) {
    int cnt = 0;
    const char *cur_sec = "";
    for (int i = 0; i < NUM_CONFIG_FIELDS && cnt < max_lines; i++) {
        const ConfigFieldDesc *f = &CONFIG_FIELDS[i];
        if (strcmp(cur_sec, f->section) != 0) {
            snprintf(out_lines[cnt++], 256, " [%s]", f->section);
            cur_sec = f->section;
            if (cnt >= max_lines) break;
        }
        const char *base = (const char *)cfg + f->offset;
        char val_s[128];
        if (strcmp(f->key, "auth_password") == 0 && base[0] != '\0') {
            str_copy(val_s, sizeof(val_s), "******");
        } else if (f->type == FT_BOOL) {
            str_copy(val_s, sizeof(val_s), (*(const bool *)base) ? "true" : "false");
        } else if (f->type == FT_INT) {
            snprintf(val_s, sizeof(val_s), "%d", *(const int *)base);
        } else {
            str_copy(val_s, sizeof(val_s), base[0] ? base : "(空)");
        }
        snprintf(out_lines[cnt++], 256, "   %-26s = %-16s  # %s", f->key, val_s, f->comment);
    }
    return cnt;
}

/* ============================================================================
 *  Network Address Helpers & Local IPv4/IPv6 Discovery
 * ============================================================================ */

void normalize_ip(const char *raw, char *out, size_t sz) {
    if (!raw || !*raw) { str_copy(out, sz, "unknown"); return; }
    const char *p = raw;
    if (str_istarts(p, "::ffff:") && strchr(p + 7, '.') != NULL) {
        p += 7;
    }
    str_copy(out, sz, p);
    char *pct = strchr(out, '%');
    if (pct) *pct = '\0';
}

bool is_ipv6_str(const char *ip) {
    return ip && strchr(ip, ':') != NULL;
}

void parse_user_agent(const char *ua, char *out, size_t sz) {
    if (!ua || !*ua) { str_copy(out, sz, "Unknown"); return; }
    char low[512];
    size_t n = strlen(ua);
    if (n >= sizeof(low)) n = sizeof(low) - 1;
    for (size_t i = 0; i < n; i++) low[i] = (char)tolower((unsigned char)ua[i]);
    low[n] = '\0';

    if (strstr(low, "curl/")) { str_copy(out, sz, "curl"); return; }
    if (strstr(low, "wget/")) { str_copy(out, sz, "wget"); return; }
    if (strstr(low, "python") || strstr(low, "urllib")) { str_copy(out, sz, "Python"); return; }
    if (strstr(low, "powershell")) { str_copy(out, sz, "PowerShell"); return; }

    const char *os_s = "Other";
    if (strstr(low, "windows")) os_s = "Win";
    else if (strstr(low, "android")) os_s = "Android";
    else if (strstr(low, "iphone") || strstr(low, "ipad") || strstr(low, "ios")) os_s = "iOS";
    else if (strstr(low, "mac os") || strstr(low, "macintosh")) os_s = "macOS";
    else if (strstr(low, "linux")) os_s = "Linux";

    const char *br_s = "HTTP";
    if (strstr(low, "edg/") || strstr(low, "edge/")) br_s = "Edge";
    else if (strstr(low, "micromessenger")) br_s = "WeChat";
    else if (strstr(low, "chrome/") || strstr(low, "crios/")) br_s = "Chrome";
    else if (strstr(low, "firefox/") || strstr(low, "fxios/")) br_s = "Firefox";
    else if (strstr(low, "safari/")) br_s = "Safari";

    snprintf(out, sz, "%s/%s", os_s, br_s);
}

static bool has_ip(char list[][64], int cnt, const char *ip) {
    for (int i = 0; i < cnt; i++) {
        if (str_icmp(list[i], ip) == 0) return true;
    }
    return false;
}

void detect_local_ips(char v4[][64], int *v4_n, int max_v4, char v6[][64], int *v6_n, int max_v6) {
    *v4_n = 0;
    *v6_n = 0;
    char v6_link[16][64];
    int v6_link_n = 0;

    ULONG buf_len = 32768;
    IP_ADAPTER_ADDRESSES *addrs = (IP_ADAPTER_ADDRESSES *)malloc(buf_len);
    if (addrs) {
        ULONG ret = GetAdaptersAddresses(AF_UNSPEC,
                                         GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                         NULL, addrs, &buf_len);
        if (ret == ERROR_BUFFER_OVERFLOW) {
            free(addrs);
            addrs = (IP_ADAPTER_ADDRESSES *)malloc(buf_len);
            if (addrs) {
                ret = GetAdaptersAddresses(AF_UNSPEC,
                                           GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                           NULL, addrs, &buf_len);
            }
        }
        if (addrs && ret == NO_ERROR) {
            for (IP_ADAPTER_ADDRESSES *a = addrs; a; a = a->Next) {
                if (a->OperStatus != IfOperStatusUp) continue;
                if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
                for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next) {
                    SOCKADDR *sa = u->Address.lpSockaddr;
                    if (!sa) continue;
                    char ipbuf[64] = {0};
                    if (sa->sa_family == AF_INET) {
                        SOCKADDR_IN *sin = (SOCKADDR_IN *)sa;
                        if (inet_ntop(AF_INET, &sin->sin_addr, ipbuf, sizeof(ipbuf))) {
                            if (strncmp(ipbuf, "127.", 4) != 0 && strncmp(ipbuf, "169.254.", 8) != 0) {
                                if (*v4_n < max_v4 - 1 && !has_ip(v4, *v4_n, ipbuf)) {
                                    str_copy(v4[(*v4_n)++], 64, ipbuf);
                                }
                            }
                        }
                    } else if (sa->sa_family == AF_INET6) {
                        SOCKADDR_IN6 *sin6 = (SOCKADDR_IN6 *)sa;
                        if (inet_ntop(AF_INET6, &sin6->sin6_addr, ipbuf, sizeof(ipbuf))) {
                            if (strcmp(ipbuf, "::1") != 0 && strcmp(ipbuf, "::") != 0) {
                                if (str_istarts(ipbuf, "fe80:")) {
                                    if (v6_link_n < 16 && !has_ip(v6_link, v6_link_n, ipbuf)) {
                                        str_copy(v6_link[v6_link_n++], 64, ipbuf);
                                    }
                                } else {
                                    if (*v6_n < max_v6 - 1 && !has_ip(v6, *v6_n, ipbuf)) {
                                        str_copy(v6[(*v6_n)++], 64, ipbuf);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        free(addrs);
    }

    for (int i = 0; i < v6_link_n && *v6_n < max_v6 - 1; i++) {
        if (!has_ip(v6, *v6_n, v6_link[i])) {
            str_copy(v6[(*v6_n)++], 64, v6_link[i]);
        }
    }
    if (*v4_n < max_v4 && !has_ip(v4, *v4_n, "127.0.0.1")) {
        str_copy(v4[(*v4_n)++], 64, "127.0.0.1");
    }
    if (*v6_n < max_v6 && !has_ip(v6, *v6_n, "::1")) {
        str_copy(v6[(*v6_n)++], 64, "::1");
    }
}

/* ============================================================================
 *  Security, Wildcard, Base64, Filesystem & Path Validation
 * ============================================================================ */

bool wildcard_match_ci(const char *pat, const char *str) {
    const char *star = NULL, *ss = str;
    while (*str) {
        if (*pat == '*') { star = pat++; ss = str; }
        else if (*pat == '?' || tolower((unsigned char)*pat) == tolower((unsigned char)*str)) {
            pat++; str++;
        } else if (star) {
            pat = star + 1; str = ++ss;
        } else return false;
    }
    while (*pat == '*') pat++;
    return *pat == '\0';
}

static bool ip_matches_csv(const char *ip, const char *csv) {
    if (!csv || !*csv) return false;
    char copy[MAX_CSV];
    str_copy(copy, sizeof(copy), csv);
    char *p = copy;
    while (*p) {
        char *comma = strchr(p, ',');
        if (comma) *comma = '\0';
        char *rule = trim_inplace(p);
        size_t rlen = strlen(rule);
        if (rlen > 0) {
            if (strcmp(rule, "*") == 0 || str_icmp(ip, rule) == 0) return true;
            if ((rule[rlen - 1] == '.' || rule[rlen - 1] == ':') && str_istarts(ip, rule)) return true;
            if (strchr(rule, '*') && wildcard_match_ci(rule, ip)) return true;
        }
        if (!comma) break;
        p = comma + 1;
    }
    return false;
}

bool check_ip_allowed(const char *client_ip, const Config *cfg) {
    if (str_icmp(cfg->ip_filter_mode, "whitelist") == 0) {
        return ip_matches_csv(client_ip, cfg->ip_whitelist);
    }
    if (str_icmp(cfg->ip_filter_mode, "blacklist") == 0) {
        return !ip_matches_csv(client_ip, cfg->ip_blacklist);
    }
    return true;
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static size_t base64_decode(const char *src, char *dst, size_t dst_sz) {
    size_t di = 0;
    uint32_t val = 0;
    int bits = -8;
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        if (*p == '=') break;
        int d = b64_val(*p);
        if (d < 0) continue;
        val = (val << 6) | (uint32_t)d;
        bits += 6;
        if (bits >= 0) {
            if (di + 1 < dst_sz) dst[di++] = (char)((val >> bits) & 0xFF);
            bits -= 8;
        }
    }
    if (dst_sz > 0) dst[di] = '\0';
    return di;
}

bool check_basic_auth(const char *auth_hdr, const Config *cfg, bool is_write) {
    if (!cfg->enable_auth) return true;
    if (cfg->auth_protect_upload_only && !is_write) return true;
    if (!auth_hdr || !str_istarts(auth_hdr, "basic ")) return false;
    char decoded[512];
    base64_decode(auth_hdr + 6, decoded, sizeof(decoded));
    char *colon = strchr(decoded, ':');
    if (!colon) return false;
    *colon = '\0';
    return strcmp(decoded, cfg->auth_username) == 0 && strcmp(colon + 1, cfg->auth_password) == 0;
}

bool file_exists_u8(const char *path) {
    wchar_t *w = utf8_to_wide(path);
    if (!w) return false;
    DWORD attr = GetFileAttributesW(w);
    free(w);
    return attr != INVALID_FILE_ATTRIBUTES;
}

bool is_dir_u8(const char *path) {
    wchar_t *w = utf8_to_wide(path);
    if (!w) return false;
    DWORD attr = GetFileAttributesW(w);
    free(w);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool is_symlink_u8(const char *path) {
    wchar_t *w = utf8_to_wide(path);
    if (!w) return false;
    DWORD attr = GetFileAttributesW(w);
    free(w);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT);
}

bool is_hidden_win_u8(const char *path) {
    wchar_t *w = utf8_to_wide(path);
    if (!w) return false;
    DWORD attr = GetFileAttributesW(w);
    free(w);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_HIDDEN);
}

static time_t filetime_to_time_t(FILETIME ft) {
    ULARGE_INTEGER ull;
    ull.LowPart = ft.dwLowDateTime;
    ull.HighPart = ft.dwHighDateTime;
    if (ull.QuadPart < 116444736000000000ULL) return 0;
    return (time_t)((ull.QuadPart - 116444736000000000ULL) / 10000000ULL);
}

bool get_file_stat_u8(const char *path, int64_t *size_out, time_t *mtime_out, bool *is_dir_out) {
    wchar_t *w = utf8_to_wide(path);
    if (!w) return false;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    BOOL ok = GetFileAttributesExW(w, GetFileExInfoStandard, &fad);
    free(w);
    if (!ok) return false;
    if (is_dir_out) *is_dir_out = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (size_out) {
        LARGE_INTEGER li;
        li.HighPart = (LONG)fad.nFileSizeHigh;
        li.LowPart = fad.nFileSizeLow;
        *size_out = li.QuadPart;
    }
    if (mtime_out) *mtime_out = filetime_to_time_t(fad.ftLastWriteTime);
    return true;
}

bool get_free_disk_u8(const char *dir_path, uint64_t *free_bytes) {
    wchar_t *w = utf8_to_wide(dir_path);
    if (!w) return false;
    ULARGE_INTEGER avail;
    BOOL ok = GetDiskFreeSpaceExW(w, &avail, NULL, NULL);
    free(w);
    if (!ok) return false;
    *free_bytes = avail.QuadPart;
    return true;
}

bool mkdir_recursive_u8(const char *dir_path) {
    if (is_dir_u8(dir_path)) return true;
    char tmp[MAX_PATH_U8];
    str_copy(tmp, sizeof(tmp), dir_path);
    for (char *p = tmp + 3; *p; p++) {
        if (*p == '\\' || *p == '/') {
            char saved = *p;
            *p = '\0';
            if (!is_dir_u8(tmp)) {
                wchar_t *w = utf8_to_wide(tmp);
                if (w) { CreateDirectoryW(w, NULL); free(w); }
            }
            *p = saved;
        }
    }
    wchar_t *w = utf8_to_wide(tmp);
    if (!w) return false;
    BOOL ok = CreateDirectoryW(w, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
    free(w);
    return ok != FALSE;
}

static bool is_windows_reserved_name(const char *name) {
    char stem[32];
    const char *dot = strchr(name, '.');
    size_t len = dot ? (size_t)(dot - name) : strlen(name);
    if (len == 0 || len >= sizeof(stem)) return false;
    memcpy(stem, name, len);
    stem[len] = '\0';
    static const char *res[] = {
        "CON","PRN","AUX","NUL",
        "COM1","COM2","COM3","COM4","COM5","COM6","COM7","COM8","COM9",
        "LPT1","LPT2","LPT3","LPT4","LPT5","LPT6","LPT7","LPT8","LPT9"
    };
    for (size_t i = 0; i < sizeof(res) / sizeof(res[0]); i++) {
        if (str_icmp(stem, res[i]) == 0) return true;
    }
    return false;
}

bool sanitize_filename_u8(const char *raw, bool do_sanitize, char *out, size_t out_sz) {
    if (!raw || !out || out_sz < 4) return false;
    /* Take basename after last slash or backslash */
    const char *base = raw;
    for (const char *p = raw; *p; p++) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    char tmp[512];
    size_t j = 0;
    for (const char *p = base; *p && j + 1 < sizeof(tmp); p++) {
        unsigned char c = (unsigned char)*p;
        if (do_sanitize) {
            if (c < 32 || c == '<' || c == '>' || c == ':' || c == '"' || c == '|' || c == '?' || c == '*') {
                tmp[j++] = '_';
            } else {
                tmp[j++] = (char)c;
            }
        } else {
            if (c != 0) tmp[j++] = (char)c;
        }
    }
    tmp[j] = '\0';
    char *trimmed = trim_inplace(tmp);
    if (do_sanitize) {
        size_t n = strlen(trimmed);
        while (n > 0 && (trimmed[n - 1] == '.' || trimmed[n - 1] == ' ')) trimmed[--n] = '\0';
    }
    if (!*trimmed || strcmp(trimmed, ".") == 0 || strcmp(trimmed, "..") == 0) {
        out[0] = '\0';
        return false;
    }
    if (do_sanitize && is_windows_reserved_name(trimmed)) {
        snprintf(out, out_sz, "_%s", trimmed);
    } else {
        str_copy(out, out_sz, trimmed);
    }
    return true;
}

static bool ext_in_csv(const char *ext, const char *csv) {
    if (!csv || !*csv) return false;
    char copy[MAX_CSV];
    str_copy(copy, sizeof(copy), csv);
    char *p = copy;
    while (*p) {
        char *comma = strchr(p, ',');
        if (comma) *comma = '\0';
        char *tok = trim_inplace(p);
        if (*tok) {
            char norm[64];
            if (tok[0] == '.') str_copy(norm, sizeof(norm), tok);
            else snprintf(norm, sizeof(norm), ".%s", tok);
            if (str_icmp(ext, norm) == 0) return true;
        }
        if (!comma) break;
        p = comma + 1;
    }
    return false;
}

bool check_extension_allowed(const char *filename, const Config *cfg, char *err_buf, size_t err_sz) {
    const char *dot = strrchr(filename, '.');
    const char *ext = dot ? dot : "";
    if (cfg->allowed_extensions[0] != '\0') {
        if (!*ext || !ext_in_csv(ext, cfg->allowed_extensions)) {
            snprintf(err_buf, err_sz, "扩展名 %s 不在允许白名单中", *ext ? ext : "(无)");
            return false;
        }
    }
    if (cfg->blocked_extensions[0] != '\0' && *ext) {
        if (ext_in_csv(ext, cfg->blocked_extensions)) {
            snprintf(err_buf, err_sz, "扩展名 %s 已被禁止上传", ext);
            return false;
        }
    }
    return true;
}

bool resolve_safe_path(const char *root_dir, const char *rel_url, const Config *cfg, char *out, size_t out_sz) {
    char root_abs[MAX_PATH_U8];
    resolve_full_path_u8(root_dir, root_abs, sizeof(root_abs));

    char rel_copy[MAX_PATH_U8];
    str_copy(rel_copy, sizeof(rel_copy), rel_url ? rel_url : "");
    for (char *p = rel_copy; *p; p++) {
        if (*p == '\\') *p = '/';
    }

    char combined[MAX_PATH_U8];
    str_copy(combined, sizeof(combined), root_abs);
    int seg_count = 0;

    char *p = rel_copy;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *slash = strchr(p, '/');
        if (slash) *slash = '\0';
        if (strcmp(p, "..") == 0) return false;
        if (strcmp(p, ".") != 0 && *p) {
            seg_count++;
            if (seg_count > 1 && !cfg->allow_subdirectories) return false;
            size_t clen = strlen(combined);
            if (clen > 0 && combined[clen - 1] != '\\') {
                if (clen + 1 >= sizeof(combined)) return false;
                combined[clen++] = '\\';
                combined[clen] = '\0';
            }
            if (clen + strlen(p) + 1 >= sizeof(combined)) return false;
            strcat(combined, p);
            if (!cfg->follow_symlinks && is_symlink_u8(combined)) return false;
        }
        if (!slash) break;
        p = slash + 1;
    }

    char resolved[MAX_PATH_U8];
    resolve_full_path_u8(combined, resolved, sizeof(resolved));

    /* Verify resolved path is strictly inside or equal to root_abs (case-insensitive on Windows) */
    size_t rlen = strlen(root_abs);
    if (!str_istarts(resolved, root_abs)) return false;
    if (resolved[rlen] != '\0' && resolved[rlen] != '\\' && root_abs[rlen - 1] != '\\') {
        return false;
    }

    str_copy(out, out_sz, resolved);
    return true;
}

bool should_hide_entry(const char *name, const char *full_path, const Config *cfg, const char *self_exec_path) {
    char abs_p[MAX_PATH_U8];
    resolve_full_path_u8(full_path, abs_p, sizeof(abs_p));

    if (cfg->hide_config_file) {
        if (str_icmp(name, CONFIG_FILENAME) == 0) return true;
        if (cfg->config_source_path[0] && str_icmp(abs_p, cfg->config_source_path) == 0) return true;
        if (cfg->log_to_file && cfg->log_file_path[0]) {
            char lp[MAX_PATH_U8];
            resolve_full_path_u8(cfg->log_file_path, lp, sizeof(lp));
            if (str_icmp(abs_p, lp) == 0) return true;
        }
    }
    if (cfg->hide_self_executable && self_exec_path && self_exec_path[0]) {
        if (str_icmp(abs_p, self_exec_path) == 0) return true;
    }
    if (!cfg->show_hidden_files) {
        if (name[0] == '.' || is_hidden_win_u8(abs_p)) return true;
    }
    if (cfg->exclude_patterns[0] != '\0') {
        char copy[MAX_CSV];
        str_copy(copy, sizeof(copy), cfg->exclude_patterns);
        char *p = copy;
        while (*p) {
            char *comma = strchr(p, ',');
            if (comma) *comma = '\0';
            char *pat = trim_inplace(p);
            if (*pat && wildcard_match_ci(pat, name)) return true;
            if (!comma) break;
            p = comma + 1;
        }
    }
    return false;
}

bool pick_upload_destination(const char *dest_dir, const char *filename, const char *policy,
                             char *final_path, size_t fp_sz, char *final_name, size_t fn_sz,
                             char *err_buf, size_t err_sz) {
    snprintf(final_path, fp_sz, "%s\\%s", dest_dir, filename);
    str_copy(final_name, fn_sz, filename);
    if (!file_exists_u8(final_path)) return true;
    if (str_icmp(policy, "overwrite") == 0) return true;
    if (str_icmp(policy, "reject") == 0) {
        snprintf(err_buf, err_sz, "目标文件已存在且策略为拒绝覆盖: %s", filename);
        return false;
    }
    /* rename policy */
    const char *dot = strrchr(filename, '.');
    char stem[384], ext[128];
    if (dot && dot != filename) {
        size_t sl = (size_t)(dot - filename);
        if (sl >= sizeof(stem)) sl = sizeof(stem) - 1;
        memcpy(stem, filename, sl);
        stem[sl] = '\0';
        str_copy(ext, sizeof(ext), dot);
    } else {
        str_copy(stem, sizeof(stem), filename);
        ext[0] = '\0';
    }
    for (int i = 1; i < 10000; i++) {
        snprintf(final_name, fn_sz, "%s (%d)%s", stem, i, ext);
        snprintf(final_path, fp_sz, "%s\\%s", dest_dir, final_name);
        if (!file_exists_u8(final_path)) return true;
    }
    str_copy(err_buf, err_sz, "重命名编号超出上限");
    return false;
}

/* ============================================================================
 *  MIME Types, URL Encoding/Decoding, Content-Disposition, JSON/HTML Escaping
 * ============================================================================ */

const char *guess_mime_type(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    static const struct { const char *ext; const char *mime; } table[] = {
        {".html", "text/html; charset=utf-8"}, {".htm", "text/html; charset=utf-8"},
        {".css", "text/css; charset=utf-8"}, {".js", "application/javascript; charset=utf-8"},
        {".json", "application/json; charset=utf-8"}, {".xml", "application/xml; charset=utf-8"},
        {".txt", "text/plain; charset=utf-8"}, {".md", "text/plain; charset=utf-8"},
        {".log", "text/plain; charset=utf-8"}, {".ini", "text/plain; charset=utf-8"},
        {".conf", "text/plain; charset=utf-8"}, {".csv", "text/csv; charset=utf-8"},
        {".yaml", "text/plain; charset=utf-8"}, {".yml", "text/plain; charset=utf-8"},
        {".py", "text/plain; charset=utf-8"}, {".c", "text/plain; charset=utf-8"},
        {".h", "text/plain; charset=utf-8"}, {".cpp", "text/plain; charset=utf-8"},
        {".ts", "text/plain; charset=utf-8"}, {".ps1", "text/plain; charset=utf-8"},
        {".sh", "text/plain; charset=utf-8"}, {".bat", "text/plain; charset=utf-8"},
        {".png", "image/png"}, {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"},
        {".gif", "image/gif"}, {".webp", "image/webp"}, {".svg", "image/svg+xml"},
        {".bmp", "image/bmp"}, {".ico", "image/x-icon"}, {".avif", "image/avif"},
        {".mp4", "video/mp4"}, {".webm", "video/webm"}, {".mkv", "video/x-matroska"},
        {".mov", "video/quicktime"}, {".avi", "video/x-msvideo"}, {".m4v", "video/mp4"},
        {".mp3", "audio/mpeg"}, {".wav", "audio/wav"}, {".ogg", "audio/ogg"},
        {".flac", "audio/flac"}, {".aac", "audio/aac"}, {".m4a", "audio/mp4"},
        {".pdf", "application/pdf"}, {".zip", "application/zip"},
        {".gz", "application/gzip"}, {".tar", "application/x-tar"},
        {".7z", "application/x-7z-compressed"}, {".rar", "application/vnd.rar"},
        {".wasm", "application/wasm"},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (str_icmp(dot, table[i].ext) == 0) return table[i].mime;
    }
    return "application/octet-stream";
}

bool is_previewable_ext(const char *ext) {
    if (!ext || !*ext) return false;
    static const char *exts[] = {
        ".png",".jpg",".jpeg",".gif",".webp",".svg",".bmp",".ico",".avif",
        ".mp4",".webm",".ogg",".mov",".m4v",".mp3",".wav",".flac",".aac",".m4a",
        ".pdf",".txt",".md",".log",".json",".xml",".csv",".ini",".conf",
        ".yaml",".yml",".py",".c",".h",".cpp",".js",".ts",".css",".html",
        ".sh",".bat",".ps1",".sql",".java",".go",".rs"
    };
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        if (str_icmp(ext, exts[i]) == 0) return true;
    }
    return false;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void url_decode(const char *src, char *dst, size_t dst_sz) {
    if (!dst || dst_sz == 0) return;
    size_t di = 0;
    for (const char *p = src; p && *p && di + 1 < dst_sz; p++) {
        if (*p == '%' && p[1] && p[2]) {
            int hi = hex_val(p[1]), lo = hex_val(p[2]);
            if (hi >= 0 && lo >= 0) {
                char ch = (char)((hi << 4) | lo);
                if (ch != '\0') dst[di++] = ch;
                p += 2;
                continue;
            }
        }
        dst[di++] = *p;
    }
    dst[di] = '\0';
}

void url_encode(const char *src, char *dst, size_t dst_sz, bool keep_slash) {
    static const char hex[] = "0123456789ABCDEF";
    size_t di = 0;
    for (const unsigned char *p = (const unsigned char *)src; p && *p; p++) {
        unsigned char c = *p;
        bool safe = (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || (keep_slash && c == '/'));
        if (safe) {
            if (di + 1 < dst_sz) dst[di++] = (char)c;
        } else {
            if (di + 3 < dst_sz) {
                dst[di++] = '%';
                dst[di++] = hex[(c >> 4) & 0xF];
                dst[di++] = hex[c & 0xF];
            }
        }
    }
    if (dst_sz > 0) dst[di] = '\0';
}

void make_content_disposition(const char *filename, bool force_attachment, char *out, size_t out_sz) {
    char ascii[256];
    size_t ai = 0;
    for (const unsigned char *p = (const unsigned char *)filename; *p && ai + 1 < sizeof(ascii); p++) {
        unsigned char c = *p;
        if (c >= 0x20 && c <= 0x7E && c != '"' && c != '\\') ascii[ai++] = (char)c;
        else ascii[ai++] = '_';
    }
    ascii[ai] = '\0';
    char enc[1024];
    url_encode(filename, enc, sizeof(enc), false);
    snprintf(out, out_sz, "%s; filename=\"%s\"; filename*=UTF-8''%s",
             force_attachment ? "attachment" : "inline", ascii, enc);
}

void json_escape_append(char **buf, size_t *len, size_t *cap, const char *s) {
    buf_append(buf, len, cap, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
        unsigned char c = *p;
        if (c == '"') buf_append(buf, len, cap, "\\\"", 2);
        else if (c == '\\') buf_append(buf, len, cap, "\\\\", 2);
        else if (c == '\b') buf_append(buf, len, cap, "\\b", 2);
        else if (c == '\f') buf_append(buf, len, cap, "\\f", 2);
        else if (c == '\n') buf_append(buf, len, cap, "\\n", 2);
        else if (c == '\r') buf_append(buf, len, cap, "\\r", 2);
        else if (c == '\t') buf_append(buf, len, cap, "\\t", 2);
        else if (c == '/' && p > (const unsigned char *)s && p[-1] == '<') {
            /* Prevent </script> injection in inline JSON */
            buf_append(buf, len, cap, "\\/", 2);
        } else if (c < 0x20) {
            char u[8];
            snprintf(u, sizeof(u), "\\u%04x", c);
            buf_append(buf, len, cap, u, 6);
        } else {
            buf_append(buf, len, cap, (const char *)p, 1);
        }
    }
    buf_append(buf, len, cap, "\"", 1);
}

void html_escape(const char *src, char *dst, size_t dst_sz) {
    size_t di = 0;
    for (const char *p = src; p && *p && di + 7 < dst_sz; p++) {
        if (*p == '&') { memcpy(dst + di, "&amp;", 5); di += 5; }
        else if (*p == '<') { memcpy(dst + di, "&lt;", 4); di += 4; }
        else if (*p == '>') { memcpy(dst + di, "&gt;", 4); di += 4; }
        else if (*p == '"') { memcpy(dst + di, "&quot;", 6); di += 6; }
        else dst[di++] = *p;
    }
    if (dst_sz > 0) dst[di] = '\0';
}
