#include "lan_share.h"
#include <conio.h>
#include <io.h>
#include <stdarg.h>

/* ============================================================================
 *  Sliding Speed Window & Global Rate Limiter
 * ============================================================================ */

static void speed_window_add(SpeedWindow *w, uint64_t nbytes, uint64_t now_tick) {
    int idx = (int)(now_tick % SPEED_BUCKETS);
    if (w->bucket_tick[idx] != now_tick) {
        w->bucket_tick[idx] = now_tick;
        w->bucket_bytes[idx] = nbytes;
    } else {
        w->bucket_bytes[idx] += nbytes;
    }
}

double speed_window_rate(const SpeedWindow *w, uint64_t now_tick) {
    uint64_t total = 0;
    uint64_t earliest = now_tick;
    bool any = false;
    for (int i = 0; i < SPEED_BUCKETS; i++) {
        uint64_t t = w->bucket_tick[i];
        if (t > 0 && now_tick >= t && (now_tick - t) < SPEED_BUCKETS) {
            total += w->bucket_bytes[i];
            if (!any || t < earliest) { earliest = t; any = true; }
        }
    }
    if (!any || total == 0) return 0.0;
    double span = (double)(now_tick - earliest + 1) * 0.1;
    if (span < 0.35) span = 0.35;
    if (span > 2.0) span = 2.0;
    return (double)total / span;
}

void rate_limiter_consume(GlobalRateLimiter *lim, uint64_t nbytes, int limit_kbps, volatile LONG *stop_flag) {
    if (limit_kbps <= 0 || nbytes == 0) return;
    double dur = (double)nbytes / ((double)limit_kbps * 1024.0);
    EnterCriticalSection(&lim->cs);
    double now = monotonic_sec();
    if (lim->next_free_sec < now) lim->next_free_sec = now;
    double wait_until = lim->next_free_sec;
    lim->next_free_sec += dur;
    LeaveCriticalSection(&lim->cs);

    double rem = wait_until - monotonic_sec();
    while (rem > 0.002 && !InterlockedCompareExchange(stop_flag, 0, 0)) {
        DWORD ms = (DWORD)(rem * 1000.0);
        if (ms > 100) ms = 100;
        if (ms < 1) ms = 1;
        Sleep(ms);
        rem = wait_until - monotonic_sec();
    }
}

/* ============================================================================
 *  StatsManager Implementation
 * ============================================================================ */

void stats_init(StatsManager *st) {
    memset(st, 0, sizeof(*st));
    InitializeCriticalSection(&st->cs);
    InitializeCriticalSection(&st->log_file_cs);
    InitializeCriticalSection(&st->down_limiter.cs);
    InitializeCriticalSection(&st->up_limiter.cs);
    st->start_sec = monotonic_sec();
    st->next_tid = 1;
    str_copy(st->ipv4_status, sizeof(st->ipv4_status), "DISABLED");
    str_copy(st->ipv6_status, sizeof(st->ipv6_status), "DISABLED");
}

void stats_destroy(StatsManager *st) {
    DeleteCriticalSection(&st->up_limiter.cs);
    DeleteCriticalSection(&st->down_limiter.cs);
    DeleteCriticalSection(&st->log_file_cs);
    DeleteCriticalSection(&st->cs);
}

static VisitorStats *find_or_create_visitor_locked(StatsManager *st, const char *ip) {
    for (int i = 0; i < st->visitor_count; i++) {
        if (st->visitors[i].used && strcmp(st->visitors[i].ip, ip) == 0) {
            return &st->visitors[i];
        }
    }
    int slot = -1;
    if (st->visitor_count < MAX_VISITORS) {
        slot = st->visitor_count++;
    } else {
        /* Evict oldest idle visitor */
        time_t oldest = (time_t)0x7FFFFFFFFFFFFFFFLL;
        for (int i = 0; i < MAX_VISITORS; i++) {
            if (st->visitors[i].active_conns == 0 && st->visitors[i].last_seen < oldest) {
                oldest = st->visitors[i].last_seen;
                slot = i;
            }
        }
        if (slot < 0) slot = 0;
    }
    VisitorStats *v = &st->visitors[slot];
    memset(v, 0, sizeof(*v));
    v->used = true;
    str_copy(v->ip, sizeof(v->ip), ip);
    str_copy(v->ip_ver, sizeof(v->ip_ver), is_ipv6_str(ip) ? "v6" : "v4");
    str_copy(v->device, sizeof(v->device), "Unknown");
    v->first_seen = time(NULL);
    v->last_seen = v->first_seen;
    return v;
}

bool stats_try_acquire_conn(ServerCtx *ctx, const char *client_ip, char *reason, size_t r_sz) {
    Config cfg;
    server_get_cfg_copy(ctx, &cfg);
    StatsManager *st = &ctx->stats;
    EnterCriticalSection(&st->cs);
    if (st->active_connections >= cfg.max_connections) {
        st->total_blocked++;
        LeaveCriticalSection(&st->cs);
        snprintf(reason, r_sz, "已达最大并发连接上限 (%d)", cfg.max_connections);
        return false;
    }
    VisitorStats *v = find_or_create_visitor_locked(st, client_ip);
    if (cfg.max_connections_per_ip > 0 && v->active_conns >= cfg.max_connections_per_ip) {
        st->total_blocked++;
        LeaveCriticalSection(&st->cs);
        snprintf(reason, r_sz, "单 IP 并发连接上限 (%d)", cfg.max_connections_per_ip);
        return false;
    }
    st->active_connections++;
    if (st->active_connections > st->peak_connections) st->peak_connections = st->active_connections;
    v->active_conns++;
    v->last_seen = time(NULL);
    LeaveCriticalSection(&st->cs);
    return true;
}

void stats_release_conn(ServerCtx *ctx, const char *client_ip) {
    StatsManager *st = &ctx->stats;
    EnterCriticalSection(&st->cs);
    if (st->active_connections > 0) st->active_connections--;
    for (int i = 0; i < st->visitor_count; i++) {
        if (st->visitors[i].used && strcmp(st->visitors[i].ip, client_ip) == 0) {
            if (st->visitors[i].active_conns > 0) st->visitors[i].active_conns--;
            st->visitors[i].last_seen = time(NULL);
            break;
        }
    }
    LeaveCriticalSection(&st->cs);
}

