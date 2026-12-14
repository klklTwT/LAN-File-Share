#include "lan_share.h"
#include "web_ui.h"
#include <ctype.h>
#include <process.h>

/* ============================================================================
 *  Server Config Access & Reload
 * ============================================================================ */

void server_get_cfg_copy(ServerCtx *ctx, Config *out) {
    EnterCriticalSection(&ctx->cfg_cs);
    *out = ctx->cfg;
    LeaveCriticalSection(&ctx->cfg_cs);
}

void server_reload_config(ServerCtx *ctx, char *msg_out, size_t msg_sz) {
    Config nc;
    char warn[256] = "";
    config_load(&nc, ctx->cli_config_path[0] ? ctx->cli_config_path : NULL, warn, sizeof(warn));

    EnterCriticalSection(&ctx->cfg_cs);
    /* Preserve already-bound network listener parameters */
    nc.enable_ipv4 = ctx->cfg.enable_ipv4;
    nc.enable_ipv6 = ctx->cfg.enable_ipv6;
    str_copy(nc.bind_ipv4, sizeof(nc.bind_ipv4), ctx->cfg.bind_ipv4);
    str_copy(nc.bind_ipv6, sizeof(nc.bind_ipv6), ctx->cfg.bind_ipv6);
    nc.port = ctx->cfg.port;
    nc.ipv4_port = ctx->cfg.ipv4_port;
    nc.ipv6_port = ctx->cfg.ipv6_port;
    ctx->cfg = nc;
    LeaveCriticalSection(&ctx->cfg_cs);

    if (nc.config_loaded) {
        snprintf(msg_out, msg_sz, "配置已热重载: %s (%d 项)", CONFIG_FILENAME, nc.config_loaded_keys);
    } else {
        snprintf(msg_out, msg_sz, "未检测到 %s，保持默认配置（未创建文件）", CONFIG_FILENAME);
    }
    stats_log(ctx, "INFO", "-", "-", 0, "%s", msg_out);
}

void server_primary_url(ServerCtx *ctx, char *out, size_t out_sz) {
    Config cfg;
    server_get_cfg_copy(ctx, &cfg);
    EnterCriticalSection(&ctx->stats.cs);
    bool has4 = ctx->stats.ipv4_url_count > 0;
    bool has6 = ctx->stats.ipv6_url_count > 0;
    LeaveCriticalSection(&ctx->stats.cs);
    if (has4) snprintf(out, out_sz, "http://127.0.0.1:%d/", config_effective_ipv4_port(&cfg));
    else if (has6) snprintf(out, out_sz, "http://[::1]:%d/", config_effective_ipv6_port(&cfg));
    else out[0] = '\0';
}

/* ============================================================================
 *  Buffered Socket Reader & Reliable Send Helpers
 * ============================================================================ */

typedef struct {
    SOCKET sock;
    char  *buf;
    size_t len;
    size_t cap;
} BufReader;

static void br_init(BufReader *br, SOCKET s) {
    br->sock = s;
    br->cap = 16384;
    br->buf = (char *)malloc(br->cap);
    br->len = 0;
}

static void br_free(BufReader *br) {
    free(br->buf);
    br->buf = NULL;
    br->len = br->cap = 0;
}

static void br_consume(BufReader *br, size_t n) {
    if (n >= br->len) {
        br->len = 0;
    } else if (n > 0) {
        memmove(br->buf, br->buf + n, br->len - n);
        br->len -= n;
    }
}

static const char *mem_find(const char *hay, size_t hlen, const char *needle, size_t nlen) {
    if (nlen == 0) return hay;
    if (nlen > hlen) return NULL;
    const char *end = hay + (hlen - nlen + 1);
    for (const char *p = hay; p < end; p++) {
        if (*p == *needle && memcmp(p, needle, nlen) == 0) return p;
    }
    return NULL;
}

static int br_read_headers(BufReader *br, char **hdr_out, size_t *hdr_len_out) {
    const size_t MAX_HDR = 65536;
    while (true) {
        const char *pos = mem_find(br->buf, br->len, "\r\n\r\n", 4);
        if (pos) {
            size_t hlen = (size_t)(pos - br->buf);
            char *res = (char *)malloc(hlen + 1);
            if (!res) return -1;
            memcpy(res, br->buf, hlen);
            res[hlen] = '\0';
            br_consume(br, hlen + 4);
            *hdr_out = res;
            *hdr_len_out = hlen;
            return 1;
        }
        if (br->len >= MAX_HDR) return -2; /* Too large */
        if (br->len + 4096 > br->cap) {
            size_t ncap = br->cap * 2;
            if (ncap > MAX_HDR + 4096) ncap = MAX_HDR + 4096;
            char *nb = (char *)realloc(br->buf, ncap);
            if (!nb) return -1;
            br->buf = nb;
            br->cap = ncap;
        }
        int r = recv(br->sock, br->buf + br->len, (int)(br->cap - br->len), 0);
        if (r <= 0) return 0;
        br->len += (size_t)r;
    }
}

static int br_read_chunk(BufReader *br, char *dst, size_t max_len) {
    if (br->len > 0) {
        size_t take = br->len < max_len ? br->len : max_len;
        memcpy(dst, br->buf, take);
        br_consume(br, take);
        return (int)take;
    }
    int to_read = (max_len > 0x3FFFFFFF) ? 0x3FFFFFFF : (int)max_len;
    return recv(br->sock, dst, to_read, 0);
}

static bool send_all(SOCKET s, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int chunk = (len - sent > 1048576) ? 1048576 : (int)(len - sent);
        int n = send(s, data + sent, chunk, 0);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static void graceful_drain_close(SOCKET s) {
    shutdown(s, SD_SEND);
    DWORD tmo = 350;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof(tmo));
    double deadline = monotonic_sec() + 0.8;
    char tmp[16384];
    size_t drained = 0;
    while (monotonic_sec() < deadline && drained < 4 * 1024 * 1024) {
        int r = recv(s, tmp, sizeof(tmp), 0);
        if (r <= 0) break;
        drained += (size_t)r;
    }
}

/* ============================================================================
 *  HTTP Request / Header / Query Parsing & Response Builders
 * ============================================================================ */

#define MAX_HTTP_HDRS 64

typedef struct {
    char key[64];
    char val[512];
} HttpHdr;

typedef struct {
    char    method[16];
    char    raw_target[2048];
    char    path[2048];
    char    query[2048];
    char    http_ver[16];
    HttpHdr hdrs[MAX_HTTP_HDRS];
    int     hdr_count;
} HttpReq;

static const char *req_hdr(const HttpReq *req, const char *name) {
    for (int i = 0; i < req->hdr_count; i++) {
        if (str_icmp(req->hdrs[i].key, name) == 0) return req->hdrs[i].val;
    }
    return NULL;
}

static bool query_get_param(const char *query, const char *key, char *out, size_t out_sz) {
    out[0] = '\0';
    if (!query || !*query) return false;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = (const char *)memchr(p, '=', seg_len);
        size_t name_len = eq ? (size_t)(eq - p) : seg_len;
        if (name_len == klen && _strnicmp(p, key, klen) == 0) {
            if (eq) {
                char enc[2048];
                size_t vlen = seg_len - name_len - 1;
                if (vlen >= sizeof(enc)) vlen = sizeof(enc) - 1;
                memcpy(enc, eq + 1, vlen);
                enc[vlen] = '\0';
                for (size_t i = 0; i < vlen; i++) if (enc[i] == '+') enc[i] = ' ';
                url_decode(enc, out, out_sz);
            }
            return true;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

static bool parse_http_request(char *raw, HttpReq *req) {
    memset(req, 0, sizeof(*req));
    char *line_end = strstr(raw, "\r\n");
    if (line_end) *line_end = '\0';
    char *sp1 = strchr(raw, ' ');
    if (!sp1) return false;
    *sp1 = '\0';
    char *sp2 = strchr(sp1 + 1, ' ');
    if (sp2) {
        *sp2 = '\0';
        str_copy(req->http_ver, sizeof(req->http_ver), sp2 + 1);
    } else {
        str_copy(req->http_ver, sizeof(req->http_ver), "HTTP/1.1");
    }
    str_copy(req->method, sizeof(req->method), raw);
    for (char *m = req->method; *m; m++) *m = (char)toupper((unsigned char)*m);
    str_copy(req->raw_target, sizeof(req->raw_target), sp1 + 1);

    /* Split path & query */
    char *q = strchr(req->raw_target, '?');
    if (q) {
        char enc_path[2048];
        size_t plen = (size_t)(q - req->raw_target);
        if (plen >= sizeof(enc_path)) plen = sizeof(enc_path) - 1;
        memcpy(enc_path, req->raw_target, plen);
        enc_path[plen] = '\0';
        url_decode(enc_path, req->path, sizeof(req->path));
        str_copy(req->query, sizeof(req->query), q + 1);
    } else {
        url_decode(req->raw_target, req->path, sizeof(req->path));
        req->query[0] = '\0';
    }

    if (!line_end) return true;
    char *p = line_end + 2;
    while (*p && req->hdr_count < MAX_HTTP_HDRS) {
        char *next = strstr(p, "\r\n");
        if (next) *next = '\0';
        char *colon = strchr(p, ':');
        if (colon) {
            *colon = '\0';
            char *k = p;
            char *v = colon + 1;
            while (*v == ' ' || *v == '\t') v++;
            str_copy(req->hdrs[req->hdr_count].key, sizeof(req->hdrs[0].key), k);
            str_copy(req->hdrs[req->hdr_count].val, sizeof(req->hdrs[0].val), v);
            req->hdr_count++;
        }
        if (!next) break;
        p = next + 2;
    }
    return true;
}

static const char *http_reason(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 411: return "Length Required";
        case 413: return "Payload Too Large";
        case 416: return "Range Not Satisfiable";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        case 507: return "Insufficient Storage";
        default:  return "OK";
    }
}

static bool send_response_headers(SOCKET s, int status, const char *extra_hdrs, const Config *cfg, bool keep_alive) {
    char date_s[64];
    format_http_date(time(NULL), date_s, sizeof(date_s));
    char *buf = NULL;
    size_t len = 0, cap = 0;

    buf_append_fmt(&buf, &len, &cap,
                   "HTTP/1.1 %d %s\r\n"
                   "Server: LANFileShare/%s (%s)\r\n"
                   "Date: %s\r\n"
                   "Connection: %s\r\n",
                   status, http_reason(status), APP_VERSION, ENGINE_NAME, date_s,
                   keep_alive ? "keep-alive" : "close");
    if (keep_alive) {
        buf_append_fmt(&buf, &len, &cap, "Keep-Alive: timeout=%d\r\n", cfg->keep_alive_timeout_sec);
    }
    if (cfg->enable_cors) {
        buf_append_fmt(&buf, &len, &cap,
                       "Access-Control-Allow-Origin: %s\r\n"
                       "Access-Control-Allow-Methods: GET, HEAD, POST, OPTIONS\r\n"
                       "Access-Control-Allow-Headers: Content-Type, Authorization, Range\r\n",
                       cfg->cors_allow_origin);
    }
    if (cfg->send_security_headers) {
        buf_append_str(&buf, &len, &cap, "X-Content-Type-Options: nosniff\r\nReferrer-Policy: same-origin\r\n");
    }
    if (extra_hdrs && *extra_hdrs) {
        buf_append_str(&buf, &len, &cap, extra_hdrs);
    }
    buf_append_str(&buf, &len, &cap, "\r\n");

    bool ok = buf ? send_all(s, buf, len) : false;
    free(buf);
    return ok;
}

static bool send_simple(SOCKET s, int status, const char *body, const char *ctype,
                        const char *extra, const Config *cfg, bool keep_alive) {
    size_t blen = body ? strlen(body) : 0;
    char hdr[1024];
    snprintf(hdr, sizeof(hdr), "Content-Type: %s\r\nContent-Length: %llu\r\n%s",
             ctype ? ctype : "text/plain; charset=utf-8",
             (unsigned long long)blen, extra ? extra : "");
    if (!send_response_headers(s, status, hdr, cfg, keep_alive)) return false;
    if (blen > 0) return send_all(s, body, blen);
    return true;
}

static bool send_json_error(SOCKET s, int status, const char *err_msg, const Config *cfg, bool keep_alive) {
    char *jb = NULL;
    size_t jlen = 0, jcap = 0;
    buf_append_str(&jb, &jlen, &jcap, "{\"ok\":false,\"error\":");
    json_escape_append(&jb, &jlen, &jcap, err_msg ? err_msg : "error");
    buf_append_str(&jb, &jlen, &jcap, "}");
    bool ok = send_simple(s, status, jb ? jb : "{}", "application/json; charset=utf-8", NULL, cfg, keep_alive);
    free(jb);
    return ok;
}

/* ============================================================================
 *  Directory Listing & Template Injection
 * ============================================================================ */

static int count_folder_items_u8(const char *dir_u8) {
    char pat[MAX_PATH_U8 + 16];
    snprintf(pat, sizeof(pat), "%s\\*", dir_u8);
    wchar_t *wp = utf8_to_wide(pat);
    if (!wp) return -1;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wp, &fd);
    free(wp);
    if (h == INVALID_HANDLE_VALUE) return -1;
    int cnt = 0;
    do {
        if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) cnt++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return cnt;
}

