#ifndef LAN_SHARE_H
#define LAN_SHARE_H

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <shellapi.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define APP_NAME        "LAN File Share"
#define APP_VERSION     "1.0.0"
#define ENGINE_NAME     "C Native (WinSock2)"
#define CONFIG_FILENAME "__LANSHARE_CONFIG__.ini"

#define MAX_STR         256
#define MAX_CSV         1024
#define MAX_PATH_U8     2048
#define MAX_ACTIVE_XFER 128
#define MAX_RECENT_XFER 64
#define MAX_VISITORS    256
#define MAX_LOGS        400
#define MAX_LOCAL_URLS  24
#define SPEED_BUCKETS   20  /* 20 * 100ms = 2.0s sliding window */

typedef enum {
    LOG_LV_DEBUG = 10,
    LOG_LV_INFO  = 20,
    LOG_LV_WARN  = 30,
    LOG_LV_ERROR = 40
} LogLevel;

/* All 92 configuration fields matching Python edition 1:1 */
typedef struct {
    /* [network] */
    bool enable_ipv4;
    bool enable_ipv6;
    char bind_ipv4[64];
    char bind_ipv6[64];
    int  port;
    int  ipv4_port;
    int  ipv6_port;
    int  listen_backlog;
    int  max_connections;
    int  max_connections_per_ip;
    int  socket_timeout_sec;
    bool keep_alive;
    int  keep_alive_timeout_sec;
    bool tcp_nodelay;
    bool reuse_addr;
    int  socket_send_buf_kb;
    int  socket_recv_buf_kb;

    /* [directory] */
    char root_dir[MAX_PATH_U8];
    bool allow_subdirectories;
    bool show_hidden_files;
    bool hide_config_file;
    bool hide_self_executable;
    bool follow_symlinks;
    bool folders_first;
    char default_sort_by[16];
    char default_sort_order[16];
    char exclude_patterns[MAX_CSV];
    bool calculate_folder_count;

    /* [features] */
    bool enable_download;
    bool enable_upload;
    bool enable_multi_upload;
    bool enable_drag_upload;
    bool enable_range_requests;
    bool force_download;
    bool enable_mkdir;
    bool enable_delete;
    bool enable_rename;
    bool enable_search;
    bool enable_preview_links;

    /* [upload] */
    char upload_dir[MAX_PATH_U8];
    char upload_conflict_policy[16];
    bool upload_atomic_part_file;
    bool upload_delete_incomplete;
    int  max_upload_size_mb;
    int  min_free_disk_mb;
    char allowed_extensions[MAX_CSV];
    char blocked_extensions[MAX_CSV];
    bool sanitize_filename;
    int  io_buffer_size_kb;
    int  disk_flush_interval_kb;

    /* [transfer] */
    int  download_speed_limit_kbps;
    int  upload_speed_limit_kbps;
    int  total_download_limit_kbps;
    int  total_upload_limit_kbps;
    bool enable_etag;
    int  cache_control_max_age;

    /* [security] */
    bool enable_auth;
    char auth_username[128];
    char auth_password[128];
    bool auth_protect_upload_only;
    char ip_filter_mode[16];
    char ip_whitelist[MAX_CSV];
    char ip_blacklist[MAX_CSV];
    bool enable_cors;
    char cors_allow_origin[256];
    bool send_security_headers;

    /* [web] */
    char web_title[256];
    char web_theme[16];
    bool show_server_info;
    bool show_file_size;
    bool show_file_mtime;
    bool show_file_ext_badge;
    char date_time_format[64];
    char page_footer[512];

    /* [console] */
    bool enable_dashboard;
    bool enable_color;
    int  refresh_interval_ms;
    bool show_config_panel;
    bool show_network_panel;
    bool show_transfers_panel;
    bool show_clients_panel;
    bool show_logs_panel;
    int  max_visible_transfers;
    int  max_visible_clients;
    int  max_visible_logs;
    char log_level[16];
    bool log_user_agent;
    bool log_to_file;
    char log_file_path[MAX_PATH_U8];
    bool open_browser_on_start;
    bool pause_on_exit;
    char console_title[256];

    /* Runtime metadata */
    bool config_loaded;
    char config_source_path[MAX_PATH_U8];
    int  config_loaded_keys;
    char resolved_root[MAX_PATH_U8];
} Config;