void stats_record_request(ServerCtx *ctx, const char *client_ip, const char *method,
                          const char *path, int status, const char *ua) {
    Config cfg;
    server_get_cfg_copy(ctx, &cfg);
    StatsManager *st = &ctx->stats;
    EnterCriticalSection(&st->cs);
    st->total_requests++;
    if (status >= 400) st->total_errors++;
    if (status == 401 || status == 403 || status == 429) st->total_blocked++;
    VisitorStats *v = find_or_create_visitor_locked(st, client_ip);
    v->total_requests++;
    v->last_seen = time(NULL);
    str_copy(v->last_method, sizeof(v->last_method), method ? method : "-");
    str_copy(v->last_path, sizeof(v->last_path), path ? path : "/");
    v->last_status = status;
    if (ua && *ua && cfg.log_user_agent) {
        parse_user_agent(ua, v->device, sizeof(v->device));
    }
    LeaveCriticalSection(&st->cs);
}

int stats_start_transfer(ServerCtx *ctx, bool is_upload, const char *client_ip,
                         const char *filename, const char *rel_path, int64_t total_bytes) {
    StatsManager *st = &ctx->stats;
    EnterCriticalSection(&st->cs);
    int tid = st->next_tid++;
    for (int i = 0; i < MAX_ACTIVE_XFER; i++) {
        if (!st->active_transfers[i].used) {
            TransferRecord *r = &st->active_transfers[i];
            memset(r, 0, sizeof(*r));
            r->used = true;
            r->tid = tid;
            r->is_upload = is_upload;
            str_copy(r->client_ip, sizeof(r->client_ip), client_ip);
            str_copy(r->ip_ver, sizeof(r->ip_ver), is_ipv6_str(client_ip) ? "v6" : "v4");
            str_copy(r->filename, sizeof(r->filename), filename);
            str_copy(r->rel_path, sizeof(r->rel_path), rel_path ? rel_path : "/");
            r->total_bytes = total_bytes;
            r->start_sec = monotonic_sec();
            str_copy(r->status, sizeof(r->status), "RUNNING");
            break;
        }
    }
    LeaveCriticalSection(&st->cs);
    return tid;
}

void stats_add_transfer_bytes(ServerCtx *ctx, int tid, uint64_t nbytes) {
    if (nbytes == 0) return;
    uint64_t tick = monotonic_ms() / 100;
    StatsManager *st = &ctx->stats;
    EnterCriticalSection(&st->cs);
    for (int i = 0; i < MAX_ACTIVE_XFER; i++) {
        TransferRecord *r = &st->active_transfers[i];
        if (r->used && r->tid == tid) {
            r->transferred_bytes += nbytes;
            speed_window_add(&r->win, nbytes, tick);
            VisitorStats *v = find_or_create_visitor_locked(st, r->client_ip);
            v->last_seen = time(NULL);
            if (!r->is_upload) {
                st->total_bytes_down += nbytes;
                speed_window_add(&st->down_win, nbytes, tick);
                v->bytes_down += nbytes;
                double cur = speed_window_rate(&st->down_win, tick);
                if (cur > st->peak_down_bps) st->peak_down_bps = cur;
            } else {
                st->total_bytes_up += nbytes;
                speed_window_add(&st->up_win, nbytes, tick);
                v->bytes_up += nbytes;
                double cur = speed_window_rate(&st->up_win, tick);
                if (cur > st->peak_up_bps) st->peak_up_bps = cur;
            }
            break;
        }
    }
    LeaveCriticalSection(&st->cs);
}

void stats_finish_transfer(ServerCtx *ctx, int tid, const char *status,
                           uint64_t *bytes_out, double *avg_bps_out) {
    StatsManager *st = &ctx->stats;
    EnterCriticalSection(&st->cs);
    for (int i = 0; i < MAX_ACTIVE_XFER; i++) {
        TransferRecord *r = &st->active_transfers[i];
        if (r->used && r->tid == tid) {
            r->end_sec = monotonic_sec();
            str_copy(r->status, sizeof(r->status), status);
            double dur = r->end_sec - r->start_sec;
            if (dur < 0.001) dur = 0.001;
            if (bytes_out) *bytes_out = r->transferred_bytes;
            if (avg_bps_out) *avg_bps_out = (double)r->transferred_bytes / dur;

            if (strcmp(status, "DONE") == 0) {
                VisitorStats *v = find_or_create_visitor_locked(st, r->client_ip);
                if (!r->is_upload) { st->total_downloads++; v->files_down++; }
                else { st->total_uploads++; v->files_up++; }
            }
            /* Shift recent list down & insert at index 0 */
            int keep = st->recent_count < MAX_RECENT_XFER ? st->recent_count : (MAX_RECENT_XFER - 1);
            if (keep > 0) {
                memmove(&st->recent_transfers[1], &st->recent_transfers[0], (size_t)keep * sizeof(TransferRecord));
            }
            st->recent_transfers[0] = *r;
            if (st->recent_count < MAX_RECENT_XFER) st->recent_count++;
            r->used = false;
            break;
        }
    }
    LeaveCriticalSection(&st->cs);
}

static int lv_str_num(const char *lv) {
    if (!str_icmp(lv, "DEBUG")) return LOG_LV_DEBUG;
    if (!str_icmp(lv, "WARN") || !str_icmp(lv, "WARNING")) return LOG_LV_WARN;
    if (!str_icmp(lv, "ERROR")) return LOG_LV_ERROR;
    return LOG_LV_INFO;
}