static char *replace_once_alloc(const char *src, const char *needle, const char *repl) {
    const char *pos = strstr(src, needle);
    if (!pos) return _strdup(src);
    size_t nlen = strlen(needle), rlen = strlen(repl), slen = strlen(src);
    size_t pre = (size_t)(pos - src);
    size_t post = slen - pre - nlen;
    char *out = (char *)malloc(pre + rlen + post + 1);
    if (!out) return NULL;
    memcpy(out, src, pre);
    memcpy(out + pre, repl, rlen);
    memcpy(out + pre + rlen, pos + nlen, post);
    out[pre + rlen + post] = '\0';
    return out;
}

static char *replace_all_alloc(const char *src, const char *needle, const char *repl) {
    char *cur = _strdup(src);
    while (cur && strstr(cur, needle)) {
        char *nxt = replace_once_alloc(cur, needle, repl);
        free(cur);
        cur = nxt;
    }
    return cur;
}

static bool serve_directory(ServerCtx *ctx, SOCKET s, const char *client_ip, const HttpReq *req,
                            const char *full_dir, const char *rel_dir, const Config *cfg,
                            const char *ua, bool keep_alive) {
    char pat[MAX_PATH_U8];
    snprintf(pat, sizeof(pat), "%s\\*", full_dir);
    wchar_t *wpat = utf8_to_wide(pat);
    WIN32_FIND_DATAW fd;
    HANDLE h = wpat ? FindFirstFileW(wpat, &fd) : INVALID_HANDLE_VALUE;
    free(wpat);
    if (h == INVALID_HANDLE_VALUE) {
        stats_record_request(ctx, client_ip, req->method, req->path, 500, ua);
        send_simple(s, 500, "读取目录失败", "text/plain; charset=utf-8", NULL, cfg, keep_alive);
        return keep_alive;
    }

    char *jb = NULL;
    size_t jlen = 0, jcap = 0;
    buf_append_str(&jb, &jlen, &jcap, "{\"app_name\":");
    json_escape_append(&jb, &jlen, &jcap, APP_NAME);
    buf_append_str(&jb, &jlen, &jcap, ",\"engine\":");
    json_escape_append(&jb, &jlen, &jcap, ENGINE_NAME);
    buf_append_str(&jb, &jlen, &jcap, ",\"rel_dir\":");
    json_escape_append(&jb, &jlen, &jcap, rel_dir);
    buf_append_str(&jb, &jlen, &jcap, ",\"entries\":[");

    int item_count = 0;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        char *name = wide_to_utf8(fd.cFileName);
        if (!name) continue;
        bool is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        bool is_sym = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        if (is_sym && !cfg->follow_symlinks) { free(name); continue; }
        if (is_dir && !cfg->allow_subdirectories) { free(name); continue; }

        char epath[MAX_PATH_U8];
        snprintf(epath, sizeof(epath), "%s\\%s", full_dir, name);
        if (should_hide_entry(name, epath, cfg, ctx->self_exec_path)) { free(name); continue; }

        LARGE_INTEGER sz;
        sz.HighPart = (LONG)fd.nFileSizeHigh;
        sz.LowPart = fd.nFileSizeLow;
        int64_t fsize = is_dir ? 0 : sz.QuadPart;

        ULARGE_INTEGER ull;
        ull.LowPart = fd.ftLastWriteTime.dwLowDateTime;
        ull.HighPart = fd.ftLastWriteTime.dwHighDateTime;
        time_t mt = (ull.QuadPart >= 116444736000000000ULL)
                    ? (time_t)((ull.QuadPart - 116444736000000000ULL) / 10000000ULL) : 0;
        struct tm lt;
        char mt_str[64] = "-";
        if (localtime_s(&lt, &mt) == 0) {
            if (strftime(mt_str, sizeof(mt_str), cfg->date_time_format, &lt) == 0) {
                strftime(mt_str, sizeof(mt_str), "%Y-%m-%d %H:%M:%S", &lt);
            }
        }

        const char *dot = is_dir ? NULL : strrchr(name, '.');
        char ext[64] = "";
        if (dot) {
            str_copy(ext, sizeof(ext), dot);
            for (char *p = ext; *p; p++) *p = (char)tolower((unsigned char)*p);
        }
        int sub_cnt = (is_dir && cfg->calculate_folder_count) ? count_folder_items_u8(epath) : -1;

        if (item_count > 0) buf_append(&jb, &jlen, &jcap, ",", 1);
        buf_append_str(&jb, &jlen, &jcap, "{\"name\":");
        json_escape_append(&jb, &jlen, &jcap, name);
        buf_append_fmt(&jb, &jlen, &jcap,
                       ",\"is_dir\":%s,\"size\":%lld,\"mtime_ts\":%lld,\"mtime_str\":",
                       is_dir ? "true" : "false", (long long)fsize, (long long)mt);
        json_escape_append(&jb, &jlen, &jcap, mt_str);
        buf_append_str(&jb, &jlen, &jcap, ",\"ext\":");
        json_escape_append(&jb, &jlen, &jcap, ext);
        buf_append_fmt(&jb, &jlen, &jcap, ",\"previewable\":%s,\"item_count\":%d}",
                       (!is_dir && is_previewable_ext(ext)) ? "true" : "false", sub_cnt);
        item_count++;
        free(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    buf_append_fmt(&jb, &jlen, &jcap,
                   "],\"cfg\":{"
                   "\"allow_subdirectories\":%s,\"folders_first\":%s,"
                   "\"default_sort_by\":",
                   cfg->allow_subdirectories ? "true" : "false",
                   cfg->folders_first ? "true" : "false");
    json_escape_append(&jb, &jlen, &jcap, cfg->default_sort_by);
    buf_append_str(&jb, &jlen, &jcap, ",\"default_sort_order\":");
    json_escape_append(&jb, &jlen, &jcap, cfg->default_sort_order);
    buf_append_fmt(&jb, &jlen, &jcap,
                   ",\"enable_download\":%s,\"enable_upload\":%s,\"enable_multi_upload\":%s,"
                   "\"enable_drag_upload\":%s,\"force_download\":%s,\"enable_mkdir\":%s,"
                   "\"enable_delete\":%s,\"enable_rename\":%s,\"enable_search\":%s,"
                   "\"enable_preview_links\":%s,\"max_upload_size_mb\":%d,"
                   "\"show_server_info\":%s,\"show_file_size\":%s,\"show_file_mtime\":%s,"
                   "\"show_file_ext_badge\":%s,\"page_footer\":",
                   cfg->enable_download ? "true" : "false",
                   cfg->enable_upload ? "true" : "false",
                   cfg->enable_multi_upload ? "true" : "false",
                   cfg->enable_drag_upload ? "true" : "false",
                   cfg->force_download ? "true" : "false",
                   cfg->enable_mkdir ? "true" : "false",
                   cfg->enable_delete ? "true" : "false",
                   cfg->enable_rename ? "true" : "false",
                   cfg->enable_search ? "true" : "false",
                   cfg->enable_preview_links ? "true" : "false",
                   cfg->max_upload_size_mb,
                   cfg->show_server_info ? "true" : "false",
                   cfg->show_file_size ? "true" : "false",
                   cfg->show_file_mtime ? "true" : "false",
                   cfg->show_file_ext_badge ? "true" : "false");
    json_escape_append(&jb, &jlen, &jcap, cfg->page_footer);
    buf_append_str(&jb, &jlen, &jcap, "}}");

    char title_esc[512];
    html_escape(cfg->web_title, title_esc, sizeof(title_esc));

    char *tpl = build_web_html_template();
    char *p1 = tpl ? replace_all_alloc(tpl, "__THEME__", cfg->web_theme) : NULL;
    free(tpl);
    char *p2 = p1 ? replace_all_alloc(p1, "__PAGE_TITLE__", title_esc) : NULL;
    free(p1);
    char *page = p2 ? replace_once_alloc(p2, "__INIT_JSON__", jb ? jb : "{}") : NULL;
    free(p2);
    free(jb);

    if (!page) {
        send_simple(s, 500, "内存不足", "text/plain; charset=utf-8", NULL, cfg, false);
        return false;
    }

    size_t body_len = strlen(page);
    stats_record_request(ctx, client_ip, req->method, req->path, 200, ua);
    stats_log(ctx, "INFO", client_ip, req->method, 200, "浏览目录 /%s%s (%d 项)", rel_dir, rel_dir[0] ? "/" : "", item_count);

    char hdr[256];
    snprintf(hdr, sizeof(hdr), "Content-Type: text/html; charset=utf-8\r\nContent-Length: %llu\r\nCache-Control: no-store\r\n",
             (unsigned long long)body_len);
    bool ok = send_response_headers(s, 200, hdr, cfg, keep_alive);
    if (ok && strcmp(req->method, "HEAD") != 0) {
        ok = send_all(s, page, body_len);
    }
    free(page);
    return ok && keep_alive;
}

/* ============================================================================
 *  File Download (64-bit >4GB Support, Range 206, ETag 304, Rate Limiting)
 * ============================================================================ */

static bool serve_file(ServerCtx *ctx, SOCKET s, const char *client_ip, const HttpReq *req,
                       const char *full_path, const Config *cfg, const char *ua, bool keep_alive) {
    int64_t file_size = 0;
    time_t mtime = 0;
    bool is_dir = false;
    if (!get_file_stat_u8(full_path, &file_size, &mtime, &is_dir) || is_dir) {
        stats_record_request(ctx, client_ip, req->method, req->path, 404, ua);
        send_simple(s, 404, "Not Found", "text/plain; charset=utf-8", NULL, cfg, keep_alive);
        return keep_alive;
    }

    char etag[64], last_mod[64], cache_hdr[64];
    snprintf(etag, sizeof(etag), "\"%llx-%llx\"", (unsigned long long)file_size, (unsigned long long)mtime);
    format_http_date(mtime, last_mod, sizeof(last_mod));
    if (cfg->cache_control_max_age > 0) snprintf(cache_hdr, sizeof(cache_hdr), "public, max-age=%d", cfg->cache_control_max_age);
    else str_copy(cache_hdr, sizeof(cache_hdr), "no-cache");

    const char *range_hdr = req_hdr(req, "range");
    const char *inm = req_hdr(req, "if-none-match");
    if (cfg->enable_etag && !range_hdr && inm && (strcmp(inm, etag) == 0 || strcmp(inm, "*") == 0)) {
        char extra[256];
        snprintf(extra, sizeof(extra), "ETag: %s\r\nLast-Modified: %s\r\nCache-Control: %s\r\nContent-Length: 0\r\n",
                 etag, last_mod, cache_hdr);
        stats_record_request(ctx, client_ip, req->method, req->path, 304, ua);
        send_response_headers(s, 304, extra, cfg, keep_alive);
        return keep_alive;
    }

    int64_t start = 0, end = file_size > 0 ? (file_size - 1) : 0;
    int status = 200;
    if (cfg->enable_range_requests && range_hdr && str_istarts(range_hdr, "bytes=") && file_size > 0) {
        const char *spec = range_hdr + 6;
        const char *dash = strchr(spec, '-');
        if (dash) {
            if (dash == spec) {
                int64_t suffix = _strtoi64(dash + 1, NULL, 10);
                if (suffix > 0) {
                    start = file_size - suffix;
                    if (start < 0) start = 0;
                    end = file_size - 1;
                    status = 206;
                }
            } else {
                start = _strtoi64(spec, NULL, 10);
                if (dash[1] != '\0' && dash[1] != ',') end = _strtoi64(dash + 1, NULL, 10);
                else end = file_size - 1;
                if (start < 0 || start >= file_size || end < start) {
                    char cr[128];
                    snprintf(cr, sizeof(cr), "Content-Range: bytes */%lld\r\nContent-Length: 0\r\n", (long long)file_size);
                    stats_record_request(ctx, client_ip, req->method, req->path, 416, ua);
                    send_response_headers(s, 416, cr, cfg, keep_alive);
                    return keep_alive;
                }
                if (end >= file_size) end = file_size - 1;
                status = 206;
            }
        }
    }

    int64_t content_len = file_size > 0 ? (end - start + 1) : 0;
    const char *fname = strrchr(full_path, '\\');
    fname = fname ? (fname + 1) : full_path;

    char qdl[16], qprev[16];
    bool want_dl = cfg->force_download || (query_get_param(req->query, "download", qdl, sizeof(qdl)) && strcmp(qdl, "1") == 0);
    if (!cfg->force_download && query_get_param(req->query, "preview", qprev, sizeof(qprev)) && strcmp(qprev, "1") == 0) {
        want_dl = false;
    }

    char disp[1400];
    make_content_disposition(fname, want_dl, disp, sizeof(disp));

    char *extra = NULL;
    size_t elen = 0, ecap = 0;
    buf_append_fmt(&extra, &elen, &ecap,
                   "Content-Type: %s\r\nContent-Length: %lld\r\nContent-Disposition: %s\r\nCache-Control: %s\r\n",
                   guess_mime_type(full_path), (long long)content_len, disp, cache_hdr);
    if (cfg->enable_etag) {
        buf_append_fmt(&extra, &elen, &ecap, "ETag: %s\r\nLast-Modified: %s\r\n", etag, last_mod);
    }
    if (cfg->enable_range_requests) {
        buf_append_str(&extra, &elen, &ecap, "Accept-Ranges: bytes\r\n");
    }
    if (status == 206) {
        buf_append_fmt(&extra, &elen, &ecap, "Content-Range: bytes %lld-%lld/%lld\r\n",
                       (long long)start, (long long)end, (long long)file_size);
    }

    stats_record_request(ctx, client_ip, req->method, req->path, status, ua);
    bool hdr_ok = send_response_headers(s, status, extra, cfg, keep_alive);
    free(extra);
    if (!hdr_ok) return false;
    if (strcmp(req->method, "HEAD") == 0 || content_len == 0) return keep_alive;

    wchar_t *wpath = utf8_to_wide(full_path);
    HANDLE hf = wpath ? CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL) : INVALID_HANDLE_VALUE;
    free(wpath);
    if (hf == INVALID_HANDLE_VALUE) return false;

    if (start > 0) {
        LARGE_INTEGER pos;
        pos.QuadPart = start;
        SetFilePointerEx(hf, pos, NULL, FILE_BEGIN);
    }

    char sz_s[32];
    format_bytes((double)content_len, sz_s, sizeof(sz_s));
    int tid = stats_start_transfer(ctx, false, client_ip, fname, req->path, content_len);
    stats_log(ctx, "INFO", client_ip, req->method, status, "开始下载 %s (%s)", fname, sz_s);

    size_t chunk_sz = config_io_chunk_bytes(cfg);
    char *io_buf = (char *)malloc(chunk_sz);
    int64_t remaining = content_len;
    uint64_t sent_total = 0;
    double conn_start = monotonic_sec();
    bool ok = (io_buf != NULL);

    while (ok && remaining > 0 && !InterlockedCompareExchange(&ctx->stop_flag, 0, 0)) {
        Config cur;
        server_get_cfg_copy(ctx, &cur);
        size_t eff_chunk = chunk_sz;
        int lim_k = 0;
        if (cur.download_speed_limit_kbps > 0) lim_k = cur.download_speed_limit_kbps;
        if (cur.total_download_limit_kbps > 0 && (lim_k == 0 || cur.total_download_limit_kbps < lim_k)) lim_k = cur.total_download_limit_kbps;
        if (lim_k > 0) {
            size_t cap_c = (size_t)lim_k * 1024 / 10;
            if (cap_c < 4096) cap_c = 4096;
            if (cap_c < eff_chunk) eff_chunk = cap_c;
        }
        DWORD to_read = (remaining < (int64_t)eff_chunk) ? (DWORD)remaining : (DWORD)eff_chunk;
        DWORD got = 0;
        if (!ReadFile(hf, io_buf, to_read, &got, NULL) || got == 0) break;
        if (!send_all(s, io_buf, got)) { ok = false; break; }
        remaining -= got;
        sent_total += got;
        stats_add_transfer_bytes(ctx, tid, got);

        if (cur.total_download_limit_kbps > 0) {
            rate_limiter_consume(&ctx->stats.down_limiter, got, cur.total_download_limit_kbps, &ctx->stop_flag);
        }
        if (cur.download_speed_limit_kbps > 0) {
            double target = (double)sent_total / ((double)cur.download_speed_limit_kbps * 1024.0);
            while (!InterlockedCompareExchange(&ctx->stop_flag, 0, 0)) {
                double rem = target - (monotonic_sec() - conn_start);
                if (rem <= 0.003) break;
                DWORD ms = (DWORD)(rem * 1000.0);
                if (ms > 50) ms = 50;
                if (ms < 1) ms = 1;
                Sleep(ms);
            }
        }
    }

    free(io_buf);
    CloseHandle(hf);

    uint64_t done_b = 0;
    double avg_bps = 0;
    bool finished = ok && (remaining == 0);
    stats_finish_transfer(ctx, tid, finished ? "DONE" : "ABORTED", &done_b, &avg_bps);
    char b_s[32], spd_s[32];
    format_bytes((double)done_b, b_s, sizeof(b_s));
    format_speed(avg_bps, spd_s, sizeof(spd_s));
    if (finished) stats_log(ctx, "INFO", client_ip, req->method, status, "下载完成 %s (%s, 均速 %s)", fname, b_s, spd_s);
    else stats_log(ctx, "WARN", client_ip, req->method, status, "下载中断 %s (%s/%s)", fname, b_s, sz_s);
    return finished && keep_alive;
}

