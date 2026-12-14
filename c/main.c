#include "lan_share.h"
#include <conio.h>
#include <io.h>

static ServerCtx *g_server = NULL;

static BOOL WINAPI ctrl_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        if (g_server) {
            InterlockedExchange(&g_server->stop_flag, 1);
        }
        return TRUE;
    }
    return FALSE;
}

static void print_usage(void) {
    printf("%s v%s (%s) - 双栈 IPv4/IPv6 局域网文件互传工具\n\n", APP_NAME, APP_VERSION, ENGINE_NAME);
    printf("用法:\n");
    printf("  lan_share_c.exe [选项]\n\n");
    printf("选项:\n");
    printf("  -c, --config <路径>           指定配置文件路径（默认读取当前目录 %s，不存在不创建）\n", CONFIG_FILENAME);
    printf("  -p, --port <端口>             临时覆盖监听端口\n");
    printf("  -d, --dir <目录>              临时覆盖共享目录\n");
    printf("      --no-tui                  关闭全屏实时终端仪表盘，使用普通滚动日志\n");
    printf("      --generate-config [路径]  手动生成一份带注释的默认配置文件并退出\n");
    printf("  -h, --help                    显示此帮助信息\n");
}

static void pause_if_needed(const Config *cfg) {
    if (cfg->pause_on_exit && _isatty(_fileno(stdin))) {
        printf("\n按任意键退出...");
        fflush(stdout);
        _getch();
    }
}

int wmain(int argc, wchar_t **argv) {
    SetConsoleOutputCP(65001);
    SetConsoleCP(65001);

    char cli_config[MAX_PATH_U8] = "";
    char cli_dir[MAX_PATH_U8] = "";
    int  cli_port = -1;
    bool cli_no_tui = false;
    bool do_gen_cfg = false;
    char gen_path[MAX_PATH_U8] = CONFIG_FILENAME;

    for (int i = 1; i < argc; i++) {
        char *arg = wide_to_utf8(argv[i]);
        if (!arg) continue;
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage();
            free(arg);
            return 0;
        } else if ((strcmp(arg, "-c") == 0 || strcmp(arg, "--config") == 0) && i + 1 < argc) {
            char *val = wide_to_utf8(argv[++i]);
            if (val) { str_copy(cli_config, sizeof(cli_config), val); free(val); }
        } else if ((strcmp(arg, "-p") == 0 || strcmp(arg, "--port") == 0) && i + 1 < argc) {
            char *val = wide_to_utf8(argv[++i]);
            if (val) { cli_port = atoi(val); free(val); }
        } else if ((strcmp(arg, "-d") == 0 || strcmp(arg, "--dir") == 0) && i + 1 < argc) {
            char *val = wide_to_utf8(argv[++i]);
            if (val) { str_copy(cli_dir, sizeof(cli_dir), val); free(val); }
        } else if (strcmp(arg, "--no-tui") == 0) {
            cli_no_tui = true;
        } else if (strcmp(arg, "--generate-config") == 0) {
            do_gen_cfg = true;
            if (i + 1 < argc && argv[i + 1][0] != L'-') {
                char *val = wide_to_utf8(argv[++i]);
                if (val) { str_copy(gen_path, sizeof(gen_path), val); free(val); }
            }
        }
        free(arg);
    }

    if (do_gen_cfg) {
        if (config_generate_file(gen_path)) {
            printf("已生成默认配置文件: %s\n", gen_path);
            return 0;
        }
        fprintf(stderr, "生成配置文件失败: %s\n", gen_path);
        return 1;
    }

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fprintf(stderr, "WSAStartup 初始化失败\n");
        return 1;
    }

    ServerCtx *ctx = (ServerCtx *)calloc(1, sizeof(ServerCtx));
    if (!ctx) { WSACleanup(); return 1; }
    InitializeCriticalSection(&ctx->cfg_cs);
    stats_init(&ctx->stats);
    str_copy(ctx->cli_config_path, sizeof(ctx->cli_config_path), cli_config);

    /* Record self executable absolute path so hide_self_executable works */
    wchar_t wself[4096];
    if (GetModuleFileNameW(NULL, wself, 4096) > 0) {
        char *self_u8 = wide_to_utf8(wself);
        if (self_u8) { str_copy(ctx->self_exec_path, sizeof(ctx->self_exec_path), self_u8); free(self_u8); }
    }

    char warn_buf[256] = "";
    config_load(&ctx->cfg, cli_config[0] ? cli_config : NULL, warn_buf, sizeof(warn_buf));
    if (cli_port >= 1 && cli_port <= 65535) ctx->cfg.port = cli_port;
    if (cli_dir[0]) {
        str_copy(ctx->cfg.root_dir, sizeof(ctx->cfg.root_dir), cli_dir);
        /* Re-resolve root_dir */
        wchar_t *wd = utf8_to_wide(cli_dir);
        wchar_t wfull[4096];
        if (wd && GetFullPathNameW(wd, 4096, wfull, NULL) > 0) {
            size_t n = wcslen(wfull);
            while (n > 3 && (wfull[n - 1] == L'\\' || wfull[n - 1] == L'/')) wfull[--n] = L'\0';
            char *u8 = wide_to_utf8(wfull);
            if (u8) { str_copy(ctx->cfg.resolved_root, sizeof(ctx->cfg.resolved_root), u8); free(u8); }
        }
        free(wd);
    }
    if (cli_no_tui) ctx->cfg.enable_dashboard = false;

    g_server = ctx;
    SetConsoleCtrlHandler(ctrl_handler, TRUE);

    if (!server_start(ctx)) {
        fprintf(stderr, "服务器启动失败，请检查端口占用或配置项。\n");
        pause_if_needed(&ctx->cfg);
        server_stop(ctx);
        stats_destroy(&ctx->stats);
        DeleteCriticalSection(&ctx->cfg_cs);
        free(ctx);
        WSACleanup();
        return 1;
    }

    if (warn_buf[0]) {
        stats_log(ctx, "WARN", "-", "-", 0, "配置警告: %s", warn_buf);
    }

    run_terminal_dashboard(ctx);

    server_stop(ctx);
    printf("服务器已安全停止。\n");
    stats_destroy(&ctx->stats);
    DeleteCriticalSection(&ctx->cfg_cs);
    free(ctx);
    WSACleanup();
    return 0;
}