void stats_log(ServerCtx *ctx, const char *level, const char *client_ip,
               const char *method, int status, const char *fmt, ...) {
    Config cfg;
    server_get_cfg_copy(ctx, &cfg);
    if (lv_str_num(level) < config_log_level_num(&cfg)) return;

    char msg[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    time_t now = time(NULL);
    struct tm lt;
    localtime_s(&lt, &now);
    char ts[16], full_ts[32];
    strftime(ts, sizeof(ts), "%H:%M:%S", &lt);
    strftime(full_ts, sizeof(full_ts), "%Y-%m-%d %H:%M:%S", &lt);

    LogEntry e;
    memset(&e, 0, sizeof(e));
    str_copy(e.timestamp, sizeof(e.timestamp), ts);
    str_copy(e.level, sizeof(e.level), level);
    str_copy(e.client_ip, sizeof(e.client_ip), (client_ip && *client_ip) ? client_ip : "-");
    str_copy(e.method, sizeof(e.method), (method && *method) ? method : "-");
    e.status = status;
    str_copy(e.message, sizeof(e.message), msg);

    StatsManager *st = &ctx->stats;
    EnterCriticalSection(&st->cs);
    int idx = (st->log_head + st->log_count) % MAX_LOGS;
    if (st->log_count < MAX_LOGS) {
        st->logs[idx] = e;
        st->log_count++;
    } else {
        st->logs[st->log_head] = e;
        st->log_head = (st->log_head + 1) % MAX_LOGS;
    }
    LeaveCriticalSection(&st->cs);

    if (cfg.log_to_file && cfg.log_file_path[0]) {
        EnterCriticalSection(&st->log_file_cs);
        wchar_t *wlp = utf8_to_wide(cfg.log_file_path);
        FILE *fp = wlp ? _wfopen(wlp, L"ab") : NULL;
        free(wlp);
        if (fp) {
            fprintf(fp, "[%s] [%-5s] %s %s %d %s\n", full_ts, e.level, e.client_ip, e.method, e.status, e.message);
            fclose(fp);
        }
        LeaveCriticalSection(&st->log_file_cs);
    }

    if (!cfg.enable_dashboard) {
        char st_s[16];
        if (status > 0) snprintf(st_s, sizeof(st_s), "%d", status);
        else str_copy(st_s, sizeof(st_s), "-");
        printf("[%s] [%-5s] %-15s %-4s %-3s %s\n", e.timestamp, e.level, e.client_ip, e.method, st_s, e.message);
        fflush(stdout);
    }
}

void stats_clear_logs(ServerCtx *ctx) {
    EnterCriticalSection(&ctx->stats.cs);
    ctx->stats.log_head = 0;
    ctx->stats.log_count = 0;
    LeaveCriticalSection(&ctx->stats.cs);
}

/* ============================================================================
 *  Flicker-Free Windows ANSI Terminal Dashboard (5 Interactive Views)
 * ============================================================================ */

bool enable_windows_console_vt(const char *title) {
    SetConsoleOutputCP(65001);
    SetConsoleCP(65001);
    if (title && *title) {
        wchar_t *wt = utf8_to_wide(title);
        if (wt) { SetConsoleTitleW(wt); free(wt); }
    }
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut == INVALID_HANDLE_VALUE) return false;
    DWORD mode = 0;
    if (GetConsoleMode(hOut, &mode)) {
        SetConsoleMode(hOut, mode | 0x0004 /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */);
    }
    return true;
}

static void get_console_size(int *cols, int *rows) {
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(hOut, &csbi)) {
        *cols = (csbi.srWindow.Right - csbi.srWindow.Left + 1);
        *rows = (csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
    } else {
        *cols = 116;
        *rows = 36;
    }
    if (*cols < 78) *cols = 78;
    if (*rows < 24) *rows = 24;
}

static const char *ansi(bool color, const char *code) {
    return color ? code : "";
}

static void append_hr(char **out, size_t *len, size_t *cap, int W, bool color, const char *title) {
    if (!title || !*title) {
        buf_append_str(out, len, cap, ansi(color, "\x1b[90m"));
        for (int i = 0; i < W; i++) buf_append_str(out, len, cap, "─");
        buf_append_str(out, len, cap, ansi(color, "\x1b[0m"));
        buf_append_str(out, len, cap, "\x1b[K\n");
        return;
    }
    char tag[256];
    snprintf(tag, sizeof(tag), "─ %s ", title);
    int tw = utf8_display_width(tag);
    buf_append_str(out, len, cap, ansi(color, "\x1b[36;1m"));
    buf_append_str(out, len, cap, tag);
    buf_append_str(out, len, cap, ansi(color, "\x1b[0m\x1b[90m"));
    for (int i = tw; i < W; i++) buf_append_str(out, len, cap, "─");
    buf_append_str(out, len, cap, ansi(color, "\x1b[0m"));
    buf_append_str(out, len, cap, "\x1b[K\n");
}

static void append_transfer_line(char **out, size_t *len, size_t *cap, const TransferRecord *r,
                                 uint64_t now_tick, double now_sec, int W, bool color) {
    char ip_f[64], fn_f[256], sz_f[64], spd_f[32], eta_f[32];
    double spd = (strcmp(r->status, "RUNNING") == 0)
                 ? speed_window_rate(&r->win, now_tick)
                 : ((double)r->transferred_bytes / (((r->end_sec > r->start_sec ? r->end_sec : now_sec) - r->start_sec) + 0.001));
    char b1[32], b2[32], sz_raw[80], spd_raw[32], eta_raw[32];
    format_bytes((double)r->transferred_bytes, b1, sizeof(b1));
    if (r->total_bytes >= 0) {
        format_bytes((double)r->total_bytes, b2, sizeof(b2));
        snprintf(sz_raw, sizeof(sz_raw), "%s/%s", b1, b2);
    } else {
        str_copy(sz_raw, sizeof(sz_raw), b1);
    }
    format_speed(spd, spd_raw, sizeof(spd_raw));

    char bar[128];
    if (r->total_bytes > 0) {
        double pct = ((double)r->transferred_bytes * 100.0) / (double)r->total_bytes;
        if (pct > 100.0) pct = 100.0;
        int filled = (int)((pct / 100.0) * 14.0 + 0.5);
        if (filled > 14) filled = 14;
        char bstr[96] = {0};
        for (int i = 0; i < filled; i++) strcat(bstr, "█");
        for (int i = filled; i < 14; i++) strcat(bstr, "░");
        snprintf(bar, sizeof(bar), "[%s] %5.1f%%", bstr, pct);
    } else {
        str_copy(bar, sizeof(bar), "[   流式传输   ]   --.-%");
    }

    if (strcmp(r->status, "RUNNING") == 0 && r->total_bytes > 0 && spd > 1.0 && (int64_t)r->transferred_bytes < r->total_bytes) {
        char d[24];
        format_duration((double)(r->total_bytes - (int64_t)r->transferred_bytes) / spd, d, sizeof(d));
        snprintf(eta_raw, sizeof(eta_raw), "ETA %s", d);
    } else {
        format_duration((r->end_sec > 0 ? r->end_sec : now_sec) - r->start_sec, eta_raw, sizeof(eta_raw));
    }

    char name_disp[540];
    if (strcmp(r->status, "RUNNING") == 0) str_copy(name_disp, sizeof(name_disp), r->filename);
    else snprintf(name_disp, sizeof(name_disp), "[%s] %s", r->status, r->filename);

    int fn_w = W - 92;
    if (fn_w < 12) fn_w = 12;
    fit_text_u8(r->client_ip, 17, false, ip_f, sizeof(ip_f));
    fit_text_u8(name_disp, fn_w, false, fn_f, sizeof(fn_f));
    fit_text_u8(sz_raw, 19, true, sz_f, sizeof(sz_f));
    fit_text_u8(spd_raw, 12, true, spd_f, sizeof(spd_f));
    fit_text_u8(eta_raw, 11, true, eta_f, sizeof(eta_f));

    buf_append_fmt(out, len, cap, " %s%s%s %s %s %s%s%s %s %s%s%s %s\x1b[K\n",
                   ansi(color, r->is_upload ? "\x1b[35;1m" : "\x1b[32;1m"),
                   r->is_upload ? "↑上传" : "↓下载",
                   ansi(color, "\x1b[0m"),
                   ip_f, fn_f,
                   ansi(color, "\x1b[36m"), bar, ansi(color, "\x1b[0m"),
                   sz_f,
                   ansi(color, "\x1b[33;1m"), spd_f, ansi(color, "\x1b[0m"),
                   eta_f);
}