/* ============================================================================
 *  Direct-to-Disk Streaming Upload (Raw Binary + Streaming Multipart)
 * ============================================================================ */

static int validate_upload_target(const char *rel_dir, const char *raw_name, int64_t content_len,
                                  const Config *cfg, char *dest_dir, size_t dd_sz,
                                  char *clean_name, size_t cn_sz, char *err_buf, size_t err_sz) {
    if (!cfg->enable_upload) { str_copy(err_buf, err_sz, "服务器未启用上传功能"); return 403; }
    if (!sanitize_filename_u8(raw_name, cfg->sanitize_filename, clean_name, cn_sz)) {
        str_copy(err_buf, err_sz, "无效的文件名"); return 400;
    }
    if (!check_extension_allowed(clean_name, cfg, err_buf, err_sz)) return 403;

    if (content_len >= 0 && cfg->max_upload_size_mb > 0) {
        int64_t lim = (int64_t)cfg->max_upload_size_mb * 1024LL * 1024LL;
        if (content_len > lim) {
            snprintf(err_buf, err_sz, "文件大小超过限制 (%d MB)", cfg->max_upload_size_mb);
            return 413;
        }
    }

    const char *trel = cfg->upload_dir[0] ? cfg->upload_dir : (rel_dir ? rel_dir : "");
    if (!resolve_safe_path(cfg->resolved_root, trel, cfg, dest_dir, dd_sz)) {
        str_copy(err_buf, err_sz, "非法上传目标目录"); return 403;
    }
    if (cfg->upload_dir[0] && !is_dir_u8(dest_dir)) {
        if (!mkdir_recursive_u8(dest_dir)) {
            str_copy(err_buf, err_sz, "无法创建上传目录"); return 500;
        }
    }
    if (!is_dir_u8(dest_dir)) { str_copy(err_buf, err_sz, "上传目标目录不存在"); return 404; }

    if (cfg->min_free_disk_mb > 0) {
        uint64_t free_b = 0;
        if (get_free_disk_u8(dest_dir, &free_b)) {
            uint64_t need = (uint64_t)cfg->min_free_disk_mb * 1024ULL * 1024ULL + (content_len > 0 ? (uint64_t)content_len : 0ULL);
            if (free_b < need) {
                char fb[32];
                format_bytes((double)free_b, fb, sizeof(fb));
                snprintf(err_buf, err_sz, "磁盘剩余空间不足 (剩余 %s)", fb);
                return 507;
            }
        }
    }
    return 200;
}