typedef struct {
    uint64_t bucket_tick[SPEED_BUCKETS]; /* ms / 100 */
    uint64_t bucket_bytes[SPEED_BUCKETS];
} SpeedWindow;

typedef struct {
    CRITICAL_SECTION cs;
    double next_free_sec;
} GlobalRateLimiter;

typedef struct {
    bool     used;
    int      tid;
    bool     is_upload; /* false=DOWN, true=UP */
    char     client_ip[64];
    char     ip_ver[4];
    char     filename[512];
    char     rel_path[512];
    int64_t  total_bytes; /* -1 if unknown */
    uint64_t transferred_bytes;
    double   start_sec;
    double   end_sec;
    char     status[16]; /* RUNNING / DONE / ABORTED */
    SpeedWindow win;
} TransferRecord;

typedef struct {
    bool     used;
    char     ip[64];
    char     ip_ver[4];
    char     device[32];
    time_t   first_seen;
    time_t   last_seen;
    int      active_conns;
    uint64_t total_requests;
    uint64_t bytes_down;
    uint64_t bytes_up;
    uint64_t files_down;
    uint64_t files_up;
    char     last_method[16];
    char     last_path[256];
    int      last_status;
} VisitorStats;

typedef struct {
    char timestamp[16];
    char level[8];
    char client_ip[64];
    char method[12];
    int  status;
    char message[384];
} LogEntry;

typedef struct {
    CRITICAL_SECTION cs;
    CRITICAL_SECTION log_file_cs;

    double   start_sec;
    int      active_connections;
    int      peak_connections;

    uint64_t total_requests;
    uint64_t total_downloads;
    uint64_t total_uploads;
    uint64_t total_bytes_down;
    uint64_t total_bytes_up;
    uint64_t total_errors;
    uint64_t total_blocked;

    SpeedWindow down_win;
    SpeedWindow up_win;
    double   peak_down_bps;
    double   peak_up_bps;

    int next_tid;
    TransferRecord active_transfers[MAX_ACTIVE_XFER];
    TransferRecord recent_transfers[MAX_RECENT_XFER];
    int recent_count;

    VisitorStats visitors[MAX_VISITORS];
    int visitor_count;

    LogEntry logs[MAX_LOGS];
    int log_head;
    int log_count;

    char ipv4_status[128];
    char ipv6_status[128];
    char ipv4_urls[MAX_LOCAL_URLS][128];
    int  ipv4_url_count;
    char ipv6_urls[MAX_LOCAL_URLS][128];
    int  ipv6_url_count;

    GlobalRateLimiter down_limiter;
    GlobalRateLimiter up_limiter;
} StatsManager;

typedef struct {
    Config cfg;
    CRITICAL_SECTION cfg_cs;
    char cli_config_path[MAX_PATH_U8];
    char self_exec_path[MAX_PATH_U8];
    StatsManager stats;
    volatile LONG stop_flag;
    SOCKET sock_v4;
    SOCKET sock_v6;
    HANDLE th_v4;
    HANDLE th_v6;
} ServerCtx;

/* Config & Utility functions (config_and_util.c) */
void config_set_defaults(Config *cfg);
void config_load(Config *cfg, const char *cli_path, char *warn_buf, size_t warn_sz);
bool config_generate_file(const char *target_path);
int  config_effective_ipv4_port(const Config *cfg);
int  config_effective_ipv6_port(const Config *cfg);
size_t config_io_chunk_bytes(const Config *cfg);
int  config_log_level_num(const Config *cfg);
int  config_dump_all_lines(const Config *cfg, char out_lines[][256], int max_lines);

double monotonic_sec(void);
uint64_t monotonic_ms(void);

wchar_t *utf8_to_wide(const char *s);
char    *wide_to_utf8(const wchar_t *ws);
void     str_copy(char *dst, size_t dst_sz, const char *src);
int      str_icmp(const char *a, const char *b);
bool     str_istarts(const char *s, const char *prefix);
void     format_bytes(double num, char *out, size_t sz);
void     format_speed(double bps, char *out, size_t sz);
void     format_duration(double sec, char *out, size_t sz);
void     format_http_date(time_t t, char *out, size_t sz);
int      utf8_display_width(const char *s);
void     fit_text_u8(const char *src, int max_cols, bool align_right, char *out, size_t out_sz);