static void append_visitor_line(char **out, size_t *len, size_t *cap, const VisitorStats *v, int W, bool color) {
    char ip_raw[80], ip_f[64], dev_f[40], bd_raw[32], bu_raw[32], bd_f[32], bu_f[32], act_raw[320], act_f[320];
    snprintf(ip_raw, sizeof(ip_raw), "[%s]%s", v->ip_ver, v->ip);
    format_bytes((double)v->bytes_down, bd_raw, sizeof(bd_raw));
    format_bytes((double)v->bytes_up, bu_raw, sizeof(bu_raw));
    if (v->last_status > 0) snprintf(act_raw, sizeof(act_raw), "%s %d %s", v->last_method, v->last_status, v->last_path);
    else snprintf(act_raw, sizeof(act_raw), "%s %s", v->last_method, v->last_path);

    int path_w = W - 79;
    if (path_w < 10) path_w = 10;
    fit_text_u8(ip_raw, 22, false, ip_f, sizeof(ip_f));
    fit_text_u8(v->device, 13, false, dev_f, sizeof(dev_f));
    fit_text_u8(bd_raw, 10, true, bd_f, sizeof(bd_f));
    fit_text_u8(bu_raw, 10, true, bu_f, sizeof(bu_f));
    fit_text_u8(act_raw, path_w, false, act_f, sizeof(act_f));

    buf_append_fmt(out, len, cap, " %s%s%s %s %s %4d %5llu %s %s %s\x1b[K\n",
                   ansi(color, v->active_conns > 0 ? "\x1b[32;1m" : "\x1b[90m"),
                   v->active_conns > 0 ? "在线" : "空闲",
                   ansi(color, "\x1b[0m"),
                   ip_f, dev_f, v->active_conns, (unsigned long long)v->total_requests,
                   bd_f, bu_f, act_f);
}

static void append_log_line(char **out, size_t *len, size_t *cap, const LogEntry *e, int W, bool color) {
    const char *lvc = "\x1b[37m";
    if (!strcmp(e->level, "ERROR")) lvc = "\x1b[31;1m";
    else if (!strcmp(e->level, "WARN")) lvc = "\x1b[33;1m";
    else if (!strcmp(e->level, "INFO")) lvc = "\x1b[36m";
    else if (!strcmp(e->level, "DEBUG")) lvc = "\x1b[90m";

    const char *stc = "\x1b[90m";
    if (e->status >= 200 && e->status < 300) stc = "\x1b[32m";
    else if (e->status >= 300 && e->status < 400) stc = "\x1b[33m";
    else if (e->status >= 400) stc = "\x1b[31m";

    char ip_f[48], m_f[16], st_s[16], msg_f[400];
    if (e->status > 0) snprintf(st_s, sizeof(st_s), "%3d", e->status);
    else str_copy(st_s, sizeof(st_s), "  -");

    int msg_w = W - 44;
    if (msg_w < 16) msg_w = 16;
    fit_text_u8(e->client_ip, 16, false, ip_f, sizeof(ip_f));
    fit_text_u8(e->method, 4, false, m_f, sizeof(m_f));
    fit_text_u8(e->message, msg_w, false, msg_f, sizeof(msg_f));

    buf_append_fmt(out, len, cap, " %s%s%s %s%-5s%s %s %s %s%s%s %s\x1b[K\n",
                   ansi(color, "\x1b[90m"), e->timestamp, ansi(color, "\x1b[0m"),
                   ansi(color, lvc), e->level, ansi(color, "\x1b[0m"),
                   ip_f, m_f,
                   ansi(color, stc), st_s, ansi(color, "\x1b[0m"),
                   msg_f);
}

static int cmp_visitors(const void *a, const void *b) {
    const VisitorStats *va = (const VisitorStats *)a;
    const VisitorStats *vb = (const VisitorStats *)b;
    int oa = va->active_conns > 0 ? 1 : 0;
    int ob = vb->active_conns > 0 ? 1 : 0;
    if (oa != ob) return ob - oa;
    if (vb->last_seen > va->last_seen) return 1;
    if (vb->last_seen < va->last_seen) return -1;
    return 0;
}