static bool handle_raw_upload(ServerCtx *ctx, SOCKET s, BufReader *br, const char *client_ip,
                              const HttpReq *req, const Config *cfg, const char *ua) {
    char rel_dir[MAX_PATH_U8], raw_name[512];
    query_get_param(req->query, "dir", rel_dir, sizeof(rel_dir));
    query_get_param(req->query, "filename", raw_name, sizeof(raw_name));

    const char *cl_s = req_hdr(req, "content-length");
    if (!cl_s) {
        stats_record_request(ctx, client_ip, "POST", "/__api/upload", 411, ua);
        send_json_error(s, 411, "缺少 Content-Length", cfg, false);
        return false;
    }
    int64_t content_len = _strtoi64(cl_s, NULL, 10);
    if (content_len < 0) {
        stats_record_request(ctx, client_ip, "POST", "/__api/upload", 400, ua);
        send_json_error(s, 400, "无效的 Content-Length", cfg, false);
        return false;
    }

    char dest_dir[MAX_PATH_U8], clean_name[512], err[256] = "";
    int vcode = validate_upload_target(rel_dir, raw_name, content_len, cfg, dest_dir, sizeof(dest_dir),
                                       clean_name, sizeof(clean_name), err, sizeof(err));
    if (vcode != 200) {
        stats_record_request(ctx, client_ip, "POST", "/__api/upload", vcode, ua);
        stats_log(ctx, "WARN", client_ip, "POST", vcode, "拒绝上传 %s: %s", raw_name, err);
        send_json_error(s, vcode, err, cfg, false);
        return false;
    }

    char final_path[MAX_PATH_U8], final_name[512];
    if (!pick_upload_destination(dest_dir, clean_name, cfg->upload_conflict_policy,
                                 final_path, sizeof(final_path), final_name, sizeof(final_name),
                                 err, sizeof(err))) {
        stats_record_request(ctx, client_ip, "POST", "/__api/upload", 409, ua);
        stats_log(ctx, "WARN", client_ip, "POST", 409, "%s", err);
        send_json_error(s, 409, err, cfg, false);
        return false;
    }

    char write_path[MAX_PATH_U8 + 64];
    if (cfg->upload_atomic_part_file) {
        snprintf(write_path, sizeof(write_path), "%s.lanshare.%lu.part", final_path, (unsigned long)GetCurrentThreadId());
    } else {
        str_copy(write_path, sizeof(write_path), final_path);
    }

    const char *exp = req_hdr(req, "expect");
    if (exp && str_istarts(exp, "100-continue")) {
        send_all(s, "HTTP/1.1 100 Continue\r\n\r\n", 25);
    }

    wchar_t *wwp = utf8_to_wide(write_path);
    HANDLE hf = wwp ? CreateFileW(wwp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
    free(wwp);
    if (hf == INVALID_HANDLE_VALUE) {
        stats_record_request(ctx, client_ip, "POST", "/__api/upload", 500, ua);
        send_json_error(s, 500, "无法在磁盘创建目标文件", cfg, false);
        return false;
    }

    char sz_s[32];
    format_bytes((double)content_len, sz_s, sizeof(sz_s));
    int tid = stats_start_transfer(ctx, true, client_ip, final_name, rel_dir[0] ? rel_dir : "/", content_len);
    stats_log(ctx, "INFO", client_ip, "POST", 200, "开始上传 %s (%s) -> 直写磁盘", final_name, sz_s);

    size_t chunk_sz = config_io_chunk_bytes(cfg);
    char *io_buf = (char *)malloc(chunk_sz);
    uint64_t flush_th = cfg->disk_flush_interval_kb > 0 ? ((uint64_t)cfg->disk_flush_interval_kb * 1024ULL) : 0ULL;
    int64_t remaining = content_len;
    uint64_t written = 0, since_flush = 0;
    double t0 = monotonic_sec();
    bool io_ok = (io_buf != NULL);

    while (io_ok && remaining > 0 && !InterlockedCompareExchange(&ctx->stop_flag, 0, 0)) {
        Config cur;
        server_get_cfg_copy(ctx, &cur);
        size_t eff_chunk = chunk_sz;
        int lim_k = 0;
        if (cur.upload_speed_limit_kbps > 0) lim_k = cur.upload_speed_limit_kbps;
        if (cur.total_upload_limit_kbps > 0 && (lim_k == 0 || cur.total_upload_limit_kbps < lim_k)) lim_k = cur.total_upload_limit_kbps;
        if (lim_k > 0) {
            size_t cap_c = (size_t)lim_k * 1024 / 10;
            if (cap_c < 4096) cap_c = 4096;
            if (cap_c < eff_chunk) eff_chunk = cap_c;
        }
        size_t want = (remaining < (int64_t)eff_chunk) ? (size_t)remaining : eff_chunk;
        int got = br_read_chunk(br, io_buf, want);
        if (got <= 0) { io_ok = false; str_copy(err, sizeof(err), "客户端在传输完成前断开连接"); break; }
        DWORD wdone = 0;
        if (!WriteFile(hf, io_buf, (DWORD)got, &wdone, NULL) || wdone != (DWORD)got) {
            io_ok = false; str_copy(err, sizeof(err), "磁盘写入失败"); break;
        }
        remaining -= got;
        written += (uint64_t)got;
        since_flush += (uint64_t)got;
        stats_add_transfer_bytes(ctx, tid, (uint64_t)got);

        if (flush_th > 0 && since_flush >= flush_th) {
            FlushFileBuffers(hf);
            since_flush = 0;
        }

        if (cur.total_upload_limit_kbps > 0) {
            rate_limiter_consume(&ctx->stats.up_limiter, (uint64_t)got, cur.total_upload_limit_kbps, &ctx->stop_flag);
        }
        if (cur.upload_speed_limit_kbps > 0) {
            double target = (double)written / ((double)cur.upload_speed_limit_kbps * 1024.0);
            while (!InterlockedCompareExchange(&ctx->stop_flag, 0, 0)) {
                double rem = target - (monotonic_sec() - t0);
                if (rem <= 0.003) break;
                DWORD ms = (DWORD)(rem * 1000.0);
                if (ms > 50) ms = 50;
                if (ms < 1) ms = 1;
                Sleep(ms);
            }
        }
    }
    free(io_buf);
    CloseHandle(hf);

    bool completed = io_ok && (remaining == 0);
    if (completed && strcmp(write_path, final_path) != 0) {
        wchar_t *wsrc = utf8_to_wide(write_path);
        wchar_t *wdst = utf8_to_wide(final_path);
        if (!wsrc || !wdst || !MoveFileExW(wsrc, wdst, MOVEFILE_REPLACE_EXISTING)) {
            completed = false;
            str_copy(err, sizeof(err), "重命名临时文件失败");
        }
        free(wsrc); free(wdst);
    }
    if (!completed && cfg->upload_delete_incomplete) {
        wchar_t *wdel = utf8_to_wide(write_path);
        if (wdel) { DeleteFileW(wdel); free(wdel); }
    }

    uint64_t done_b = 0;
    double avg_bps = 0;
    stats_finish_transfer(ctx, tid, completed ? "DONE" : "ABORTED", &done_b, &avg_bps);
    double elapsed = monotonic_sec() - t0;
    if (elapsed < 0.001) elapsed = 0.001;

    char act_path[600];
    snprintf(act_path, sizeof(act_path), "/__api/upload/%s", final_name);
    if (completed) {
        char b_s[32], spd_s[32];
        format_bytes((double)written, b_s, sizeof(b_s));
        format_speed((double)written / elapsed, spd_s, sizeof(spd_s));
        stats_record_request(ctx, client_ip, "POST", act_path, 200, ua);
        stats_log(ctx, "INFO", client_ip, "POST", 200, "上传完成 %s (%s, 均速 %s)", final_name, b_s, spd_s);

        char *jb = NULL;
        size_t jlen = 0, jcap = 0;
        buf_append_str(&jb, &jlen, &jcap, "{\"ok\":true,\"saved_name\":");
        json_escape_append(&jb, &jlen, &jcap, final_name);
        buf_append_fmt(&jb, &jlen, &jcap, ",\"size\":%llu,\"elapsed_ms\":%lld,\"speed_bps\":%llu}",
                       (unsigned long long)written, (long long)(elapsed * 1000.0),
                       (unsigned long long)((double)written / elapsed));
        send_simple(s, 200, jb ? jb : "{\"ok\":true}", "application/json; charset=utf-8", NULL, cfg, false);
        free(jb);
    } else {
        stats_record_request(ctx, client_ip, "POST", act_path, 500, ua);
        stats_log(ctx, "WARN", client_ip, "POST", 500, "上传中断 %s: %s", final_name, err[0] ? err : "未完成");
        send_json_error(s, 500, err[0] ? err : "上传未完成", cfg, false);
    }
    return false;
}

/* Streaming Multipart Upload (zero full-file RAM buffering) */
typedef struct {
    BufReader *br;
    char      *buf;
    size_t     len;
    size_t     cap;
    int64_t    body_rem;
    size_t     chunk_sz;
    volatile LONG *stop_flag;
} MpStream;

static bool mp_fill(MpStream *ms, size_t min_bytes) {
    while (ms->len < min_bytes && ms->body_rem > 0 && !InterlockedCompareExchange(ms->stop_flag, 0, 0)) {
        size_t want = ms->chunk_sz;
        if ((int64_t)want > ms->body_rem) want = (size_t)ms->body_rem;
        if (ms->len + want > ms->cap) {
            size_t ncap = ms->cap ? ms->cap * 2 : (ms->chunk_sz * 2);
            while (ncap < ms->len + want) ncap *= 2;
            char *nb = (char *)realloc(ms->buf, ncap);
            if (!nb) return false;
            ms->buf = nb;
            ms->cap = ncap;
        }
        int r = br_read_chunk(ms->br, ms->buf + ms->len, want);
        if (r <= 0) return false;
        ms->len += (size_t)r;
        ms->body_rem -= r;
    }
    return ms->len >= min_bytes;
}

static void mp_drop(MpStream *ms, size_t n) {
    if (n >= ms->len) ms->len = 0;
    else if (n > 0) { memmove(ms->buf, ms->buf + n, ms->len - n); ms->len -= n; }
}

static bool handle_multipart_upload(ServerCtx *ctx, SOCKET s, BufReader *br, const char *client_ip,
                                    const HttpReq *req, const Config *cfg, const char *ua) {
    if (!cfg->enable_upload) {
        stats_record_request(ctx, client_ip, "POST", req->path, 403, ua);
        send_json_error(s, 403, "上传功能未启用", cfg, false);
        return false;
    }
    const char *ct = req_hdr(req, "content-type");
    const char *cl_s = req_hdr(req, "content-length");
    if (!ct || !cl_s) {
        send_json_error(s, 400, "缺少 Content-Type 或 Content-Length", cfg, false);
        return false;
    }
    /* Extract boundary=... */
    const char *bp = ct;
    const char *found_b = NULL;
    while (*bp) {
        if (str_istarts(bp, "boundary=")) { found_b = bp + 9; break; }
        bp++;
    }
    if (!found_b) {
        send_json_error(s, 400, "缺少 multipart boundary", cfg, false);
        return false;
    }
    char bval[256];
    size_t bi = 0;
    if (*found_b == '"') found_b++;
    while (*found_b && *found_b != ';' && *found_b != '"' && *found_b != ' ' && *found_b != '\r' && bi + 1 < sizeof(bval)) {
        bval[bi++] = *found_b++;
    }
    bval[bi] = '\0';

    char delim[270], next_delim[274];
    snprintf(delim, sizeof(delim), "--%s", bval);
    snprintf(next_delim, sizeof(next_delim), "\r\n--%s", bval);
    size_t dlen = strlen(delim), ndlen = strlen(next_delim);

    const char *exp = req_hdr(req, "expect");
    if (exp && str_istarts(exp, "100-continue")) {
        send_all(s, "HTTP/1.1 100 Continue\r\n\r\n", 25);
    }

    char rel_dir[MAX_PATH_U8] = "";
    if (!query_get_param(req->query, "dir", rel_dir, sizeof(rel_dir))) {
        if (strcmp(req->path, "/__api/upload-multipart") != 0) {
            const char *p = req->path;
            while (*p == '/') p++;
            str_copy(rel_dir, sizeof(rel_dir), p);
            size_t rl = strlen(rel_dir);
            while (rl > 0 && rel_dir[rl - 1] == '/') rel_dir[--rl] = '\0';
        }
    }

    MpStream ms = { br, NULL, 0, 0, _strtoi64(cl_s, NULL, 10), config_io_chunk_bytes(cfg), &ctx->stop_flag };
    char *resp_j = NULL;
    size_t rj_len = 0, rj_cap = 0;
    buf_append_str(&resp_j, &rj_len, &rj_cap, "{\"ok\":true,\"files\":[");
    int saved_cnt = 0;
    int64_t max_b = cfg->max_upload_size_mb > 0 ? ((int64_t)cfg->max_upload_size_mb * 1024LL * 1024LL) : 0;

    if (!mp_fill(&ms, dlen + 2)) {
        free(ms.buf); free(resp_j);
        send_json_error(s, 400, "无效的 multipart 请求体", cfg, false);
        return false;
    }
    const char *first = mem_find(ms.buf, ms.len, delim, dlen);
    if (!first) {
        free(ms.buf); free(resp_j);
        send_json_error(s, 400, "未找到 multipart 分隔符", cfg, false);
        return false;
    }
    mp_drop(&ms, (size_t)(first - ms.buf) + dlen);

    while (!InterlockedCompareExchange(&ctx->stop_flag, 0, 0)) {
        if (!mp_fill(&ms, 2)) break;
        if (ms.buf[0] == '-' && ms.buf[1] == '-') break; /* final boundary */
        if (ms.buf[0] == '\r' && ms.buf[1] == '\n') mp_drop(&ms, 2);

        /* Find part header end \r\n\r\n */
        const char *hend = NULL;
        while (!(hend = mem_find(ms.buf, ms.len, "\r\n\r\n", 4))) {
            if (ms.len > 32768 || !mp_fill(&ms, ms.len + 1)) {
                free(ms.buf); free(resp_j);
                send_json_error(s, 400, "multipart 头部不完整", cfg, false);
                return false;
            }
        }
        size_t ph_len = (size_t)(hend - ms.buf);
        char *ph = (char *)malloc(ph_len + 1);
        memcpy(ph, ms.buf, ph_len);
        ph[ph_len] = '\0';
        mp_drop(&ms, ph_len + 4);

        /* Extract filename="..." */
        const char *fn_p = strstr(ph, "filename=\"");
        if (!fn_p) {
            free(ph);
            /* Skip non-file part streamingly */
            while (true) {
                const char *nx = mem_find(ms.buf, ms.len, next_delim, ndlen);
                if (nx) { mp_drop(&ms, (size_t)(nx - ms.buf) + 2 + dlen); break; }
                if (ms.len > ndlen) mp_drop(&ms, ms.len - ndlen);
                if (!mp_fill(&ms, ms.len + 1)) break;
            }
            continue;
        }
        fn_p += 10;
        char raw_fn[512];
        size_t fi = 0;
        while (*fn_p && *fn_p != '"' && fi + 1 < sizeof(raw_fn)) raw_fn[fi++] = *fn_p++;
        raw_fn[fi] = '\0';
        free(ph);

        char dest_dir[MAX_PATH_U8], clean_name[512], err[256] = "";
        int vcode = validate_upload_target(rel_dir, raw_fn, -1, cfg, dest_dir, sizeof(dest_dir),
                                           clean_name, sizeof(clean_name), err, sizeof(err));
        if (vcode != 200) {
            free(ms.buf); free(resp_j);
            stats_record_request(ctx, client_ip, "POST", req->path, vcode, ua);
            send_json_error(s, vcode, err, cfg, false);
            return false;
        }
        char final_path[MAX_PATH_U8], final_name[512];
        if (!pick_upload_destination(dest_dir, clean_name, cfg->upload_conflict_policy,
                                     final_path, sizeof(final_path), final_name, sizeof(final_name),
                                     err, sizeof(err))) {
            free(ms.buf); free(resp_j);
            stats_record_request(ctx, client_ip, "POST", req->path, 409, ua);
            send_json_error(s, 409, err, cfg, false);
            return false;
        }
        char write_path[MAX_PATH_U8 + 64];
        if (cfg->upload_atomic_part_file) {
            snprintf(write_path, sizeof(write_path), "%s.lanshare.%lu.part", final_path, (unsigned long)GetCurrentThreadId());
        } else {
            str_copy(write_path, sizeof(write_path), final_path);
        }

        wchar_t *wwp = utf8_to_wide(write_path);
        HANDLE hf = wwp ? CreateFileW(wwp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
        free(wwp);
        if (hf == INVALID_HANDLE_VALUE) {
            free(ms.buf); free(resp_j);
            send_json_error(s, 500, "创建磁盘文件失败", cfg, false);
            return false;
        }

        int tid = stats_start_transfer(ctx, true, client_ip, final_name, rel_dir[0] ? rel_dir : "/", -1);
        stats_log(ctx, "INFO", client_ip, "POST", 200, "开始上传(表单流) %s -> 直写磁盘", final_name);

        uint64_t written = 0;
        double t0 = monotonic_sec();
        bool part_done = false, too_large = false, io_err = false;
        while (!InterlockedCompareExchange(&ctx->stop_flag, 0, 0)) {
            const char *nx = mem_find(ms.buf, ms.len, next_delim, ndlen);
            if (nx) {
                size_t piece = (size_t)(nx - ms.buf);
                if (piece > 0) {
                    if (max_b > 0 && (int64_t)(written + piece) > max_b) { too_large = true; break; }
                    DWORD wd = 0;
                    if (!WriteFile(hf, ms.buf, (DWORD)piece, &wd, NULL) || wd != (DWORD)piece) { io_err = true; break; }
                    written += piece;
                    stats_add_transfer_bytes(ctx, tid, piece);
                }
                mp_drop(&ms, piece + 2 + dlen);
                part_done = true;
                break;
            }
            if (ms.len > ndlen) {
                size_t safe = ms.len - ndlen;
                if (max_b > 0 && (int64_t)(written + safe) > max_b) { too_large = true; break; }
                DWORD wd = 0;
                if (!WriteFile(hf, ms.buf, (DWORD)safe, &wd, NULL) || wd != (DWORD)safe) { io_err = true; break; }
                mp_drop(&ms, safe);
                written += safe;
                stats_add_transfer_bytes(ctx, tid, safe);

                Config cur;
                server_get_cfg_copy(ctx, &cur);
                if (cur.total_upload_limit_kbps > 0) {
                    rate_limiter_consume(&ctx->stats.up_limiter, safe, cur.total_upload_limit_kbps, &ctx->stop_flag);
                }
                if (cur.upload_speed_limit_kbps > 0) {
                    double target = (double)written / ((double)cur.upload_speed_limit_kbps * 1024.0);
                    double el = monotonic_sec() - t0;
                    if (target > el + 0.003) {
                        DWORD sl = (DWORD)((target - el) * 1000.0);
                        if (sl > 200) sl = 200;
                        Sleep(sl);
                    }
                }
            }
            if (!mp_fill(&ms, ms.len + 1)) break;
        }
        CloseHandle(hf);

        bool ok_part = part_done && !too_large && !io_err;
        if (ok_part && strcmp(write_path, final_path) != 0) {
            wchar_t *wsrc = utf8_to_wide(write_path);
            wchar_t *wdst = utf8_to_wide(final_path);
            if (!wsrc || !wdst || !MoveFileExW(wsrc, wdst, MOVEFILE_REPLACE_EXISTING)) ok_part = false;
            free(wsrc); free(wdst);
        }
        if (!ok_part && cfg->upload_delete_incomplete) {
            wchar_t *wdel = utf8_to_wide(write_path);
            if (wdel) { DeleteFileW(wdel); free(wdel); }
        }
        stats_finish_transfer(ctx, tid, ok_part ? "DONE" : "ABORTED", NULL, NULL);
        if (too_large) {
            free(ms.buf); free(resp_j);
            send_json_error(s, 413, "文件大小超过限制", cfg, false);
            return false;
        }
        if (!ok_part) {
            free(ms.buf); free(resp_j);
            send_json_error(s, 500, "表单流上传中断", cfg, false);
            return false;
        }
        double el = monotonic_sec() - t0;
        if (el < 0.001) el = 0.001;
        char bs[32], ss[32];
        format_bytes((double)written, bs, sizeof(bs));
        format_speed((double)written / el, ss, sizeof(ss));
        stats_log(ctx, "INFO", client_ip, "POST", 200, "上传完成(表单流) %s (%s, 均速 %s)", final_name, bs, ss);

        if (saved_cnt > 0) buf_append(&resp_j, &rj_len, &rj_cap, ",", 1);
        buf_append_str(&resp_j, &rj_len, &rj_cap, "{\"saved_name\":");
        json_escape_append(&resp_j, &rj_len, &rj_cap, final_name);
        buf_append_fmt(&resp_j, &rj_len, &rj_cap, ",\"size\":%llu}", (unsigned long long)written);
        saved_cnt++;
    }

    free(ms.buf);
    buf_append_str(&resp_j, &rj_len, &rj_cap, "]}");
    stats_record_request(ctx, client_ip, "POST", req->path, 200, ua);
    send_simple(s, 200, resp_j ? resp_j : "{\"ok\":true}", "application/json; charset=utf-8", NULL, cfg, false);
    free(resp_j);
    return false;
}

/* ============================================================================
 *  Optional Write APIs: Mkdir / Delete / Rename
 * ============================================================================ */

static void handle_mkdir(ServerCtx *ctx, SOCKET s, const char *client_ip, const HttpReq *req,
                         const Config *cfg, const char *ua, bool keep_alive) {
    if (!cfg->enable_mkdir) {
        stats_record_request(ctx, client_ip, "POST", "/__api/mkdir", 403, ua);
        send_json_error(s, 403, "新建文件夹功能未启用", cfg, keep_alive);
        return;
    }
    char rel[MAX_PATH_U8], raw_name[512], name[512], dest_dir[MAX_PATH_U8];
    query_get_param(req->query, "dir", rel, sizeof(rel));
    query_get_param(req->query, "name", raw_name, sizeof(raw_name));
    if (!sanitize_filename_u8(raw_name, true, name, sizeof(name)) ||
        !resolve_safe_path(cfg->resolved_root, rel, cfg, dest_dir, sizeof(dest_dir))) {
        stats_record_request(ctx, client_ip, "POST", "/__api/mkdir", 400, ua);
        send_json_error(s, 400, "参数无效", cfg, keep_alive);
        return;
    }
    char target[MAX_PATH_U8 + 520];
    snprintf(target, sizeof(target), "%s\\%s", dest_dir, name);
    wchar_t *wt = utf8_to_wide(target);
    BOOL ok = wt ? CreateDirectoryW(wt, NULL) : FALSE;
    free(wt);
    if (ok) {
        stats_record_request(ctx, client_ip, "POST", "/__api/mkdir", 200, ua);
        stats_log(ctx, "INFO", client_ip, "POST", 200, "新建文件夹: %s", name);
        send_simple(s, 200, "{\"ok\":true}", "application/json; charset=utf-8", NULL, cfg, keep_alive);
    } else {
        stats_record_request(ctx, client_ip, "POST", "/__api/mkdir", 409, ua);
        send_json_error(s, 409, "目录已存在或创建失败", cfg, keep_alive);
    }
}

static void handle_delete(ServerCtx *ctx, SOCKET s, const char *client_ip, const HttpReq *req,
                          const Config *cfg, const char *ua, bool keep_alive) {
    if (!cfg->enable_delete) {
        stats_record_request(ctx, client_ip, "POST", "/__api/delete", 403, ua);
        send_json_error(s, 403, "删除功能未启用", cfg, keep_alive);
        return;
    }
    char rel[MAX_PATH_U8], raw_name[512], name[512], combined_rel[MAX_PATH_U8], target[MAX_PATH_U8];
    query_get_param(req->query, "dir", rel, sizeof(rel));
    query_get_param(req->query, "name", raw_name, sizeof(raw_name));
    if (!sanitize_filename_u8(raw_name, false, name, sizeof(name))) {
        send_json_error(s, 400, "无效文件名", cfg, keep_alive);
        return;
    }
    if (rel[0]) snprintf(combined_rel, sizeof(combined_rel), "%s/%s", rel, name);
    else str_copy(combined_rel, sizeof(combined_rel), name);

    if (!resolve_safe_path(cfg->resolved_root, combined_rel, cfg, target, sizeof(target)) ||
        !file_exists_u8(target) || should_hide_entry(name, target, cfg, ctx->self_exec_path)) {
        stats_record_request(ctx, client_ip, "POST", "/__api/delete", 403, ua);
        send_json_error(s, 403, "目标不存在或受保护", cfg, keep_alive);
        return;
    }
    wchar_t *wt = utf8_to_wide(target);
    BOOL ok = FALSE;
    if (wt) {
        ok = is_dir_u8(target) ? RemoveDirectoryW(wt) : DeleteFileW(wt);
        free(wt);
    }
    if (ok) {
        stats_record_request(ctx, client_ip, "POST", "/__api/delete", 200, ua);
        stats_log(ctx, "WARN", client_ip, "POST", 200, "已删除: %s", combined_rel);
        send_simple(s, 200, "{\"ok\":true}", "application/json; charset=utf-8", NULL, cfg, keep_alive);
    } else {
        stats_record_request(ctx, client_ip, "POST", "/__api/delete", 409, ua);
        send_json_error(s, 409, "删除失败（目录可能非空或文件被占用）", cfg, keep_alive);
    }
}

static void handle_rename(ServerCtx *ctx, SOCKET s, const char *client_ip, const HttpReq *req,
                          const Config *cfg, const char *ua, bool keep_alive) {
    if (!cfg->enable_rename) {
        stats_record_request(ctx, client_ip, "POST", "/__api/rename", 403, ua);
        send_json_error(s, 403, "重命名功能未启用", cfg, keep_alive);
        return;
    }
    char rel[MAX_PATH_U8], raw_old[512], raw_new[512], old_n[512], new_n[512], dest_dir[MAX_PATH_U8];
    query_get_param(req->query, "dir", rel, sizeof(rel));
    query_get_param(req->query, "old", raw_old, sizeof(raw_old));
    query_get_param(req->query, "new", raw_new, sizeof(raw_new));
    if (!sanitize_filename_u8(raw_old, false, old_n, sizeof(old_n)) ||
        !sanitize_filename_u8(raw_new, cfg->sanitize_filename, new_n, sizeof(new_n)) ||
        !resolve_safe_path(cfg->resolved_root, rel, cfg, dest_dir, sizeof(dest_dir))) {
        send_json_error(s, 400, "无效文件名", cfg, keep_alive);
        return;
    }
    char src[MAX_PATH_U8 + 520], dst[MAX_PATH_U8 + 520];
    snprintf(src, sizeof(src), "%s\\%s", dest_dir, old_n);
    snprintf(dst, sizeof(dst), "%s\\%s", dest_dir, new_n);
    if (!file_exists_u8(src) || should_hide_entry(old_n, src, cfg, ctx->self_exec_path)) {
        send_json_error(s, 403, "源文件不存在或受保护", cfg, keep_alive);
        return;
    }
    if (file_exists_u8(dst)) {
        send_json_error(s, 409, "目标名称已存在", cfg, keep_alive);
        return;
    }
    wchar_t *ws = utf8_to_wide(src), *wd = utf8_to_wide(dst);
    BOOL ok = (ws && wd) ? MoveFileW(ws, wd) : FALSE;
    free(ws); free(wd);
    if (ok) {
        stats_record_request(ctx, client_ip, "POST", "/__api/rename", 200, ua);
        stats_log(ctx, "INFO", client_ip, "POST", 200, "重命名: %s -> %s", old_n, new_n);
        send_simple(s, 200, "{\"ok\":true}", "application/json; charset=utf-8", NULL, cfg, keep_alive);
    } else {
        send_json_error(s, 500, "重命名失败", cfg, keep_alive);
    }
}

/* ============================================================================
 *  Request Dispatcher & Per-Connection Worker Thread
 * ============================================================================ */

static bool dispatch_request(ServerCtx *ctx, SOCKET s, BufReader *br, const char *client_ip,
                             const HttpReq *req, bool keep_alive) {
    Config cfg;
    server_get_cfg_copy(ctx, &cfg);
    const char *ua = req_hdr(req, "user-agent");
    if (!ua) ua = "";

    if (strcmp(req->method, "OPTIONS") == 0) {
        stats_record_request(ctx, client_ip, req->method, req->path, 204, ua);
        send_response_headers(s, 204, "Content-Length: 0\r\n", &cfg, keep_alive);
        return keep_alive;
    }

    bool is_write = (strcmp(req->method, "POST") == 0 || strcmp(req->method, "PUT") == 0 || strcmp(req->method, "DELETE") == 0);
    if (!check_basic_auth(req_hdr(req, "authorization"), &cfg, is_write)) {
        stats_record_request(ctx, client_ip, req->method, req->path, 401, ua);
        stats_log(ctx, "WARN", client_ip, req->method, 401, "身份认证失败: %s", req->path);
        send_simple(s, 401, "Authentication Required", "text/plain; charset=utf-8",
                    "WWW-Authenticate: Basic realm=\"LAN File Share\", charset=\"UTF-8\"\r\n", &cfg, false);
        return false;
    }

    if (strcmp(req->path, "/__api/health") == 0) {
        stats_record_request(ctx, client_ip, req->method, req->path, 200, ua);
        char body[160];
        snprintf(body, sizeof(body), "{\"ok\":true,\"engine\":\"%s\",\"version\":\"%s\"}", ENGINE_NAME, APP_VERSION);
        send_simple(s, 200, body, "application/json; charset=utf-8", NULL, &cfg, keep_alive);
        return keep_alive;
    }

    if (strcmp(req->method, "POST") == 0) {
        if (strcmp(req->path, "/__api/upload") == 0) {
            return handle_raw_upload(ctx, s, br, client_ip, req, &cfg, ua);
        }
        const char *ct = req_hdr(req, "content-type");
        if (strcmp(req->path, "/__api/upload-multipart") == 0 || (ct && strstr(ct, "multipart/form-data"))) {
            return handle_multipart_upload(ctx, s, br, client_ip, req, &cfg, ua);
        }
        if (strcmp(req->path, "/__api/mkdir") == 0) {
            handle_mkdir(ctx, s, client_ip, req, &cfg, ua, keep_alive);
            return keep_alive;
        }
        if (strcmp(req->path, "/__api/delete") == 0) {
            handle_delete(ctx, s, client_ip, req, &cfg, ua, keep_alive);
            return keep_alive;
        }
        if (strcmp(req->path, "/__api/rename") == 0) {
            handle_rename(ctx, s, client_ip, req, &cfg, ua, keep_alive);
            return keep_alive;
        }
    }

    if (strcmp(req->method, "GET") == 0 || strcmp(req->method, "HEAD") == 0) {
        const char *rel_raw = req->path;
        while (*rel_raw == '/') rel_raw++;
        char full_path[MAX_PATH_U8];
        if (!resolve_safe_path(cfg.resolved_root, rel_raw, &cfg, full_path, sizeof(full_path))) {
            stats_record_request(ctx, client_ip, req->method, req->path, 403, ua);
            stats_log(ctx, "WARN", client_ip, req->method, 403, "拒绝非法路径访问: %s", req->path);
            send_simple(s, 403, "Forbidden Path", "text/plain; charset=utf-8", NULL, &cfg, keep_alive);
            return keep_alive;
        }
        if (!file_exists_u8(full_path)) {
            stats_record_request(ctx, client_ip, req->method, req->path, 404, ua);
            stats_log(ctx, "INFO", client_ip, req->method, 404, "未找到资源: %s", req->path);
            send_simple(s, 404, "404 Not Found", "text/plain; charset=utf-8", NULL, &cfg, keep_alive);
            return keep_alive;
        }
        if (str_icmp(full_path, cfg.resolved_root) != 0) {
            const char *base = strrchr(full_path, '\\');
            base = base ? (base + 1) : full_path;
            if (should_hide_entry(base, full_path, &cfg, ctx->self_exec_path)) {
                stats_record_request(ctx, client_ip, req->method, req->path, 403, ua);
                stats_log(ctx, "WARN", client_ip, req->method, 403, "阻止访问受隐藏保护的文件: %s", req->path);
                send_simple(s, 403, "Access Denied", "text/plain; charset=utf-8", NULL, &cfg, keep_alive);
                return keep_alive;
            }
        }
        if (is_dir_u8(full_path)) {
            if (str_icmp(full_path, cfg.resolved_root) != 0 && !cfg.allow_subdirectories) {
                stats_record_request(ctx, client_ip, req->method, req->path, 403, ua);
                send_simple(s, 403, "Subdirectories Disabled", "text/plain; charset=utf-8", NULL, &cfg, keep_alive);
                return keep_alive;
            }
            size_t plen = strlen(req->path);
            if (plen == 0 || req->path[plen - 1] != '/') {
                char enc[2400], loc[2500];
                char with_slash[2100];
                snprintf(with_slash, sizeof(with_slash), "%s/", req->path);
                url_encode(with_slash, enc, sizeof(enc), true);
                snprintf(loc, sizeof(loc), "Location: %s\r\nContent-Length: 0\r\n", enc);
                stats_record_request(ctx, client_ip, req->method, req->path, 301, ua);
                send_response_headers(s, 301, loc, &cfg, keep_alive);
                return keep_alive;
            }
            char rel_dir[MAX_PATH_U8];
            str_copy(rel_dir, sizeof(rel_dir), rel_raw);
            size_t rl = strlen(rel_dir);
            while (rl > 0 && rel_dir[rl - 1] == '/') rel_dir[--rl] = '\0';
            return serve_directory(ctx, s, client_ip, req, full_path, rel_dir, &cfg, ua, keep_alive);
        }
        if (!cfg.enable_download) {
            stats_record_request(ctx, client_ip, req->method, req->path, 403, ua);
            stats_log(ctx, "WARN", client_ip, req->method, 403, "下载功能已禁用: %s", req->path);
            send_simple(s, 403, "Download Disabled", "text/plain; charset=utf-8", NULL, &cfg, keep_alive);
            return keep_alive;
        }
        return serve_file(ctx, s, client_ip, req, full_path, &cfg, ua, keep_alive);
    }

    stats_record_request(ctx, client_ip, req->method, req->path, 405, ua);
    send_simple(s, 405, "Method Not Allowed", "text/plain; charset=utf-8", NULL, &cfg, keep_alive);
    return keep_alive;
}

typedef struct {
    ServerCtx *ctx;
    SOCKET     sock;
    char       client_ip[64];
} ConnArg;

static unsigned __stdcall conn_worker(void *param) {
    ConnArg *arg = (ConnArg *)param;
    ServerCtx *ctx = arg->ctx;
    SOCKET s = arg->sock;
    char client_ip[64];
    str_copy(client_ip, sizeof(client_ip), arg->client_ip);
    free(arg);

    BufReader br;
    br_init(&br, s);
    bool first = true;

    while (!InterlockedCompareExchange(&ctx->stop_flag, 0, 0)) {
        Config cfg;
        server_get_cfg_copy(ctx, &cfg);
        DWORD r_tmo = (DWORD)((first ? cfg.socket_timeout_sec : cfg.keep_alive_timeout_sec) * 1000);
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&r_tmo, sizeof(r_tmo));
        first = false;

        char *hdr_raw = NULL;
        size_t hdr_len = 0;
        int rr = br_read_headers(&br, &hdr_raw, &hdr_len);
        if (rr == -2) {
            send_simple(s, 431, "Header Too Large", "text/plain; charset=utf-8", NULL, &cfg, false);
            graceful_drain_close(s);
            break;
        }
        if (rr <= 0 || !hdr_raw) {
            free(hdr_raw);
            break;
        }

        DWORD rw_tmo = (DWORD)(cfg.socket_timeout_sec * 1000);
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rw_tmo, sizeof(rw_tmo));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&rw_tmo, sizeof(rw_tmo));

        HttpReq req;
        bool parsed = parse_http_request(hdr_raw, &req);
        free(hdr_raw);
        if (!parsed) {
            send_simple(s, 400, "Bad Request", "text/plain; charset=utf-8", NULL, &cfg, false);
            graceful_drain_close(s);
            break;
        }

        const char *conn_h = req_hdr(&req, "connection");
        bool want_ka = cfg.keep_alive && (
            (strcmp(req.http_ver, "HTTP/1.1") == 0 && (!conn_h || !strstr(conn_h, "close"))) ||
            (strcmp(req.http_ver, "HTTP/1.0") == 0 && (conn_h && strstr(conn_h, "keep-alive")))
        );

        bool keep_going = dispatch_request(ctx, s, &br, client_ip, &req, want_ka);
        if (!keep_going || !want_ka) {
            if (!keep_going) graceful_drain_close(s);
            break;
        }
    }

    br_free(&br);
    closesocket(s);
    stats_release_conn(ctx, client_ip);
    return 0;
}