void normalize_ip(const char *raw, char *out, size_t sz);
bool is_ipv6_str(const char *ip);
void parse_user_agent(const char *ua, char *out, size_t sz);
void detect_local_ips(char v4[][64], int *v4_n, int max_v4, char v6[][64], int *v6_n, int max_v6);

bool wildcard_match_ci(const char *pat, const char *str);
bool check_ip_allowed(const char *client_ip, const Config *cfg);
bool check_basic_auth(const char *auth_hdr, const Config *cfg, bool is_write);
bool sanitize_filename_u8(const char *raw, bool do_sanitize, char *out, size_t out_sz);
bool check_extension_allowed(const char *filename, const Config *cfg, char *err_buf, size_t err_sz);
bool resolve_safe_path(const char *root_dir, const char *rel_url, const Config *cfg, char *out, size_t out_sz);
bool should_hide_entry(const char *name, const char *full_path, const Config *cfg, const char *self_exec_path);
bool pick_upload_destination(const char *dest_dir, const char *filename, const char *policy,
                             char *final_path, size_t fp_sz, char *final_name, size_t fn_sz,
                             char *err_buf, size_t err_sz);

bool file_exists_u8(const char *path);
bool is_dir_u8(const char *path);
bool is_symlink_u8(const char *path);
bool is_hidden_win_u8(const char *path);
bool get_file_stat_u8(const char *path, int64_t *size_out, time_t *mtime_out, bool *is_dir_out);
bool get_free_disk_u8(const char *dir_path, uint64_t *free_bytes);
bool mkdir_recursive_u8(const char *dir_path);

const char *guess_mime_type(const char *path);
bool is_previewable_ext(const char *ext);
void url_decode(const char *src, char *dst, size_t dst_sz);
void url_encode(const char *src, char *dst, size_t dst_sz, bool keep_slash);
void make_content_disposition(const char *filename, bool force_attachment, char *out, size_t out_sz);
void json_escape_append(char **buf, size_t *len, size_t *cap, const char *s);
void html_escape(const char *src, char *dst, size_t dst_sz);
void buf_append(char **buf, size_t *len, size_t *cap, const char *data, size_t n);
void buf_append_str(char **buf, size_t *len, size_t *cap, const char *s);
void buf_append_fmt(char **buf, size_t *len, size_t *cap, const char *fmt, ...);

/* Stats & Terminal Dashboard (stats_and_tui.c) */
void stats_init(StatsManager *st);
void stats_destroy(StatsManager *st);
bool stats_try_acquire_conn(ServerCtx *ctx, const char *client_ip, char *reason, size_t r_sz);
void stats_release_conn(ServerCtx *ctx, const char *client_ip);
void stats_record_request(ServerCtx *ctx, const char *client_ip, const char *method,
                          const char *path, int status, const char *ua);
int  stats_start_transfer(ServerCtx *ctx, bool is_upload, const char *client_ip,
                          const char *filename, const char *rel_path, int64_t total_bytes);
void stats_add_transfer_bytes(ServerCtx *ctx, int tid, uint64_t nbytes);
void stats_finish_transfer(ServerCtx *ctx, int tid, const char *status,
                           uint64_t *bytes_out, double *avg_bps_out);
void stats_log(ServerCtx *ctx, const char *level, const char *client_ip,
               const char *method, int status, const char *fmt, ...);
void stats_clear_logs(ServerCtx *ctx);
void rate_limiter_consume(GlobalRateLimiter *lim, uint64_t nbytes, int limit_kbps, volatile LONG *stop_flag);
double speed_window_rate(const SpeedWindow *w, uint64_t now_tick);

bool enable_windows_console_vt(const char *title);
void run_terminal_dashboard(ServerCtx *ctx);

/* HTTP Server (http_server.c) */
void server_get_cfg_copy(ServerCtx *ctx, Config *out);
void server_reload_config(ServerCtx *ctx, char *msg_out, size_t msg_sz);
bool server_start(ServerCtx *ctx);
void server_stop(ServerCtx *ctx);
void server_primary_url(ServerCtx *ctx, char *out, size_t out_sz);

/* Embedded Web UI (web_ui.h) */
char *build_web_html_template(void);

#endif /* LAN_SHARE_H */