static void render_dashboard_frame(ServerCtx *ctx, int view_mode, bool paused, int *cfg_scroll,
                                   const char *banner, double banner_until) {
    int W = 116, H = 36;
    get_console_size(&W, &H);
    W -= 1;

    Config cfg;
    server_get_cfg_copy(ctx, &cfg);
    bool color = cfg.enable_color;
    double now_sec = monotonic_sec();
    uint64_t now_tick = monotonic_ms() / 100;

    /* Snapshot stats cleanly under lock */
    StatsManager *st = &ctx->stats;
    EnterCriticalSection(&st->cs);
    double uptime = now_sec - st->start_sec;
    double down_bps = speed_window_rate(&st->down_win, now_tick);
    double up_bps = speed_window_rate(&st->up_win, now_tick);
    double peak_down = st->peak_down_bps;
    double peak_up = st->peak_up_bps;
    int active_conns = st->active_connections;
    int peak_conns = st->peak_connections;
    uint64_t tot_req = st->total_requests;
    uint64_t tot_down_b = st->total_bytes_down;
    uint64_t tot_up_b = st->total_bytes_up;
    uint64_t tot_down_f = st->total_downloads;
    uint64_t tot_up_f = st->total_uploads;
    uint64_t tot_err = st->total_errors;
    uint64_t tot_blk = st->total_blocked;
    char v4_st[128], v6_st[128];
    str_copy(v4_st, sizeof(v4_st), st->ipv4_status);
    str_copy(v6_st, sizeof(v6_st), st->ipv6_status);
    char v4_urls[MAX_LOCAL_URLS][128], v6_urls[MAX_LOCAL_URLS][128];
    int v4_u_cnt = st->ipv4_url_count, v6_u_cnt = st->ipv6_url_count;
    memcpy(v4_urls, st->ipv4_urls, sizeof(v4_urls));
    memcpy(v6_urls, st->ipv6_urls, sizeof(v6_urls));

    TransferRecord active_x[MAX_ACTIVE_XFER];
    int active_x_cnt = 0;
    for (int i = 0; i < MAX_ACTIVE_XFER; i++) {
        if (st->active_transfers[i].used) active_x[active_x_cnt++] = st->active_transfers[i];
    }
    TransferRecord recent_x[MAX_RECENT_XFER];
    int recent_x_cnt = st->recent_count;
    memcpy(recent_x, st->recent_transfers, (size_t)recent_x_cnt * sizeof(TransferRecord));

    VisitorStats vis[MAX_VISITORS];
    int vis_cnt = 0;
    for (int i = 0; i < st->visitor_count; i++) {
        if (st->visitors[i].used) vis[vis_cnt++] = st->visitors[i];
    }

    LogEntry logs[MAX_LOGS];
    int log_cnt = st->log_count;
    for (int i = 0; i < log_cnt; i++) {
        logs[i] = st->logs[(st->log_head + i) % MAX_LOGS];
    }
    LeaveCriticalSection(&st->cs);

    if (vis_cnt > 1) qsort(vis, (size_t)vis_cnt, sizeof(VisitorStats), cmp_visitors);

    char *out = NULL;
    size_t len = 0, cap = 0;
    buf_append_str(&out, &len, &cap, "\x1b[H");
    int used_lines = 0;

    /* Header line 1 */
    time_t now_t = time(NULL);
    struct tm lt;
    localtime_s(&lt, &now_t);
    char now_str[32], up_str[32];
    strftime(now_str, sizeof(now_str), "%Y-%m-%d %H:%M:%S", &lt);
    format_duration(uptime, up_str, sizeof(up_str));

    char head_l[256];
    snprintf(head_l, sizeof(head_l), " %s v%s [%s]  运行: %s  连接: %d/%d (峰值 %d)",
             APP_NAME, APP_VERSION, ENGINE_NAME, up_str, active_conns, cfg.max_connections, peak_conns);
    int gap = W - 9 - utf8_display_width(head_l) - (int)strlen(now_str) - 1;
    if (gap < 1) gap = 1;
    buf_append_fmt(&out, &len, &cap, "%s%s%s%s%s%s%*s%s%s %s\x1b[K\n",
                   ansi(color, paused ? "\x1b[43;30;1m" : "\x1b[42;30;1m"),
                   paused ? " PAUSED  " : " RUNNING ",
                   ansi(color, "\x1b[0m"),
                   ansi(color, "\x1b[1;97m"), head_l, ansi(color, "\x1b[0m"),
                   gap, "",
                   ansi(color, "\x1b[90m"), now_str, ansi(color, "\x1b[0m"));
    used_lines++;

    /* Header line 2 */
    char root_f[256], cfg_tag[160];
    int rw = W - 54;
    if (rw < 20) rw = 20;
    fit_text_u8(cfg.resolved_root, rw, false, root_f, sizeof(root_f));
    if (cfg.config_loaded) snprintf(cfg_tag, sizeof(cfg_tag), "已加载 %s (%d项)", CONFIG_FILENAME, cfg.config_loaded_keys);
    else snprintf(cfg_tag, sizeof(cfg_tag), "默认配置 (未检测到 %s, 未自动创建)", CONFIG_FILENAME);
    buf_append_fmt(&out, &len, &cap, " 目录: %s%s%s  配置: %s%s%s\x1b[K\n",
                   ansi(color, "\x1b[97m"), root_f, ansi(color, "\x1b[0m"),
                   ansi(color, cfg.config_loaded ? "\x1b[32m" : "\x1b[33m"), cfg_tag, ansi(color, "\x1b[0m"));
    used_lines++;

    /* Tabs line */
    char t3[64], t4[64], t5[64];
    snprintf(t3, sizeof(t3), "[3]传输(%d活跃/%d历史)", active_x_cnt, recent_x_cnt);
    snprintf(t4, sizeof(t4), "[4]访客(%d)", vis_cnt);
    snprintf(t5, sizeof(t5), "[5]日志(%d)", log_cnt);
    const char *tab_txt[5] = {"[1]总览", "[2]完整配置(92项)", t3, t4, t5};
    buf_append_str(&out, &len, &cap, " ");
    for (int i = 0; i < 5; i++) {
        buf_append_fmt(&out, &len, &cap, "%s%s%s  ",
                       ansi(color, (view_mode == i + 1) ? "\x1b[46;30;1m" : "\x1b[90m"),
                       tab_txt[i], ansi(color, "\x1b[0m"));
    }
    buf_append_fmt(&out, &len, &cap, "%s[R]重载 [O]打开 [P]暂停 [C]清日志 [Q]退出%s\x1b[K\n",
                   ansi(color, "\x1b[90m"), ansi(color, "\x1b[0m"));
    used_lines++;

    if (banner && *banner && now_sec < banner_until) {
        char bf[256];
        fit_text_u8(banner, W - 4, false, bf, sizeof(bf));
        buf_append_fmt(&out, &len, &cap, "%s ▶ %s%s\x1b[K\n", ansi(color, "\x1b[33;1m"), bf, ansi(color, "\x1b[0m"));
        used_lines++;
    }

    if (view_mode == 2) {
        append_hr(&out, &len, &cap, W, color, "全部 92 项细化配置参数 (↑/↓ 或 K/J 滚动, 按 [R] 热重载)");
        used_lines++;
        char cfg_lines[140][256];
        int total_cl = config_dump_all_lines(&cfg, cfg_lines, 140);
        int avail = H - used_lines - 2;
        if (avail < 5) avail = 5;
        int max_sc = total_cl - avail;
        if (max_sc < 0) max_sc = 0;
        if (*cfg_scroll > max_sc) *cfg_scroll = max_sc;
        if (*cfg_scroll < 0) *cfg_scroll = 0;
        for (int i = *cfg_scroll; i < total_cl && i < *cfg_scroll + avail; i++) {
            char lf[256];
            fit_text_u8(cfg_lines[i], W, false, lf, sizeof(lf));
            bool is_sec = (cfg_lines[i][1] == '[');
            buf_append_fmt(&out, &len, &cap, "%s%s%s\x1b[K\n",
                           ansi(color, is_sec ? "\x1b[36;1m" : "\x1b[0m"), lf, ansi(color, "\x1b[0m"));
            used_lines++;
        }
        buf_append_fmt(&out, &len, &cap, "%s 进度 %d-%d / %d 行%s\x1b[K\n",
                       ansi(color, "\x1b[90m"), *cfg_scroll + 1,
                       (*cfg_scroll + avail < total_cl) ? (*cfg_scroll + avail) : total_cl,
                       total_cl, ansi(color, "\x1b[0m"));
    } else if (view_mode == 3) {
        char h1[64], h2[64];
        snprintf(h1, sizeof(h1), "活跃传输 (%d)", active_x_cnt);
        append_hr(&out, &len, &cap, W, color, h1); used_lines++;
        if (active_x_cnt == 0) {
            buf_append_fmt(&out, &len, &cap, "%s   (无进行中的传输)%s\x1b[K\n", ansi(color, "\x1b[90m"), ansi(color, "\x1b[0m"));
            used_lines++;
        } else {
            for (int i = 0; i < active_x_cnt && i < 12; i++) {
                append_transfer_line(&out, &len, &cap, &active_x[i], now_tick, now_sec, W, color);
                used_lines++;
            }
        }
        snprintf(h2, sizeof(h2), "历史传输记录 (%d)", recent_x_cnt);
        append_hr(&out, &len, &cap, W, color, h2); used_lines++;
        int avail = H - used_lines - 1;
        if (avail < 3) avail = 3;
        if (recent_x_cnt == 0) {
            buf_append_fmt(&out, &len, &cap, "%s   (暂无历史传输记录)%s\x1b[K\n", ansi(color, "\x1b[90m"), ansi(color, "\x1b[0m"));
        } else {
            for (int i = 0; i < recent_x_cnt && i < avail; i++) {
                append_transfer_line(&out, &len, &cap, &recent_x[i], now_tick, now_sec, W, color);
            }
        }
    } else if (view_mode == 4) {
        char h1[64];
        snprintf(h1, sizeof(h1), "访客详细列表 (%d 个客户端 IP)", vis_cnt);
        append_hr(&out, &len, &cap, W, color, h1); used_lines++;
        buf_append_fmt(&out, &len, &cap, "%s 状态 客户端IP               设备/端       连接  请求     已下载     已上传 最近访问路径%s\x1b[K\n",
                       ansi(color, "\x1b[90m"), ansi(color, "\x1b[0m"));
        used_lines++;
        int avail = H - used_lines - 1;
        for (int i = 0; i < vis_cnt && i < avail; i++) {
            append_visitor_line(&out, &len, &cap, &vis[i], W, color);
        }
    } else if (view_mode == 5) {
        char h1[64];
        snprintf(h1, sizeof(h1), "完整实时日志 (最新 %d 条, 按 [C] 清空)", log_cnt);
        append_hr(&out, &len, &cap, W, color, h1); used_lines++;
        int avail = H - used_lines - 1;
        if (avail < 4) avail = 4;
        int start = log_cnt > avail ? (log_cnt - avail) : 0;
        for (int i = start; i < log_cnt; i++) {
            append_log_line(&out, &len, &cap, &logs[i], W, color);
        }
    } else {
        /* Mode 1: Comprehensive Overview */
        if (cfg.show_network_panel) {
            append_hr(&out, &len, &cap, W, color, "网络监听与局域网访问地址 (IPv4 + IPv6 双栈)"); used_lines++;
            char l4[64], l6[64], u4[512] = "", u6[512] = "", u4f[512], u6f[512];
            char s4_raw[160], s6_raw[160];
            snprintf(s4_raw, sizeof(s4_raw), "IPv4 %s", v4_st);
            snprintf(s6_raw, sizeof(s6_raw), "IPv6 %s", v6_st);
            fit_text_u8(s4_raw, 28, false, l4, sizeof(l4));
            fit_text_u8(s6_raw, 28, false, l6, sizeof(l6));
            for (int i = 0; i < v4_u_cnt && i < 3; i++) { if (i) strcat(u4, "  "); strcat(u4, v4_urls[i]); }
            for (int i = 0; i < v6_u_cnt && i < 2; i++) { if (i) strcat(u6, "  "); strcat(u6, v6_urls[i]); }
            fit_text_u8(u4[0] ? u4 : "-", W - 32, false, u4f, sizeof(u4f));
            fit_text_u8(u6[0] ? u6 : "-", W - 32, false, u6f, sizeof(u6f));
            const char *c4 = str_istarts(v4_st, "LISTENING") ? "\x1b[32;1m" : (str_istarts(v4_st, "ERROR") ? "\x1b[31;1m" : "\x1b[90m");
            const char *c6 = str_istarts(v6_st, "LISTENING") ? "\x1b[32;1m" : (str_istarts(v6_st, "ERROR") ? "\x1b[33;1m" : "\x1b[90m");
            buf_append_fmt(&out, &len, &cap, " %s%s%s │ %s%s%s\x1b[K\n", ansi(color, c4), l4, ansi(color, "\x1b[0m"), ansi(color, "\x1b[96m"), u4f, ansi(color, "\x1b[0m"));
            buf_append_fmt(&out, &len, &cap, " %s%s%s │ %s%s%s\x1b[K\n", ansi(color, c6), l6, ansi(color, "\x1b[0m"), ansi(color, "\x1b[96m"), u6f, ansi(color, "\x1b[0m"));
            used_lines += 2;
        }

        if (cfg.show_config_panel) {
            append_hr(&out, &len, &cap, W, color, "当前核心配置与功能开关 (按 [2] 查看全部 92 项细化参数)"); used_lines++;
            #define SW_S(b) ansi(color, (b) ? "\x1b[32;1m" : "\x1b[90m"), (b) ? "ON " : "OFF", ansi(color, "\x1b[0m")
            buf_append_fmt(&out, &len, &cap,
                           " 下载:%s%s%s 上传:%s%s%s 多选:%s%s%s 续传:%s%s%s 子目录:%s%s%s 隐藏:%s%s%s 新建:%s%s%s 重命名:%s%s%s 删除:%s%s%s\x1b[K\n",
                           SW_S(cfg.enable_download), SW_S(cfg.enable_upload), SW_S(cfg.enable_multi_upload),
                           SW_S(cfg.enable_range_requests), SW_S(cfg.allow_subdirectories), SW_S(cfg.show_hidden_files),
                           SW_S(cfg.enable_mkdir), SW_S(cfg.enable_rename), SW_S(cfg.enable_delete));
            #undef SW_S
            char lim_d[24], lim_u[24], max_u[24];
            if (cfg.download_speed_limit_kbps > 0) snprintf(lim_d, sizeof(lim_d), "%dKB/s", cfg.download_speed_limit_kbps);
            else str_copy(lim_d, sizeof(lim_d), "不限");
            if (cfg.upload_speed_limit_kbps > 0) snprintf(lim_u, sizeof(lim_u), "%dKB/s", cfg.upload_speed_limit_kbps);
            else str_copy(lim_u, sizeof(lim_u), "不限");
            if (cfg.max_upload_size_mb > 0) snprintf(max_u, sizeof(max_u), "%dMB", cfg.max_upload_size_mb);
            else str_copy(max_u, sizeof(max_u), "不限");
            const char *auth_s = cfg.enable_auth ? (cfg.auth_protect_upload_only ? "仅写保护" : "全站密码") : "关";
            buf_append_fmt(&out, &len, &cap,
                           " 认证:%s  IP过滤:%s  冲突:%s  写入:%s  块:%dKB  单文件上限:%s  限速(↓/↑):%s/%s  写日志:%s\x1b[K\n",
                           auth_s, cfg.ip_filter_mode, cfg.upload_conflict_policy,
                           cfg.upload_atomic_part_file ? "临时.part" : "直写目标",
                           cfg.io_buffer_size_kb, max_u, lim_d, lim_u, cfg.log_to_file ? "ON" : "OFF");
            used_lines += 2;
        }

        /* Live Throughput */
        append_hr(&out, &len, &cap, W, color, "实时吞吐与流量统计"); used_lines++;
        char ds[32], dpk[32], db[32], us[32], upk[32], ub[32];
        char ds_f[32], dpk_f[32], db_f[32], us_f[32], upk_f[32], ub_f[32];
        format_speed(down_bps, ds, sizeof(ds)); format_speed(peak_down, dpk, sizeof(dpk)); format_bytes((double)tot_down_b, db, sizeof(db));
        format_speed(up_bps, us, sizeof(us));   format_speed(peak_up, upk, sizeof(upk));   format_bytes((double)tot_up_b, ub, sizeof(ub));
        fit_text_u8(ds, 13, false, ds_f, sizeof(ds_f));   fit_text_u8(dpk, 11, false, dpk_f, sizeof(dpk_f)); fit_text_u8(db, 10, false, db_f, sizeof(db_f));
        fit_text_u8(us, 13, false, us_f, sizeof(us_f));   fit_text_u8(upk, 11, false, upk_f, sizeof(upk_f)); fit_text_u8(ub, 10, false, ub_f, sizeof(ub_f));

        buf_append_fmt(&out, &len, &cap,
                       " ↓实时下载: %s%s%s (峰值 %s)  累计: %s%s%s (%llu次)  │  请求:%llu  访客:%d  异常:%llu  拦截:%llu\x1b[K\n",
                       ansi(color, "\x1b[32;1m"), ds_f, ansi(color, "\x1b[0m"), dpk_f,
                       ansi(color, "\x1b[97m"), db_f, ansi(color, "\x1b[0m"),
                       (unsigned long long)tot_down_f, (unsigned long long)tot_req, vis_cnt,
                       (unsigned long long)tot_err, (unsigned long long)tot_blk);
        buf_append_fmt(&out, &len, &cap,
                       " ↑实时上传: %s%s%s (峰值 %s)  累计: %s%s%s (%llu次)  │  活跃传输: %s%d%s  KeepAlive:%s  超时:%ds\x1b[K\n",
                       ansi(color, "\x1b[35;1m"), us_f, ansi(color, "\x1b[0m"), upk_f,
                       ansi(color, "\x1b[97m"), ub_f, ansi(color, "\x1b[0m"),
                       (unsigned long long)tot_up_f, ansi(color, "\x1b[36;1m"), active_x_cnt, ansi(color, "\x1b[0m"),
                       cfg.keep_alive ? "ON" : "OFF", cfg.socket_timeout_sec);
        used_lines += 2;

        if (cfg.show_transfers_panel) {
            char ht[80];
            snprintf(ht, sizeof(ht), "实时文件传输任务 (活跃 %d / 近期完成 %d)", active_x_cnt, recent_x_cnt);
            append_hr(&out, &len, &cap, W, color, ht); used_lines++;
            if (active_x_cnt > 0) {
                int lim = active_x_cnt < cfg.max_visible_transfers ? active_x_cnt : cfg.max_visible_transfers;
                for (int i = 0; i < lim; i++) {
                    append_transfer_line(&out, &len, &cap, &active_x[i], now_tick, now_sec, W, color);
                    used_lines++;
                }
            } else if (recent_x_cnt > 0) {
                int lim = recent_x_cnt < 2 ? recent_x_cnt : 2;
                if (lim > cfg.max_visible_transfers) lim = cfg.max_visible_transfers;
                for (int i = 0; i < lim; i++) {
                    append_transfer_line(&out, &len, &cap, &recent_x[i], now_tick, now_sec, W, color);
                    used_lines++;
                }
            } else {
                buf_append_fmt(&out, &len, &cap, "%s   (当前无活跃文件传输任务)%s\x1b[K\n", ansi(color, "\x1b[90m"), ansi(color, "\x1b[0m"));
                used_lines++;
            }
        }

        if (cfg.show_clients_panel) {
            char hv[80];
            snprintf(hv, sizeof(hv), "访客与在线客户端 (共 %d 个独立 IP)", vis_cnt);
            append_hr(&out, &len, &cap, W, color, hv); used_lines++;
            if (vis_cnt == 0) {
                buf_append_fmt(&out, &len, &cap, "%s   (等待局域网设备访问...)%s\x1b[K\n", ansi(color, "\x1b[90m"), ansi(color, "\x1b[0m"));
                used_lines++;
            } else {
                buf_append_fmt(&out, &len, &cap, "%s 状态 客户端IP               设备/端       连接  请求     已下载     已上传 最近访问路径%s\x1b[K\n",
                               ansi(color, "\x1b[90m"), ansi(color, "\x1b[0m"));
                used_lines++;
                int lim = vis_cnt < cfg.max_visible_clients ? vis_cnt : cfg.max_visible_clients;
                for (int i = 0; i < lim; i++) {
                    append_visitor_line(&out, &len, &cap, &vis[i], W, color);
                    used_lines++;
                }
            }
        }

        if (cfg.show_logs_panel) {
            append_hr(&out, &len, &cap, W, color, "实时访问与后台事件日志"); used_lines++;
            int avail = H - used_lines - 1;
            if (avail > cfg.max_visible_logs) avail = cfg.max_visible_logs;
            if (avail < 3) avail = 3;
            int start = log_cnt > avail ? (log_cnt - avail) : 0;
            for (int i = start; i < log_cnt; i++) {
                append_log_line(&out, &len, &cap, &logs[i], W, color);
            }
        }
    }

    buf_append_str(&out, &len, &cap, "\x1b[J");
    if (out) {
        fwrite(out, 1, len, stdout);
        fflush(stdout);
        free(out);
    }
}