/* ============================================================================
 *  Dual-Stack IPv4 + IPv6 Listener Threads
 * ============================================================================ */

typedef struct {
    ServerCtx *ctx;
    SOCKET     listener;
    bool       is_v6;
} AcceptArg;

static unsigned __stdcall accept_loop(void *param) {
    AcceptArg *arg = (AcceptArg *)param;
    ServerCtx *ctx = arg->ctx;
    SOCKET listener = arg->listener;
    free(arg);

    while (!InterlockedCompareExchange(&ctx->stop_flag, 0, 0)) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listener, &rfds);
        struct timeval tv = {0, 400000}; /* 400ms */
        int sel = select(0, &rfds, NULL, NULL, &tv);
        if (sel <= 0) continue;

        SOCKADDR_STORAGE ss;
        int slen = sizeof(ss);
        SOCKET client = accept(listener, (SOCKADDR *)&ss, &slen);
        if (client == INVALID_SOCKET) {
            if (InterlockedCompareExchange(&ctx->stop_flag, 0, 0)) break;
            continue;
        }

        char raw_ip[64] = "unknown", client_ip[64] = "unknown";
        if (ss.ss_family == AF_INET) {
            inet_ntop(AF_INET, &((SOCKADDR_IN *)&ss)->sin_addr, raw_ip, sizeof(raw_ip));
        } else if (ss.ss_family == AF_INET6) {
            inet_ntop(AF_INET6, &((SOCKADDR_IN6 *)&ss)->sin6_addr, raw_ip, sizeof(raw_ip));
        }
        normalize_ip(raw_ip, client_ip, sizeof(client_ip));

        Config cfg;
        server_get_cfg_copy(ctx, &cfg);

        if (cfg.tcp_nodelay) {
            int one = 1;
            setsockopt(client, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
        }
        if (cfg.socket_send_buf_kb > 0) {
            int sb = cfg.socket_send_buf_kb * 1024;
            setsockopt(client, SOL_SOCKET, SO_SNDBUF, (const char *)&sb, sizeof(sb));
        }
        if (cfg.socket_recv_buf_kb > 0) {
            int rb = cfg.socket_recv_buf_kb * 1024;
            setsockopt(client, SOL_SOCKET, SO_RCVBUF, (const char *)&rb, sizeof(rb));
        }

        if (!check_ip_allowed(client_ip, &cfg)) {
            stats_record_request(ctx, client_ip, "-", "-", 403, "");
            stats_log(ctx, "WARN", client_ip, "-", 403, "IP 访问被拒绝 (%s)", cfg.ip_filter_mode);
            send_simple(client, 403, "IP Access Denied", "text/plain; charset=utf-8", NULL, &cfg, false);
            closesocket(client);
            continue;
        }

        char reason[128] = "";
        if (!stats_try_acquire_conn(ctx, client_ip, reason, sizeof(reason))) {
            stats_log(ctx, "WARN", client_ip, "-", 503, "%s", reason);
            send_simple(client, 503, reason, "text/plain; charset=utf-8", NULL, &cfg, false);
            closesocket(client);
            continue;
        }

        ConnArg *ca = (ConnArg *)malloc(sizeof(ConnArg));
        if (!ca) {
            closesocket(client);
            stats_release_conn(ctx, client_ip);
            continue;
        }
        ca->ctx = ctx;
        ca->sock = client;
        str_copy(ca->client_ip, sizeof(ca->client_ip), client_ip);
        uintptr_t th = _beginthreadex(NULL, 0, conn_worker, ca, 0, NULL);
        if (th == 0) {
            free(ca);
            closesocket(client);
            stats_release_conn(ctx, client_ip);
        } else {
            CloseHandle((HANDLE)th);
        }
    }
    return 0;
}