void run_terminal_dashboard(ServerCtx *ctx) {
    Config cfg;
    server_get_cfg_copy(ctx, &cfg);
    bool is_tty = (_isatty(_fileno(stdout)) != 0);

    if (!cfg.enable_dashboard || !is_tty) {
        printf("============================================================================\n");
        printf(" %s v%s (%s) - 共享目录: %s\n", APP_NAME, APP_VERSION, ENGINE_NAME, cfg.resolved_root);
        printf(" 配置文件: %s\n", cfg.config_loaded ? "已加载 " CONFIG_FILENAME : "未找到(使用默认配置，未创建)");
        printf(" IPv4: %s | URL: %s\n", ctx->stats.ipv4_status, ctx->stats.ipv4_url_count > 0 ? ctx->stats.ipv4_urls[0] : "-");
        printf(" IPv6: %s | URL: %s\n", ctx->stats.ipv6_status, ctx->stats.ipv6_url_count > 0 ? ctx->stats.ipv6_urls[0] : "-");
        printf("============================================================================\n");
        fflush(stdout);
        while (!InterlockedCompareExchange(&ctx->stop_flag, 0, 0)) {
            Sleep(200);
        }
        return;
    }

    enable_windows_console_vt(cfg.console_title);
    printf("\x1b[?25l\x1b[2J\x1b[H");
    fflush(stdout);

    int view_mode = 1;
    bool paused = false;
    int cfg_scroll = 0;
    char banner[256] = "";
    double banner_until = 0.0;

    while (!InterlockedCompareExchange(&ctx->stop_flag, 0, 0)) {
        if (!paused) {
            render_dashboard_frame(ctx, view_mode, paused, &cfg_scroll, banner, banner_until);
        }
        server_get_cfg_copy(ctx, &cfg);
        double end_t = monotonic_sec() + (double)cfg.refresh_interval_ms / 1000.0;
        while (monotonic_sec() < end_t && !InterlockedCompareExchange(&ctx->stop_flag, 0, 0)) {
            bool redraw = false;
            while (_kbhit()) {
                int ch = _getch();
                if (ch == 0 || ch == 224) {
                    int ext = _getch();
                    if (view_mode == 2) {
                        if (ext == 72) { cfg_scroll -= 3; if (cfg_scroll < 0) cfg_scroll = 0; redraw = true; }
                        else if (ext == 80) { cfg_scroll += 3; redraw = true; }
                    }
                    continue;
                }
                int low = tolower(ch);
                if (low == 'q' || ch == 3) {
                    server_stop(ctx);
                    redraw = true;
                    break;
                } else if (low >= '1' && low <= '5') {
                    view_mode = low - '0';
                    paused = false;
                    redraw = true;
                } else if (low == 'p') {
                    paused = !paused;
                    str_copy(banner, sizeof(banner), paused ? "界面已暂停刷新 (按 P 恢复)" : "已恢复实时刷新");
                    banner_until = monotonic_sec() + 3.5;
                    if (paused) render_dashboard_frame(ctx, view_mode, paused, &cfg_scroll, banner, banner_until);
                    redraw = true;
                } else if (low == 'r') {
                    server_reload_config(ctx, banner, sizeof(banner));
                    banner_until = monotonic_sec() + 3.5;
                    redraw = true;
                } else if (low == 'c') {
                    stats_clear_logs(ctx);
                    str_copy(banner, sizeof(banner), "已清空界面日志缓冲");
                    banner_until = monotonic_sec() + 3.0;
                    redraw = true;
                } else if (low == 'o') {
                    char url[128];
                    server_primary_url(ctx, url, sizeof(url));
                    if (url[0]) {
                        wchar_t *wu = utf8_to_wide(url);
                        if (wu) { ShellExecuteW(NULL, L"open", wu, NULL, NULL, SW_SHOWNORMAL); free(wu); }
                        snprintf(banner, sizeof(banner), "已在默认浏览器打开: %s", url);
                        banner_until = monotonic_sec() + 3.5;
                    }
                    redraw = true;
                } else if (low == 'j' || low == ' ') {
                    if (view_mode == 2) { cfg_scroll += 5; redraw = true; }
                } else if (low == 'k') {
                    if (view_mode == 2) { cfg_scroll -= 5; if (cfg_scroll < 0) cfg_scroll = 0; redraw = true; }
                }
            }
            if (redraw) break;
            Sleep(50);
        }
    }

    printf("\x1b[?25h\x1b[0m\n");
    fflush(stdout);
}