bool server_start(ServerCtx *ctx) {
    Config cfg;
    server_get_cfg_copy(ctx, &cfg);
    if (!is_dir_u8(cfg.resolved_root)) {
        stats_log(ctx, "ERROR", "-", "-", 0, "共享根目录不存在: %s", cfg.resolved_root);
        return false;
    }

    char v4_ips[MAX_LOCAL_URLS][64], v6_ips[MAX_LOCAL_URLS][64];
    int v4_n = 0, v6_n = 0;
    detect_local_ips(v4_ips, &v4_n, MAX_LOCAL_URLS, v6_ips, &v6_n, MAX_LOCAL_URLS);

    bool bound_any = false;
    ctx->sock_v4 = INVALID_SOCKET;
    ctx->sock_v6 = INVALID_SOCKET;

    /* Bind IPv4 */
    if (cfg.enable_ipv4) {
        int p4 = config_effective_ipv4_port(&cfg);
        SOCKET s4 = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s4 != INVALID_SOCKET) {
            if (cfg.reuse_addr) {
                int one = 1;
                setsockopt(s4, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
            }
            SOCKADDR_IN sin;
            memset(&sin, 0, sizeof(sin));
            sin.sin_family = AF_INET;
            sin.sin_port = htons((uint16_t)p4);
            if (strcmp(cfg.bind_ipv4, "0.0.0.0") == 0 || cfg.bind_ipv4[0] == '\0') {
                sin.sin_addr.s_addr = INADDR_ANY;
            } else {
                inet_pton(AF_INET, cfg.bind_ipv4, &sin.sin_addr);
            }
            if (bind(s4, (SOCKADDR *)&sin, sizeof(sin)) == 0 && listen(s4, cfg.listen_backlog) == 0) {
                ctx->sock_v4 = s4;
                EnterCriticalSection(&ctx->stats.cs);
                snprintf(ctx->stats.ipv4_status, sizeof(ctx->stats.ipv4_status), "LISTENING %s:%d", cfg.bind_ipv4, p4);
                ctx->stats.ipv4_url_count = 0;
                if (strcmp(cfg.bind_ipv4, "0.0.0.0") == 0 || cfg.bind_ipv4[0] == '\0') {
                    for (int i = 0; i < v4_n && i < MAX_LOCAL_URLS; i++) {
                        snprintf(ctx->stats.ipv4_urls[ctx->stats.ipv4_url_count++], 128, "http://%s:%d/", v4_ips[i], p4);
                    }
                } else {
                    snprintf(ctx->stats.ipv4_urls[ctx->stats.ipv4_url_count++], 128, "http://%s:%d/", cfg.bind_ipv4, p4);
                }
                LeaveCriticalSection(&ctx->stats.cs);

                AcceptArg *a4 = (AcceptArg *)malloc(sizeof(AcceptArg));
                a4->ctx = ctx; a4->listener = s4; a4->is_v6 = false;
                ctx->th_v4 = (HANDLE)_beginthreadex(NULL, 0, accept_loop, a4, 0, NULL);
                bound_any = true;
                stats_log(ctx, "INFO", "-", "-", 0, "IPv4 监听成功: %s:%d", cfg.bind_ipv4, p4);
            } else {
                int e = WSAGetLastError();
                closesocket(s4);
                EnterCriticalSection(&ctx->stats.cs);
                snprintf(ctx->stats.ipv4_status, sizeof(ctx->stats.ipv4_status), "ERROR (WSA %d)", e);
                LeaveCriticalSection(&ctx->stats.cs);
                stats_log(ctx, "ERROR", "-", "-", 0, "IPv4 绑定失败 (%s:%d, WSA %d)", cfg.bind_ipv4, p4, e);
            }
        }
    }

    /* Bind IPv6 (IPV6_V6ONLY = 1 so IPv4 & IPv6 bind simultaneously on the same port) */
    if (cfg.enable_ipv6) {
        int p6 = config_effective_ipv6_port(&cfg);
        SOCKET s6 = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
        if (s6 != INVALID_SOCKET) {
            if (cfg.reuse_addr) {
                int one = 1;
                setsockopt(s6, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
            }
            int v6only = 1;
            setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&v6only, sizeof(v6only));

            SOCKADDR_IN6 sin6;
            memset(&sin6, 0, sizeof(sin6));
            sin6.sin6_family = AF_INET6;
            sin6.sin6_port = htons((uint16_t)p6);
            if (strcmp(cfg.bind_ipv6, "::") == 0 || cfg.bind_ipv6[0] == '\0') {
                sin6.sin6_addr = in6addr_any;
            } else {
                inet_pton(AF_INET6, cfg.bind_ipv6, &sin6.sin6_addr);
            }
            if (bind(s6, (SOCKADDR *)&sin6, sizeof(sin6)) == 0 && listen(s6, cfg.listen_backlog) == 0) {
                ctx->sock_v6 = s6;
                EnterCriticalSection(&ctx->stats.cs);
                snprintf(ctx->stats.ipv6_status, sizeof(ctx->stats.ipv6_status), "LISTENING [%s]:%d", cfg.bind_ipv6, p6);
                ctx->stats.ipv6_url_count = 0;
                if (strcmp(cfg.bind_ipv6, "::") == 0 || cfg.bind_ipv6[0] == '\0') {
                    for (int i = 0; i < v6_n && i < MAX_LOCAL_URLS; i++) {
                        snprintf(ctx->stats.ipv6_urls[ctx->stats.ipv6_url_count++], 128, "http://[%s]:%d/", v6_ips[i], p6);
                    }
                } else {
                    snprintf(ctx->stats.ipv6_urls[ctx->stats.ipv6_url_count++], 128, "http://[%s]:%d/", cfg.bind_ipv6, p6);
                }
                LeaveCriticalSection(&ctx->stats.cs);

                AcceptArg *a6 = (AcceptArg *)malloc(sizeof(AcceptArg));
                a6->ctx = ctx; a6->listener = s6; a6->is_v6 = true;
                ctx->th_v6 = (HANDLE)_beginthreadex(NULL, 0, accept_loop, a6, 0, NULL);
                bound_any = true;
                stats_log(ctx, "INFO", "-", "-", 0, "IPv6 监听成功: [%s]:%d", cfg.bind_ipv6, p6);
            } else {
                int e = WSAGetLastError();
                closesocket(s6);
                EnterCriticalSection(&ctx->stats.cs);
                snprintf(ctx->stats.ipv6_status, sizeof(ctx->stats.ipv6_status), "ERROR (WSA %d)", e);
                LeaveCriticalSection(&ctx->stats.cs);
                stats_log(ctx, "WARN", "-", "-", 0, "IPv6 绑定失败 ([%s]:%d, WSA %d)", cfg.bind_ipv6, p6, e);
            }
        }
    }

    if (!bound_any) {
        stats_log(ctx, "ERROR", "-", "-", 0, "IPv4 与 IPv6 均未能成功监听，服务无法启动");
        return false;
    }

    if (cfg.config_loaded) {
        stats_log(ctx, "INFO", "-", "-", 0, "已加载配置文件: %s (%d 项)", CONFIG_FILENAME, cfg.config_loaded_keys);
    } else {
        stats_log(ctx, "INFO", "-", "-", 0, "未找到 %s，使用默认配置（未创建配置文件）", CONFIG_FILENAME);
    }

    if (cfg.open_browser_on_start) {
        char url[128];
        server_primary_url(ctx, url, sizeof(url));
        if (url[0]) {
            wchar_t *wu = utf8_to_wide(url);
            if (wu) { ShellExecuteW(NULL, L"open", wu, NULL, NULL, SW_SHOWNORMAL); free(wu); }
        }
    }
    return true;
}

void server_stop(ServerCtx *ctx) {
    InterlockedExchange(&ctx->stop_flag, 1);
    if (ctx->sock_v4 != INVALID_SOCKET) { closesocket(ctx->sock_v4); ctx->sock_v4 = INVALID_SOCKET; }
    if (ctx->sock_v6 != INVALID_SOCKET) { closesocket(ctx->sock_v6); ctx->sock_v6 = INVALID_SOCKET; }
    if (ctx->th_v4) { WaitForSingleObject(ctx->th_v4, 1500); CloseHandle(ctx->th_v4); ctx->th_v4 = NULL; }
    if (ctx->th_v6) { WaitForSingleObject(ctx->th_v6, 1500); CloseHandle(ctx->th_v6); ctx->th_v6 = NULL; }
}
