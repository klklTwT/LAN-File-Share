#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
LAN File Share Server (Python Edition)
======================================
Zero-dependency, dual-stack IPv4 + IPv6 LAN file sharing server with:
  - Direct current-directory browsing & modern responsive Web UI (top Upload button)
  - Direct-to-disk streaming uploads (raw stream + multipart fallback, constant low RAM)
  - HTTP Range resumable downloads, ETag/304 caching, per-conn & global rate limiting
  - Fixed non-conflicting config file (__LANSHARE_CONFIG__.ini); never auto-created if absent
  - Real-time flicker-free terminal dashboard showing config, IPv4/IPv6 URLs,
    live transfer speeds, progress bars, active visitors, device types, and event logs.
"""

from __future__ import annotations

import argparse
import base64
import collections
import ctypes
import dataclasses
import datetime
import email.utils
import fnmatch
import html
import json
import mimetypes
import os
import posixpath
import re
import shutil
import signal
import socket
import stat
import sys
import threading
import time
import unicodedata
import urllib.parse
import webbrowser
from typing import Any, Deque, Dict, List, Optional, Tuple

try:
    import msvcrt
except ImportError:
    msvcrt = None  # type: ignore

APP_NAME = "LAN File Share"
APP_VERSION = "1.0.0"
ENGINE_NAME = "Python 3"
CONFIG_FILENAME = "__LANSHARE_CONFIG__.ini"

WINDOWS_RESERVED_NAMES = {
    "CON", "PRN", "AUX", "NUL",
    *(f"COM{i}" for i in range(1, 10)),
    *(f"LPT{i}" for i in range(1, 10)),
}

LOG_LEVEL_MAP = {"debug": 10, "info": 20, "warn": 30, "warning": 30, "error": 40}

PREVIEWABLE_EXTS = {
    ".png", ".jpg", ".jpeg", ".gif", ".webp", ".svg", ".bmp", ".ico", ".avif",
    ".mp4", ".webm", ".ogg", ".mov", ".m4v",
    ".mp3", ".wav", ".flac", ".aac", ".m4a",
    ".pdf", ".txt", ".md", ".log", ".json", ".xml", ".csv", ".ini", ".conf",
    ".yaml", ".yml", ".py", ".c", ".h", ".cpp", ".js", ".ts", ".css", ".html",
    ".sh", ".bat", ".ps1", ".sql", ".java", ".go", ".rs",
}

EXTRA_MIME_TYPES = {
    ".webp": "image/webp",
    ".avif": "image/avif",
    ".mkv": "video/x-matroska",
    ".flac": "audio/flac",
    ".m4a": "audio/mp4",
    ".wasm": "application/wasm",
    ".json": "application/json; charset=utf-8",
    ".md": "text/plain; charset=utf-8",
    ".log": "text/plain; charset=utf-8",
    ".ini": "text/plain; charset=utf-8",
    ".conf": "text/plain; charset=utf-8",
    ".yaml": "text/plain; charset=utf-8",
    ".yml": "text/plain; charset=utf-8",
    ".ts": "text/plain; charset=utf-8",
    ".py": "text/plain; charset=utf-8",
    ".c": "text/plain; charset=utf-8",
    ".h": "text/plain; charset=utf-8",
    ".cpp": "text/plain; charset=utf-8",
    ".ps1": "text/plain; charset=utf-8",
}

# ==============================================================================
#  Configuration Schema (92 granular settings & toggles - 100% shared with C)
# ==============================================================================

@dataclasses.dataclass
class Config:
    # [network]
    enable_ipv4: bool = True
    enable_ipv6: bool = True
    bind_ipv4: str = "0.0.0.0"
    bind_ipv6: str = "::"
    port: int = 8080
    ipv4_port: int = 0
    ipv6_port: int = 0
    listen_backlog: int = 128
    max_connections: int = 64
    max_connections_per_ip: int = 16
    socket_timeout_sec: int = 30
    keep_alive: bool = True
    keep_alive_timeout_sec: int = 15
    tcp_nodelay: bool = True
    reuse_addr: bool = True
    socket_send_buf_kb: int = 256
    socket_recv_buf_kb: int = 256

    # [directory]
    root_dir: str = "."
    allow_subdirectories: bool = True
    show_hidden_files: bool = False
    hide_config_file: bool = True
    hide_self_executable: bool = True
    follow_symlinks: bool = False
    folders_first: bool = True
    default_sort_by: str = "name"
    default_sort_order: str = "asc"
    exclude_patterns: str = ""
    calculate_folder_count: bool = False

    # [features]
    enable_download: bool = True
    enable_upload: bool = True
    enable_multi_upload: bool = True
    enable_drag_upload: bool = True
    enable_range_requests: bool = True
    force_download: bool = False
    enable_mkdir: bool = False
    enable_delete: bool = False
    enable_rename: bool = False
    enable_search: bool = True
    enable_preview_links: bool = True

    # [upload]
    upload_dir: str = ""
    upload_conflict_policy: str = "rename"
    upload_atomic_part_file: bool = False
    upload_delete_incomplete: bool = True
    max_upload_size_mb: int = 0
    min_free_disk_mb: int = 50
    allowed_extensions: str = ""
    blocked_extensions: str = ""
    sanitize_filename: bool = True
    io_buffer_size_kb: int = 256
    disk_flush_interval_kb: int = 0

    # [transfer]
    download_speed_limit_kbps: int = 0
    upload_speed_limit_kbps: int = 0
    total_download_limit_kbps: int = 0
    total_upload_limit_kbps: int = 0
    enable_etag: bool = True
    cache_control_max_age: int = 0

    # [security]
    enable_auth: bool = False
    auth_username: str = "admin"
    auth_password: str = ""
    auth_protect_upload_only: bool = False
    ip_filter_mode: str = "off"
    ip_whitelist: str = "127.0.0.1,::1"
    ip_blacklist: str = ""
    enable_cors: bool = False
    cors_allow_origin: str = "*"
    send_security_headers: bool = True

    # [web]
    web_title: str = "局域网文件互传"
    web_theme: str = "auto"
    show_server_info: bool = True
    show_file_size: bool = True
    show_file_mtime: bool = True
    show_file_ext_badge: bool = True
    date_time_format: str = "%Y-%m-%d %H:%M:%S"
    page_footer: str = ""

    # [console]
    enable_dashboard: bool = True
    enable_color: bool = True
    refresh_interval_ms: int = 500
    show_config_panel: bool = True
    show_network_panel: bool = True
    show_transfers_panel: bool = True
    show_clients_panel: bool = True
    show_logs_panel: bool = True
    max_visible_transfers: int = 8
    max_visible_clients: int = 8
    max_visible_logs: int = 12
    log_level: str = "info"
    log_user_agent: bool = True
    log_to_file: bool = False
    log_file_path: str = "__LANSHARE_ACCESS__.log"
    open_browser_on_start: bool = False
    pause_on_exit: bool = True
    console_title: str = "LAN File Share Server"

    # Runtime metadata (not serialized)
    config_loaded: bool = dataclasses.field(default=False, repr=False)
    config_source_path: str = dataclasses.field(default="", repr=False)
    config_loaded_keys: int = dataclasses.field(default=0, repr=False)
    config_warnings: List[str] = dataclasses.field(default_factory=list, repr=False)

    def effective_ipv4_port(self) -> int:
        return self.ipv4_port if self.ipv4_port > 0 else self.port

    def effective_ipv6_port(self) -> int:
        return self.ipv6_port if self.ipv6_port > 0 else self.port

    def io_chunk_bytes(self) -> int:
        return max(4, min(4096, self.io_buffer_size_kb)) * 1024

    def log_level_num(self) -> int:
        return LOG_LEVEL_MAP.get(self.log_level.lower(), 20)

    def parse_csv(self, text: str) -> List[str]:
        return [x.strip() for x in text.split(",") if x.strip()]

    def resolved_root_dir(self) -> str:
        return os.path.abspath(self.root_dir or ".")


CONFIG_SECTIONS: List[Tuple[str, List[str]]] = [
    ("network", [
        "enable_ipv4", "enable_ipv6", "bind_ipv4", "bind_ipv6", "port",
        "ipv4_port", "ipv6_port", "listen_backlog", "max_connections",
        "max_connections_per_ip", "socket_timeout_sec", "keep_alive",
        "keep_alive_timeout_sec", "tcp_nodelay", "reuse_addr",
        "socket_send_buf_kb", "socket_recv_buf_kb",
    ]),
    ("directory", [
        "root_dir", "allow_subdirectories", "show_hidden_files",
        "hide_config_file", "hide_self_executable", "follow_symlinks",
        "folders_first", "default_sort_by", "default_sort_order",
        "exclude_patterns", "calculate_folder_count",
    ]),
    ("features", [
        "enable_download", "enable_upload", "enable_multi_upload",
        "enable_drag_upload", "enable_range_requests", "force_download",
        "enable_mkdir", "enable_delete", "enable_rename", "enable_search",
        "enable_preview_links",
    ]),
    ("upload", [
        "upload_dir", "upload_conflict_policy", "upload_atomic_part_file",
        "upload_delete_incomplete", "max_upload_size_mb", "min_free_disk_mb",
        "allowed_extensions", "blocked_extensions", "sanitize_filename",
        "io_buffer_size_kb", "disk_flush_interval_kb",
    ]),
    ("transfer", [
        "download_speed_limit_kbps", "upload_speed_limit_kbps",
        "total_download_limit_kbps", "total_upload_limit_kbps",
        "enable_etag", "cache_control_max_age",
    ]),
    ("security", [
        "enable_auth", "auth_username", "auth_password",
        "auth_protect_upload_only", "ip_filter_mode", "ip_whitelist",
        "ip_blacklist", "enable_cors", "cors_allow_origin",
        "send_security_headers",
    ]),
    ("web", [
        "web_title", "web_theme", "show_server_info", "show_file_size",
        "show_file_mtime", "show_file_ext_badge", "date_time_format",
        "page_footer",
    ]),
    ("console", [
        "enable_dashboard", "enable_color", "refresh_interval_ms",
        "show_config_panel", "show_network_panel", "show_transfers_panel",
        "show_clients_panel", "show_logs_panel", "max_visible_transfers",
        "max_visible_clients", "max_visible_logs", "log_level",
        "log_user_agent", "log_to_file", "log_file_path",
        "open_browser_on_start", "pause_on_exit", "console_title",
    ]),
]

CONFIG_COMMENTS: Dict[str, str] = {
    "enable_ipv4": "启用 IPv4 监听",
    "enable_ipv6": "启用 IPv6 监听",
    "bind_ipv4": "IPv4 绑定地址 (0.0.0.0 表示所有网卡)",
    "bind_ipv6": "IPv6 绑定地址 (:: 表示所有网卡)",
    "port": "默认共享端口（IPv4/IPv6 共用）",
    "ipv4_port": "IPv4 独立端口（0 表示使用 port）",
    "ipv6_port": "IPv6 独立端口（0 表示使用 port）",
    "listen_backlog": "Socket listen 队列长度",
    "max_connections": "最大总并发连接数",
    "max_connections_per_ip": "单 IP 最大并发连接数（0 不限制）",
    "socket_timeout_sec": "Socket 读写超时（秒）",
    "keep_alive": "启用 HTTP Keep-Alive 长连接复用",
    "keep_alive_timeout_sec": "Keep-Alive 空闲超时（秒）",
    "tcp_nodelay": "启用 TCP_NODELAY 降低小包延迟",
    "reuse_addr": "启用 SO_REUSEADDR",
    "socket_send_buf_kb": "Socket 发送缓冲区（KB，0 默认）",
    "socket_recv_buf_kb": "Socket 接收缓冲区（KB，0 默认）",
    "root_dir": "共享根目录（. 为当前启动目录）",
    "allow_subdirectories": "允许浏览子文件夹",
    "show_hidden_files": "显示隐藏文件/文件夹",
    "hide_config_file": "网页列表中隐藏本配置文件",
    "hide_self_executable": "网页列表中隐藏程序自身文件",
    "follow_symlinks": "允许跟随符号链接（默认关）",
    "folders_first": "文件夹始终排在文件前面",
    "default_sort_by": "默认排序字段: name / size / mtime / ext",
    "default_sort_order": "默认排序方向: asc / desc",
    "exclude_patterns": "额外隐藏通配符（逗号分隔，如 *.tmp,*.bak）",
    "calculate_folder_count": "统计子文件夹项目数（大目录建议关闭）",
    "enable_download": "允许下载文件",
    "enable_upload": "允许上传文件",
    "enable_multi_upload": "网页端允许多文件同时选择上传",
    "enable_drag_upload": "网页端允许拖拽文件上传",
    "enable_range_requests": "启用 HTTP Range 断点续传与流媒体拖动",
    "force_download": "强制下载文件（false 允许浏览器预览）",
    "enable_mkdir": "允许网页端新建文件夹",
    "enable_delete": "允许网页端删除文件/空目录（危险，默认关）",
    "enable_rename": "允许网页端重命名文件/目录（默认关）",
    "enable_search": "网页端显示实时搜索框",
    "enable_preview_links": "为图片/视频/文本显示在线预览按钮",
    "upload_dir": "上传保存子目录（留空则保存到当前浏览目录）",
    "upload_conflict_policy": "同名策略: rename / overwrite / reject",
    "upload_atomic_part_file": "先写 .lanshare.part 再改名（false 直接写目标文件）",
    "upload_delete_incomplete": "上传中断时自动删除未写完的残缺文件",
    "max_upload_size_mb": "单文件最大上传体积（MB，0 不限制）",
    "min_free_disk_mb": "磁盘剩余空间保护阈值（MB，0 不检查）",
    "allowed_extensions": "上传扩展名白名单（如 .jpg,.png，留空不限）",
    "blocked_extensions": "上传扩展名黑名单（如 .exe,.bat，留空不限）",
    "sanitize_filename": "自动清理非法文件名字符",
    "io_buffer_size_kb": "磁盘与网络流传输块大小（KB）",
    "disk_flush_interval_kb": "每写入多少 KB 主动刷盘（0 由系统管理）",
    "download_speed_limit_kbps": "单连接下载限速（KB/s，0 不限）",
    "upload_speed_limit_kbps": "单连接上传限速（KB/s，0 不限）",
    "total_download_limit_kbps": "全局总下载限速（KB/s，0 不限）",
    "total_upload_limit_kbps": "全局总上传限速（KB/s，0 不限）",
    "enable_etag": "启用 ETag / Last-Modified 304 缓存",
    "cache_control_max_age": "Cache-Control max-age 秒数",
    "enable_auth": "启用 HTTP Basic 账号密码认证",
    "auth_username": "认证用户名",
    "auth_password": "认证密码",
    "auth_protect_upload_only": "仅写操作（上传等）要求密码，下载免密",
    "ip_filter_mode": "IP 过滤模式: off / whitelist / blacklist",
    "ip_whitelist": "IP 白名单（逗号分隔，支持前缀如 192.168.）",
    "ip_blacklist": "IP 黑名单（逗号分隔，支持前缀）",
    "enable_cors": "启用跨域 CORS 响应头",
    "cors_allow_origin": "CORS Access-Control-Allow-Origin",
    "send_security_headers": "发送安全响应头",
    "web_title": "网页标题",
    "web_theme": "网页主题: auto / light / dark",
    "show_server_info": "网页端显示路径与统计信息条",
    "show_file_size": "网页列表显示文件大小列",
    "show_file_mtime": "网页列表显示修改时间列",
    "show_file_ext_badge": "网页列表显示扩展名徽章",
    "date_time_format": "日期时间格式",
    "page_footer": "网页底部自定义说明文字",
    "enable_dashboard": "启用全屏实时终端仪表盘（false 滚动日志）",
    "enable_color": "启用 ANSI 彩色输出",
    "refresh_interval_ms": "仪表盘刷新间隔（毫秒）",
    "show_config_panel": "仪表盘显示配置摘要区",
    "show_network_panel": "仪表盘显示 IPv4/IPv6 地址区",
    "show_transfers_panel": "仪表盘显示实时传输速度区",
    "show_clients_panel": "仪表盘显示访客统计区",
    "show_logs_panel": "仪表盘显示实时日志区",
    "max_visible_transfers": "仪表盘最多显示传输行数",
    "max_visible_clients": "仪表盘最多显示访客行数",
    "max_visible_logs": "仪表盘最多显示日志行数",
    "log_level": "日志级别: debug / info / warn / error",
    "log_user_agent": "解析并展示访客设备/浏览器信息",
    "log_to_file": "同步写入访问日志文件（默认关）",
    "log_file_path": "访问日志文件路径",
    "open_browser_on_start": "启动后自动打开本机浏览器",
    "pause_on_exit": "退出或出错时暂停按键防闪退",
    "console_title": "终端窗口标题",
}


def _parse_bool(raw: str) -> Optional[bool]:
    v = raw.strip().lower()
    if v in ("1", "true", "yes", "on", "y", "enable", "enabled"):
        return True
    if v in ("0", "false", "no", "off", "n", "disable", "disabled"):
        return False
    return None


def _strip_inline_comment(val: str) -> str:
    # Support unquoted values; strip trailing " # ..." or " ; ..." if preceded by space
    # while keeping literal '#' inside values if no leading whitespace (e.g. passwords/colors).
    s = val.strip()
    if len(s) >= 2 and ((s[0] == '"' and s[-1] == '"') or (s[0] == "'" and s[-1] == "'")):
        return s[1:-1]
    return s


def load_config(config_path: Optional[str] = None) -> Config:
    """Load config if file exists; NEVER create it if missing."""
    cfg = Config()
    target = config_path if config_path else os.path.join(os.getcwd(), CONFIG_FILENAME)
    cfg.config_source_path = os.path.abspath(target)

    if not os.path.isfile(target):
        cfg.config_loaded = False
        return cfg

    field_types: Dict[str, Any] = {
        f.name: f.type for f in dataclasses.fields(Config)
        if not f.name.startswith("config_")
    }
    valid_keys = set(field_types.keys())

    try:
        with open(target, "r", encoding="utf-8-sig") as f:
            lines = f.readlines()
    except OSError as e:
        cfg.config_warnings.append(f"读取配置文件失败: {e}")
        return cfg

    loaded_count = 0
    for lineno, raw_line in enumerate(lines, start=1):
        line = raw_line.strip()
        if not line or line.startswith("#") or line.startswith(";"):
            continue
        if line.startswith("[") and line.endswith("]"):
            continue
        if "=" not in line:
            cfg.config_warnings.append(f"第 {lineno} 行格式无效: {line[:40]}")
            continue
        key, val = line.split("=", 1)
        key = key.strip().lower()
        val = _strip_inline_comment(val)

        if key not in valid_keys:
            cfg.config_warnings.append(f"第 {lineno} 行未知配置项: {key}")
            continue

        default_val = getattr(cfg, key)
        if isinstance(default_val, bool):
            parsed = _parse_bool(val)
            if parsed is None:
                cfg.config_warnings.append(f"第 {lineno} 行布尔值无效 {key}={val}")
                continue
            setattr(cfg, key, parsed)
            loaded_count += 1
        elif isinstance(default_val, int):
            try:
                setattr(cfg, key, int(val))
                loaded_count += 1
            except ValueError:
                cfg.config_warnings.append(f"第 {lineno} 行整数无效 {key}={val}")
        else:
            setattr(cfg, key, val)
            loaded_count += 1

    # Sanitize ranges & enums
    cfg.port = max(1, min(65535, cfg.port))
    if cfg.ipv4_port < 0 or cfg.ipv4_port > 65535:
        cfg.ipv4_port = 0
    if cfg.ipv6_port < 0 or cfg.ipv6_port > 65535:
        cfg.ipv6_port = 0
    cfg.max_connections = max(1, min(4096, cfg.max_connections))
    cfg.max_connections_per_ip = max(0, cfg.max_connections_per_ip)
    cfg.socket_timeout_sec = max(3, cfg.socket_timeout_sec)
    cfg.keep_alive_timeout_sec = max(1, cfg.keep_alive_timeout_sec)
    cfg.io_buffer_size_kb = max(4, min(4096, cfg.io_buffer_size_kb))
    cfg.refresh_interval_ms = max(150, min(10000, cfg.refresh_interval_ms))
    if cfg.default_sort_by not in ("name", "size", "mtime", "ext"):
        cfg.default_sort_by = "name"
    if cfg.default_sort_order not in ("asc", "desc"):
        cfg.default_sort_order = "asc"
    if cfg.upload_conflict_policy not in ("rename", "overwrite", "reject"):
        cfg.upload_conflict_policy = "rename"
    if cfg.ip_filter_mode not in ("off", "whitelist", "blacklist"):
        cfg.ip_filter_mode = "off"
    if cfg.web_theme not in ("auto", "light", "dark"):
        cfg.web_theme = "auto"
    if cfg.log_level.lower() not in LOG_LEVEL_MAP:
        cfg.log_level = "info"

    cfg.config_loaded = True
    cfg.config_loaded_keys = loaded_count
    return cfg


def generate_config_file(target_path: str) -> None:
    """Explicitly generate a fully documented config file ONLY when user invokes --generate-config."""
    cfg = Config()
    out_lines = [
        "# ==============================================================================",
        f"#  {APP_NAME} 配置文件 ({CONFIG_FILENAME})",
        "#  Python 版与 C 语言版共用此配置格式；不存在本文件时程序不会自动创建。",
        "# ==============================================================================",
        "",
    ]
    for sec, keys in CONFIG_SECTIONS:
        out_lines.append(f"[{sec}]")
        for k in keys:
            comment = CONFIG_COMMENTS.get(k, "")
            if comment:
                out_lines.append(f"# {comment}")
            v = getattr(cfg, k)
            if isinstance(v, bool):
                sv = "true" if v else "false"
            else:
                sv = str(v)
            out_lines.append(f"{k} = {sv}")
        out_lines.append("")
    with open(target_path, "w", encoding="utf-8") as f:
        f.write("\n".join(out_lines))


# ==============================================================================
#  Formatting, Display Width & Windows Helpers
# ==============================================================================

def format_bytes(num: float) -> str:
    n = float(max(0.0, num))
    for unit in ("B", "KB", "MB", "GB", "TB"):
        if n < 1024.0 or unit == "TB":
            if unit == "B":
                return f"{int(n)} B"
            return f"{n:.2f} {unit}" if n < 100 else f"{n:.1f} {unit}"
        n /= 1024.0
    return f"{num:.1f} B"


def format_speed(bps: float) -> str:
    if bps <= 0.5:
        return "0 B/s"
    return f"{format_bytes(bps)}/s"


def format_duration(sec: float) -> str:
    s = max(0, int(sec))
    d, rem = divmod(s, 86400)
    h, rem = divmod(rem, 3600)
    m, s = divmod(rem, 60)
    if d > 0:
        return f"{d}d {h:02d}:{m:02d}:{s:02d}"
    return f"{h:02d}:{m:02d}:{s:02d}"


def char_width(ch: str) -> int:
    if ord(ch) < 32:
        return 0
    ea = unicodedata.east_asian_width(ch)
    return 2 if ea in ("W", "F") else 1


def display_width(text: str) -> int:
    # Strip ANSI codes before measuring width
    clean = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", text)
    return sum(char_width(c) for c in clean)


def fit_text(text: str, max_cols: int, align: str = "left") -> str:
    """Truncate or pad plain text accurately for CJK + ASCII console columns."""
    if max_cols <= 0:
        return ""
    w = 0
    out: List[str] = []
    truncated = False
    for ch in text:
        cw = char_width(ch)
        if w + cw > max_cols:
            truncated = True
            break
        out.append(ch)
        w += cw
    if truncated and max_cols >= 2:
        while out and w > max_cols - 1:
            removed = out.pop()
            w -= char_width(removed)
        out.append("…")
        w += 1
    res = "".join(out)
    pad = max(0, max_cols - w)
    if align == "right":
        return (" " * pad) + res
    if align == "center":
        left = pad // 2
        return (" " * left) + res + (" " * (pad - left))
    return res + (" " * pad)


def enable_windows_console(title: str) -> bool:
    """Enable UTF-8 & ANSI VT processing on Windows 10/11 console."""
    if os.name != "nt":
        return True
    try:
        kernel32 = ctypes.windll.kernel32
        kernel32.SetConsoleOutputCP(65001)
        kernel32.SetConsoleCP(65001)
        kernel32.SetConsoleTitleW(title)
        h_out = kernel32.GetStdHandle(-11)  # STD_OUTPUT_HANDLE
        mode = ctypes.c_uint32()
        if kernel32.GetConsoleMode(h_out, ctypes.byref(mode)):
            ENABLE_VIRTUAL_TERMINAL_PROCESSING = 0x0004
            kernel32.SetConsoleMode(h_out, mode.value | ENABLE_VIRTUAL_TERMINAL_PROCESSING)
        return True
    except Exception:
        return False


def is_windows_hidden(full_path: str) -> bool:
    if os.name != "nt":
        return False
    try:
        attrs = ctypes.windll.kernel32.GetFileAttributesW(full_path)
        if attrs == 0xFFFFFFFF:
            return False
        return bool(attrs & 0x2)  # FILE_ATTRIBUTE_HIDDEN
    except Exception:
        return False


def normalize_ip(ip: str) -> str:
    if not ip:
        return "unknown"
    if ip.lower().startswith("::ffff:"):
        v4 = ip[7:]
        if "." in v4:
            return v4
    if "%" in ip:
        ip = ip.split("%", 1)[0]
    return ip


def ip_version_of(ip: str) -> str:
    return "v6" if ":" in ip else "v4"


def parse_user_agent(ua: str) -> str:
    if not ua:
        return "Unknown"
    u = ua.lower()
    os_name = "Other"
    if "windows" in u:
        os_name = "Win"
    elif "android" in u:
        os_name = "Android"
    elif "iphone" in u or "ipad" in u or "ios" in u:
        os_name = "iOS"
    elif "mac os" in u or "macintosh" in u:
        os_name = "macOS"
    elif "linux" in u:
        os_name = "Linux"

    br = "HTTP"
    if "edg/" in u or "edge/" in u:
        br = "Edge"
    elif "micromessenger" in u:
        br = "WeChat"
    elif "chrome/" in u or "crios/" in u:
        br = "Chrome"
    elif "firefox/" in u or "fxios/" in u:
        br = "Firefox"
    elif "safari/" in u and "chrome" not in u:
        br = "Safari"
    elif "curl/" in u:
        return "curl"
    elif "wget/" in u:
        return "wget"
    elif "python" in u or "urllib" in u:
        return "Python"
    elif "powershell" in u:
        return "PowerShell"
    return f"{os_name}/{br}"


def detect_local_ips() -> Tuple[List[str], List[str]]:
    """Detect all local IPv4 and IPv6 addresses (primary first)."""
    v4_list: List[str] = []
    v6_list: List[str] = []

    # Probe primary outbound IPv4
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.settimeout(0.2)
        s.connect(("8.8.8.8", 80))
        ip = s.getsockname()[0]
        s.close()
        if ip and not ip.startswith("127.") and ip not in v4_list:
            v4_list.append(ip)
    except Exception:
        pass

    # Probe primary outbound IPv6
    try:
        s = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
        s.settimeout(0.2)
        s.connect(("2001:4860:4860::8888", 80))
        ip = normalize_ip(s.getsockname()[0])
        s.close()
        if ip and ip != "::1" and ip not in v6_list:
            v6_list.append(ip)
    except Exception:
        pass

    # Enumerate all interface addresses via getaddrinfo
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None):
            fam = info[0]
            addr = normalize_ip(info[4][0])
            if fam == socket.AF_INET:
                if addr.startswith("127.") or addr.startswith("169.254."):
                    continue
                if addr not in v4_list:
                    v4_list.append(addr)
            elif fam == socket.AF_INET6:
                if addr in ("::1", "::"):
                    continue
                if addr not in v6_list:
                    v6_list.append(addr)
    except Exception:
        pass

    # Sort IPv6 so global/ULA addresses appear before fe80:: link-local
    v6_global = [x for x in v6_list if not x.lower().startswith("fe80:")]
    v6_link = [x for x in v6_list if x.lower().startswith("fe80:")]
    v6_list = v6_global + v6_link

    if "127.0.0.1" not in v4_list:
        v4_list.append("127.0.0.1")
    if "::1" not in v6_list:
        v6_list.append("::1")
    return v4_list, v6_list


# ==============================================================================
#  Rate Limiter & Real-Time Telemetry / Stats Engine
# ==============================================================================

class SpeedWindow:
    """Sliding window byte counter for smooth instantaneous throughput (2.0s)."""
    def __init__(self, window_sec: float = 2.0):
        self.window_sec = window_sec
        self._samples: Deque[Tuple[float, int]] = collections.deque()

    def add(self, nbytes: int, now: Optional[float] = None) -> None:
        if nbytes <= 0:
            return
        t = now if now is not None else time.monotonic()
        self._samples.append((t, nbytes))
        self._prune(t)

    def _prune(self, now: float) -> None:
        cutoff = now - self.window_sec
        while self._samples and self._samples[0][0] < cutoff:
            self._samples.popleft()

    def rate_bps(self, now: Optional[float] = None) -> float:
        t = now if now is not None else time.monotonic()
        self._prune(t)
        if not self._samples:
            return 0.0
        total = sum(b for _, b in self._samples)
        span = max(0.35, min(self.window_sec, t - self._samples[0][0] + 0.1))
        return total / span


class GlobalRateLimiter:
    """Thread-safe shared token-bucket pacer for global download/upload throttling."""
    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._next_free: float = 0.0

    def consume(self, nbytes: int, limit_kbps: int, stop_event: threading.Event) -> None:
        if limit_kbps <= 0 or nbytes <= 0:
            return
        rate_bps = limit_kbps * 1024.0
        duration = nbytes / rate_bps
        with self._lock:
            now = time.monotonic()
            if self._next_free < now:
                self._next_free = now
            wait_until = self._next_free
            self._next_free += duration
        sleep_sec = wait_until - time.monotonic()
        while sleep_sec > 0.002 and not stop_event.is_set():
            step = min(sleep_sec, 0.1)
            time.sleep(step)
            sleep_sec = wait_until - time.monotonic()


@dataclasses.dataclass
class TransferRecord:
    tid: int
    direction: str  # "DOWN" or "UP"
    client_ip: str
    ip_ver: str
    filename: str
    rel_path: str
    total_bytes: int  # -1 if unknown
    transferred_bytes: int = 0
    start_mono: float = dataclasses.field(default_factory=time.monotonic)
    end_mono: float = 0.0
    status: str = "RUNNING"  # RUNNING / DONE / ERROR / ABORTED
    window: SpeedWindow = dataclasses.field(default_factory=lambda: SpeedWindow(2.0), repr=False)

    def current_speed(self, now: float) -> float:
        if self.status != "RUNNING":
            dur = max(0.001, (self.end_mono or now) - self.start_mono)
            return self.transferred_bytes / dur
        return self.window.rate_bps(now)

    def avg_speed(self, now: float) -> float:
        dur = max(0.001, (self.end_mono or now) - self.start_mono)
        return self.transferred_bytes / dur

    def progress_pct(self) -> Optional[float]:
        if self.total_bytes <= 0:
            return None
        return min(100.0, (self.transferred_bytes * 100.0) / self.total_bytes)

    def eta_sec(self, now: float) -> Optional[float]:
        if self.total_bytes <= 0 or self.transferred_bytes >= self.total_bytes:
            return 0.0
        spd = self.current_speed(now)
        if spd <= 1.0:
            return None
        return (self.total_bytes - self.transferred_bytes) / spd


@dataclasses.dataclass
class VisitorStats:
    ip: str
    ip_ver: str
    device: str = "Unknown"
    user_agent: str = ""
    first_seen: float = dataclasses.field(default_factory=time.time)
    last_seen: float = dataclasses.field(default_factory=time.time)
    active_conns: int = 0
    total_requests: int = 0
    bytes_down: int = 0
    bytes_up: int = 0
    files_down: int = 0
    files_up: int = 0
    last_method: str = ""
    last_path: str = ""
    last_status: int = 0


@dataclasses.dataclass
class LogEntry:
    timestamp: str
    level: str
    client_ip: str
    method: str
    status: int
    message: str


class StatsManager:
    def __init__(self, cfg: Config) -> None:
        self.cfg = cfg
        self.lock = threading.Lock()
        self.start_time = time.time()
        self.start_mono = time.monotonic()

        self.active_connections = 0
        self.peak_connections = 0
        self.ip_active_conns: Dict[str, int] = collections.defaultdict(int)

        self.total_requests = 0
        self.total_downloads = 0
        self.total_uploads = 0
        self.total_bytes_down = 0
        self.total_bytes_up = 0
        self.total_errors = 0
        self.total_blocked = 0

        self.down_window = SpeedWindow(2.0)
        self.up_window = SpeedWindow(2.0)
        self.peak_down_bps = 0.0
        self.peak_up_bps = 0.0

        self._next_tid = 1
        self.active_transfers: Dict[int, TransferRecord] = {}
        self.recent_transfers: Deque[TransferRecord] = collections.deque(maxlen=60)
        self.visitors: Dict[str, VisitorStats] = {}
        self.logs: Deque[LogEntry] = collections.deque(maxlen=400)

        self.ipv4_status: str = "DISABLED"
        self.ipv6_status: str = "DISABLED"
        self.ipv4_urls: List[str] = []
        self.ipv6_urls: List[str] = []

        self.down_limiter = GlobalRateLimiter()
        self.up_limiter = GlobalRateLimiter()
        self._log_file_lock = threading.Lock()

    def update_config(self, new_cfg: Config) -> None:
        with self.lock:
            self.cfg = new_cfg

    def try_acquire_connection(self, client_ip: str) -> Tuple[bool, str]:
        with self.lock:
            if self.active_connections >= self.cfg.max_connections:
                self.total_blocked += 1
                return False, f"已达最大并发连接上限 ({self.cfg.max_connections})"
            per_ip = self.cfg.max_connections_per_ip
            if per_ip > 0 and self.ip_active_conns[client_ip] >= per_ip:
                self.total_blocked += 1
                return False, f"单 IP 并发连接上限 ({per_ip})"
            self.active_connections += 1
            if self.active_connections > self.peak_connections:
                self.peak_connections = self.active_connections
            self.ip_active_conns[client_ip] += 1
            v = self._get_or_create_visitor_locked(client_ip)
            v.active_conns += 1
            v.last_seen = time.time()
            return True, ""

    def release_connection(self, client_ip: str) -> None:
        with self.lock:
            self.active_connections = max(0, self.active_connections - 1)
            cur = max(0, self.ip_active_conns.get(client_ip, 0) - 1)
            if cur == 0:
                self.ip_active_conns.pop(client_ip, None)
            else:
                self.ip_active_conns[client_ip] = cur
            v = self.visitors.get(client_ip)
            if v:
                v.active_conns = max(0, v.active_conns - 1)
                v.last_seen = time.time()

    def _get_or_create_visitor_locked(self, client_ip: str) -> VisitorStats:
        v = self.visitors.get(client_ip)
        if v is None:
            v = VisitorStats(ip=client_ip, ip_ver=ip_version_of(client_ip))
            self.visitors[client_ip] = v
        return v

    def record_request(self, client_ip: str, method: str, path: str, status: int, user_agent: str = "") -> None:
        with self.lock:
            self.total_requests += 1
            if status >= 400:
                self.total_errors += 1
            if status in (401, 403, 429):
                self.total_blocked += 1
            v = self._get_or_create_visitor_locked(client_ip)
            v.total_requests += 1
            v.last_seen = time.time()
            v.last_method = method
            v.last_path = path
            v.last_status = status
            if user_agent and self.cfg.log_user_agent:
                v.user_agent = user_agent
                v.device = parse_user_agent(user_agent)

    def start_transfer(self, direction: str, client_ip: str, filename: str, rel_path: str, total_bytes: int) -> int:
        with self.lock:
            tid = self._next_tid
            self._next_tid += 1
            rec = TransferRecord(
                tid=tid,
                direction=direction,
                client_ip=client_ip,
                ip_ver=ip_version_of(client_ip),
                filename=filename,
                rel_path=rel_path,
                total_bytes=total_bytes,
            )
            self.active_transfers[tid] = rec
            return tid

    def add_transfer_bytes(self, tid: int, nbytes: int) -> None:
        if nbytes <= 0:
            return
        now = time.monotonic()
        with self.lock:
            rec = self.active_transfers.get(tid)
            if not rec:
                return
            rec.transferred_bytes += nbytes
            rec.window.add(nbytes, now)
            v = self._get_or_create_visitor_locked(rec.client_ip)
            v.last_seen = time.time()
            if rec.direction == "DOWN":
                self.total_bytes_down += nbytes
                self.down_window.add(nbytes, now)
                v.bytes_down += nbytes
                cur_spd = self.down_window.rate_bps(now)
                if cur_spd > self.peak_down_bps:
                    self.peak_down_bps = cur_spd
            else:
                self.total_bytes_up += nbytes
                self.up_window.add(nbytes, now)
                v.bytes_up += nbytes
                cur_spd = self.up_window.rate_bps(now)
                if cur_spd > self.peak_up_bps:
                    self.peak_up_bps = cur_spd

    def finish_transfer(self, tid: int, status: str = "DONE") -> Optional[TransferRecord]:
        with self.lock:
            rec = self.active_transfers.pop(tid, None)
            if not rec:
                return None
            rec.end_mono = time.monotonic()
            rec.status = status
            if status == "DONE":
                v = self._get_or_create_visitor_locked(rec.client_ip)
                if rec.direction == "DOWN":
                    self.total_downloads += 1
                    v.files_down += 1
                else:
                    self.total_uploads += 1
                    v.files_up += 1
            self.recent_transfers.appendleft(rec)
            return rec

    def log(self, level: str, message: str, client_ip: str = "-", method: str = "-", status: int = 0) -> None:
        lv_num = LOG_LEVEL_MAP.get(level.lower(), 20)
        if lv_num < self.cfg.log_level_num():
            return
        ts = time.strftime("%H:%M:%S")
        full_ts = time.strftime("%Y-%m-%d %H:%M:%S")
        entry = LogEntry(
            timestamp=ts,
            level=level.upper(),
            client_ip=client_ip,
            method=method,
            status=status,
            message=message,
        )
        with self.lock:
            self.logs.append(entry)
            log_to_file = self.cfg.log_to_file
            log_path = self.cfg.log_file_path
            dash = self.cfg.enable_dashboard

        if log_to_file and log_path:
            try:
                with self._log_file_lock:
                    with open(log_path, "a", encoding="utf-8") as lf:
                        lf.write(f"[{full_ts}] [{entry.level:<5}] {client_ip} {method} {status or '-'} {message}\n")
            except OSError:
                pass

        if not dash:
            st_s = str(status) if status else "-"
            try:
                print(f"[{ts}] [{entry.level:<5}] {client_ip:<15} {method:<4} {st_s:<3} {message}", flush=True)
            except Exception:
                pass

    def clear_logs(self) -> None:
        with self.lock:
            self.logs.clear()


# ==============================================================================
#  Security, Path Resolution & File Helpers
# ==============================================================================

def ip_matches_rules(client_ip: str, rules: List[str]) -> bool:
    ip_low = client_ip.lower()
    for r in rules:
        rl = r.lower()
        if not rl:
            continue
        if rl == "*":
            return True
        if ip_low == rl:
            return True
        if rl.endswith(".") or rl.endswith(":"):
            if ip_low.startswith(rl):
                return True
        elif "*" in rl:
            if fnmatch.fnmatch(ip_low, rl):
                return True
    return False


def check_ip_allowed(client_ip: str, cfg: Config) -> bool:
    mode = cfg.ip_filter_mode
    if mode == "off":
        return True
    if mode == "whitelist":
        return ip_matches_rules(client_ip, cfg.parse_csv(cfg.ip_whitelist))
    if mode == "blacklist":
        return not ip_matches_rules(client_ip, cfg.parse_csv(cfg.ip_blacklist))
    return True


def check_basic_auth(headers: Dict[str, str], cfg: Config, is_write_op: bool) -> bool:
    if not cfg.enable_auth:
        return True
    if cfg.auth_protect_upload_only and not is_write_op:
        return True
    auth = headers.get("authorization", "")
    if not auth.lower().startswith("basic "):
        return False
    try:
        decoded = base64.b64decode(auth[6:].strip()).decode("utf-8", errors="replace")
        if ":" not in decoded:
            return False
        user, pwd = decoded.split(":", 1)
        return user == cfg.auth_username and pwd == cfg.auth_password
    except Exception:
        return False


def sanitize_filename(name: str, do_sanitize: bool) -> str:
    # Always strip path separators & null bytes
    name = name.replace("\x00", "").replace("\\", "/").split("/")[-1].strip()
    if do_sanitize:
        name = re.sub(r'[<>:"|?*\x00-\x1f]', "_", name)
        name = name.rstrip(". ")
        stem = os.path.splitext(name)[0].upper()
        if stem in WINDOWS_RESERVED_NAMES:
            name = "_" + name
    if not name or name in (".", ".."):
        return ""
    return name


def resolve_safe_path(root_dir: str, rel_url_path: str, cfg: Config) -> Optional[str]:
    """Resolve URL-decoded relative path securely inside root_dir."""
    if "\x00" in rel_url_path:
        return None
    # Strip leading slashes and normalize posix parts
    clean = rel_url_path.replace("\\", "/")
    parts: List[str] = []
    for seg in clean.split("/"):
        if not seg or seg == ".":
            continue
        if seg == "..":
            return None
        parts.append(seg)

    if len(parts) > 0 and not cfg.allow_subdirectories:
        # Allow direct file in root only; forbid entering subdirectories
        if len(parts) > 1:
            return None

    root_abs = os.path.abspath(root_dir)
    candidate = os.path.abspath(os.path.join(root_abs, *parts)) if parts else root_abs

    try:
        if os.path.commonpath([root_abs, candidate]) != root_abs:
            return None
    except ValueError:
        return None

    if not cfg.follow_symlinks:
        # Check every existing component from root down to candidate for symlinks
        cur = root_abs
        for p in parts:
            cur = os.path.join(cur, p)
            if os.path.islink(cur):
                return None

    return candidate


def should_hide_entry(name: str, full_path: str, cfg: Config, self_exec_path: str) -> bool:
    low = name.lower()
    if cfg.hide_config_file:
        if low == CONFIG_FILENAME.lower():
            return True
        if cfg.config_source_path and os.path.normcase(os.path.abspath(full_path)) == os.path.normcase(cfg.config_source_path):
            return True
        if cfg.log_to_file and cfg.log_file_path:
            lp = os.path.abspath(cfg.log_file_path)
            if os.path.normcase(os.path.abspath(full_path)) == os.path.normcase(lp):
                return True
    if cfg.hide_self_executable and self_exec_path:
        if os.path.normcase(os.path.abspath(full_path)) == os.path.normcase(self_exec_path):
            return True
    if not cfg.show_hidden_files:
        if name.startswith(".") or is_windows_hidden(full_path):
            return True
    patterns = cfg.parse_csv(cfg.exclude_patterns)
    for pat in patterns:
        if fnmatch.fnmatch(low, pat.lower()):
            return True
    return False


def check_extension_allowed(filename: str, cfg: Config) -> Tuple[bool, str]:
    ext = os.path.splitext(filename)[1].lower()
    allowed = [e.lower() if e.startswith(".") else "." + e.lower() for e in cfg.parse_csv(cfg.allowed_extensions)]
    blocked = [e.lower() if e.startswith(".") else "." + e.lower() for e in cfg.parse_csv(cfg.blocked_extensions)]
    if allowed and ext not in allowed:
        return False, f"扩展名 {ext or '(无)'} 不在允许白名单中"
    if blocked and ext in blocked:
        return False, f"扩展名 {ext} 已被禁止上传"
    return True, ""


def pick_upload_destination(dest_dir: str, filename: str, policy: str) -> Tuple[Optional[str], str, Optional[str]]:
    """Return (final_path, final_name, error_msg)."""
    candidate = os.path.join(dest_dir, filename)
    if not os.path.exists(candidate):
        return candidate, filename, None
    if policy == "overwrite":
        return candidate, filename, None
    if policy == "reject":
        return None, filename, f"目标文件已存在且策略为拒绝覆盖: {filename}"
    # rename policy
    stem, ext = os.path.splitext(filename)
    for i in range(1, 10000):
        new_name = f"{stem} ({i}){ext}"
        new_path = os.path.join(dest_dir, new_name)
        if not os.path.exists(new_path):
            return new_path, new_name, None
    return None, filename, "重命名编号超出上限"


def guess_mime_type(path: str) -> str:
    ext = os.path.splitext(path)[1].lower()
    if ext in EXTRA_MIME_TYPES:
        return EXTRA_MIME_TYPES[ext]
    mt, _ = mimetypes.guess_type(path)
    if mt:
        if mt.startswith("text/"):
            return f"{mt}; charset=utf-8"
        return mt
    return "application/octet-stream"


def make_content_disposition(filename: str, force_attachment: bool) -> str:
    disp = "attachment" if force_attachment else "inline"
    ascii_fallback = re.sub(r'[^\x20-\x7e]', "_", filename).replace('"', "'").replace("\\", "_")
    if not ascii_fallback.strip("_"):
        ascii_fallback = "download" + os.path.splitext(filename)[1]
    encoded = urllib.parse.quote(filename, safe="")
    return f'{disp}; filename="{ascii_fallback}"; filename*=UTF-8\'\'{encoded}'


# ==============================================================================
#  Embedded Modern Responsive Web UI (100% Self-Contained, Offline-Ready)
# ==============================================================================

WEB_HTML_TEMPLATE = r"""<!DOCTYPE html>
<html lang="zh-CN" data-theme="__THEME__">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>__PAGE_TITLE__</title>
<style>
:root{
  --bg:#f3f5f9;--surface:#ffffff;--surface-2:#f8fafc;--border:#e2e8f0;
  --text:#0f172a;--muted:#64748b;--primary:#2563eb;--primary-h:#1d4ed8;
  --success:#16a34a;--danger:#dc2626;--warn:#d97706;--badge:#eff6ff;--badge-t:#1d4ed8;
  --shadow:0 4px 20px rgba(15,23,42,.06);--radius:12px;
}
@media (prefers-color-scheme:dark){
  html[data-theme="auto"]{
    --bg:#0b1120;--surface:#111827;--surface-2:#1e293b;--border:#1f2937;
    --text:#f1f5f9;--muted:#94a3b8;--primary:#3b82f6;--primary-h:#60a5fa;
    --success:#22c55e;--danger:#ef4444;--warn:#f59e0b;--badge:#172554;--badge-t:#93c5fd;
    --shadow:0 4px 24px rgba(0,0,0,.35);
  }
}
html[data-theme="dark"]{
  --bg:#0b1120;--surface:#111827;--surface-2:#1e293b;--border:#1f2937;
  --text:#f1f5f9;--muted:#94a3b8;--primary:#3b82f6;--primary-h:#60a5fa;
  --success:#22c55e;--danger:#ef4444;--warn:#f59e0b;--badge:#172554;--badge-t:#93c5fd;
  --shadow:0 4px 24px rgba(0,0,0,.35);
}
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:-apple-system,BlinkMacSystemFont,"Segoe UI","Microsoft YaHei","PingFang SC",sans-serif;background:var(--bg);color:var(--text);line-height:1.5;min-height:100vh}
a{color:inherit;text-decoration:none}
.topbar{position:sticky;top:0;z-index:30;background:var(--surface);border-bottom:1px solid var(--border);box-shadow:0 1px 8px rgba(0,0,0,.04)}
.topbar-in{max-width:1180px;margin:0 auto;padding:12px 18px;display:flex;align-items:center;justify-content:space-between;gap:12px;flex-wrap:wrap}
.brand{display:flex;align-items:center;gap:10px;font-weight:700;font-size:18px}
.brand-logo{width:34px;height:34px;border-radius:10px;background:linear-gradient(135deg,#2563eb,#06b6d4);display:flex;align-items:center;justify-content:center;color:#fff;font-size:18px;flex-shrink:0}
.top-actions{display:flex;align-items:center;gap:8px;flex-wrap:wrap}
.btn{display:inline-flex;align-items:center;gap:6px;padding:8px 14px;border-radius:9px;border:1px solid var(--border);background:var(--surface-2);color:var(--text);font-size:14px;font-weight:600;cursor:pointer;transition:.15s ease;white-space:nowrap}
.btn:hover{border-color:var(--primary);color:var(--primary)}
.btn-primary{background:var(--primary);border-color:var(--primary);color:#fff}
.btn-primary:hover{background:var(--primary-h);border-color:var(--primary-h);color:#fff}
.btn-sm{padding:5px 10px;font-size:12.5px;border-radius:7px;font-weight:500}
.btn-danger:hover{border-color:var(--danger);color:var(--danger)}
.wrap{max-width:1180px;margin:0 auto;padding:18px}
.card{background:var(--surface);border:1px solid var(--border);border-radius:var(--radius);box-shadow:var(--shadow);overflow:hidden}
.infobar{display:flex;align-items:center;justify-content:space-between;gap:12px;flex-wrap:wrap;padding:12px 16px;background:var(--surface);border:1px solid var(--border);border-radius:var(--radius);margin-bottom:14px;font-size:13.5px}
.crumb{display:flex;align-items:center;flex-wrap:wrap;gap:6px;font-weight:600}
.crumb a{color:var(--primary);padding:2px 6px;border-radius:6px}
.crumb a:hover{background:var(--badge)}
.crumb .sep{color:var(--muted)}
.stats-pills{display:flex;align-items:center;gap:8px;flex-wrap:wrap;color:var(--muted);font-size:12.5px}
.pill{background:var(--surface-2);border:1px solid var(--border);padding:3px 9px;border-radius:999px}
.toolbar{display:flex;align-items:center;justify-content:space-between;gap:10px;flex-wrap:wrap;padding:12px 16px;border-bottom:1px solid var(--border);background:var(--surface-2)}
.search-box{flex:1;min-width:180px;max-width:340px;position:relative}
.search-box input{width:100%;padding:7px 12px 7px 32px;border-radius:8px;border:1px solid var(--border);background:var(--surface);color:var(--text);font-size:13.5px;outline:none}
.search-box input:focus{border-color:var(--primary)}
.search-box span{position:absolute;left:10px;top:50%;transform:translateY(-50%);color:var(--muted);font-size:13px}
.sort-group{display:flex;align-items:center;gap:6px;font-size:13px;color:var(--muted)}
select{padding:6px 10px;border-radius:8px;border:1px solid var(--border);background:var(--surface);color:var(--text);font-size:13px;outline:none}
.upload-panel{margin-bottom:14px;display:none}
.upload-panel.active{display:block}
.upload-head{display:flex;align-items:center;justify-content:space-between;padding:10px 16px;background:var(--surface-2);border-bottom:1px solid var(--border);font-size:13.5px;font-weight:600}
.upload-list{max-height:260px;overflow-y:auto}
.up-item{padding:10px 16px;border-bottom:1px solid var(--border);display:flex;flex-direction:column;gap:5px}
.up-item:last-child{border-bottom:none}
.up-row{display:flex;align-items:center;justify-content:space-between;gap:10px;font-size:13px}
.up-name{font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.up-meta{color:var(--muted);font-size:12px;white-space:nowrap}
.bar{height:7px;background:var(--surface-2);border-radius:999px;overflow:hidden;border:1px solid var(--border)}
.bar-fill{height:100%;width:0%;background:linear-gradient(90deg,#2563eb,#06b6d4);transition:width .12s linear}
.bar-fill.done{background:var(--success)}
.bar-fill.err{background:var(--danger)}
table{width:100%;border-collapse:collapse}
th,td{padding:11px 14px;text-align:left;border-bottom:1px solid var(--border);font-size:14px}
th{font-size:12.5px;color:var(--muted);font-weight:600;background:var(--surface);user-select:none}
tr:last-child td{border-bottom:none}
tbody tr:hover{background:var(--surface-2)}
.name-cell{display:flex;align-items:center;gap:10px;min-width:0}
.ico{font-size:19px;width:24px;text-align:center;flex-shrink:0}
.fname{font-weight:500;word-break:break-all}
.fname:hover{color:var(--primary);text-decoration:underline}
.badge{display:inline-block;padding:1px 6px;border-radius:5px;background:var(--badge);color:var(--badge-t);font-size:11px;font-weight:600;margin-left:6px;text-transform:uppercase}
.col-size{white-space:nowrap;color:var(--muted);font-variant-numeric:tabular-nums;width:110px}
.col-time{white-space:nowrap;color:var(--muted);font-variant-numeric:tabular-nums;width:170px}
.col-act{white-space:nowrap;text-align:right;width:1%}
.act-btns{display:inline-flex;gap:6px;justify-content:flex-end}
.empty{padding:48px 16px;text-align:center;color:var(--muted);font-size:14.5px}
.drop-overlay{position:fixed;inset:0;z-index:80;background:rgba(37,99,235,.16);backdrop-filter:blur(3px);border:3px dashed var(--primary);display:none;align-items:center;justify-content:center}
.drop-overlay.show{display:flex}
.drop-box{background:var(--surface);padding:28px 42px;border-radius:16px;box-shadow:var(--shadow);text-align:center;font-size:18px;font-weight:700;color:var(--primary)}
.footer{text-align:center;color:var(--muted);font-size:12.5px;margin:18px 0 8px}
.toast{position:fixed;right:18px;bottom:18px;z-index:90;background:var(--text);color:var(--surface);padding:10px 16px;border-radius:10px;font-size:13.5px;box-shadow:var(--shadow);opacity:0;transform:translateY(10px);transition:.2s;pointer-events:none}
.toast.show{opacity:1;transform:translateY(0)}
@media (max-width:720px){
  .col-time{display:none}
  th,td{padding:10px 10px;font-size:13.5px}
  .topbar-in{padding:10px 12px}
  .wrap{padding:12px}
}
</style>
</head>
<body>
<header class="topbar">
  <div class="topbar-in">
    <div class="brand">
      <div class="brand-logo">⇄</div>
      <span id="brandTitle">__PAGE_TITLE__</span>
    </div>
    <div class="top-actions">
      <input type="file" id="fileInput" style="display:none">
      <button class="btn btn-primary" id="btnUpload" style="display:none">⬆ 上传文件</button>
      <button class="btn" id="btnMkdir" style="display:none">📁 新建文件夹</button>
      <button class="btn" id="btnRefresh" title="刷新目录">⟳ 刷新</button>
      <button class="btn" id="btnTheme" title="切换深浅色">◐</button>
    </div>
  </div>
</header>

<main class="wrap">
  <div class="infobar" id="infoBar">
    <div class="crumb" id="breadcrumb"></div>
    <div class="stats-pills" id="statsPills"></div>
  </div>

  <div class="card upload-panel" id="uploadPanel">
    <div class="upload-head">
      <span id="uploadSummary">上传队列</span>
      <button class="btn btn-sm" id="btnClearDone">清除已完成</button>
    </div>
    <div class="upload-list" id="uploadList"></div>
  </div>

  <div class="card">
    <div class="toolbar">
      <div class="search-box" id="searchWrap">
        <span>🔍</span>
        <input type="search" id="searchInput" placeholder="搜索当前目录文件或文件夹...">
      </div>
      <div class="sort-group">
        <span>排序:</span>
        <select id="sortBy">
          <option value="name">名称</option>
          <option value="size">大小</option>
          <option value="mtime">修改时间</option>
          <option value="ext">类型</option>
        </select>
        <select id="sortOrder">
          <option value="asc">升序 ↑</option>
          <option value="desc">降序 ↓</option>
        </select>
      </div>
    </div>
    <div style="overflow-x:auto">
      <table>
        <thead>
          <tr>
            <th>名称</th>
            <th class="col-size" id="thSize">大小</th>
            <th class="col-time" id="thTime">修改时间</th>
            <th class="col-act">操作</th>
          </tr>
        </thead>
        <tbody id="fileTbody"></tbody>
      </table>
      <div class="empty" id="emptyState" style="display:none">当前目录为空或没有匹配项</div>
    </div>
  </div>

  <div class="footer" id="footerText"></div>
</main>

<div class="drop-overlay" id="dropOverlay">
  <div class="drop-box">📂 松开鼠标即可直接上传到当前目录</div>
</div>
<div class="toast" id="toast"></div>

<script>
const DATA = __INIT_JSON__;
const CFG = DATA.cfg;
let entries = DATA.entries || [];
let currentSortBy = CFG.default_sort_by || "name";
let currentSortOrder = CFG.default_sort_order || "asc";
let searchQuery = "";

const $ = id => document.getElementById(id);

function fmtBytes(n){
  if(n == null || n < 0) return "-";
  const u = ["B","KB","MB","GB","TB"];
  let v = n, i = 0;
  while(v >= 1024 && i < u.length - 1){ v /= 1024; i++; }
  return i === 0 ? v + " B" : (v < 100 ? v.toFixed(2) : v.toFixed(1)) + " " + u[i];
}
function toast(msg){
  const t = $("toast");
  t.textContent = msg;
  t.classList.add("show");
  clearTimeout(window.__toastTimer);
  window.__toastTimer = setTimeout(() => t.classList.remove("show"), 2600);
}
function fileIcon(e){
  if(e.is_dir) return "📁";
  const ext = (e.ext || "").toLowerCase();
  if([".png",".jpg",".jpeg",".gif",".webp",".svg",".bmp",".ico",".avif"].includes(ext)) return "🖼";
  if([".mp4",".mkv",".avi",".mov",".webm",".flv",".wmv"].includes(ext)) return "🎬";
  if([".mp3",".wav",".flac",".aac",".ogg",".m4a"].includes(ext)) return "🎵";
  if([".zip",".rar",".7z",".tar",".gz",".bz2",".xz"].includes(ext)) return "🗜";
  if([".pdf",".doc",".docx",".xls",".xlsx",".ppt",".pptx",".txt",".md"].includes(ext)) return "📄";
  if([".py",".c",".h",".cpp",".js",".ts",".html",".css",".json",".go",".rs",".java",".sh",".bat",".ps1"].includes(ext)) return "💻";
  if([".exe",".msi",".apk",".dmg",".iso"].includes(ext)) return "⚙";
  return "📃";
}
function encPath(rel){
  return rel.split("/").filter(Boolean).map(encodeURIComponent).join("/");
}

function initUI(){
  const savedTheme = localStorage.getItem("lanshare_theme");
  if(savedTheme) document.documentElement.setAttribute("data-theme", savedTheme);

  if(CFG.enable_upload){
    $("btnUpload").style.display = "inline-flex";
    if(CFG.enable_multi_upload) $("fileInput").setAttribute("multiple","multiple");
  }
  if(CFG.enable_mkdir) $("btnMkdir").style.display = "inline-flex";
  if(!CFG.enable_search) $("searchWrap").style.display = "none";
  if(!CFG.show_file_size) $("thSize").style.display = "none";
  if(!CFG.show_file_mtime) $("thTime").style.display = "none";
  if(!CFG.show_server_info) $("statsPills").style.display = "none";

  $("sortBy").value = currentSortBy;
  $("sortOrder").value = currentSortOrder;

  // Breadcrumb
  const bc = $("breadcrumb");
  const rootA = document.createElement("a");
  rootA.href = "/";
  rootA.textContent = "🏠 根目录";
  bc.appendChild(rootA);
  const parts = (DATA.rel_dir || "").split("/").filter(Boolean);
  let acc = "";
  parts.forEach((p, idx) => {
    const sep = document.createElement("span");
    sep.className = "sep";
    sep.textContent = "/";
    bc.appendChild(sep);
    acc += (acc ? "/" : "") + p;
    if(idx === parts.length - 1){
      const sp = document.createElement("span");
      sp.textContent = p;
      bc.appendChild(sp);
    }else{
      const a = document.createElement("a");
      a.href = "/" + encPath(acc) + "/";
      a.textContent = p;
      bc.appendChild(a);
    }
  });

  // Stats pills
  const sp = $("statsPills");
  const dirCnt = entries.filter(e => e.is_dir).length;
  const fileCnt = entries.length - dirCnt;
  const totalSz = entries.reduce((s,e) => s + (e.is_dir ? 0 : (e.size || 0)), 0);
  const pills = [
    `📁 ${dirCnt} 文件夹`,
    `📄 ${fileCnt} 文件`,
    `💾 ${fmtBytes(totalSz)}`,
    `⚙ ${DATA.engine}`
  ];
  if(CFG.max_upload_size_mb > 0) pills.push(`⬆ 限 ${CFG.max_upload_size_mb} MB`);
  pills.forEach(txt => {
    const d = document.createElement("span");
    d.className = "pill";
    d.textContent = txt;
    sp.appendChild(d);
  });

  $("footerText").textContent = CFG.page_footer || `${DATA.app_name} · ${DATA.engine} · 支持 IPv4 / IPv6 双栈直传`;
  renderList();
}

function renderList(){
  const tbody = $("fileTbody");
  tbody.innerHTML = "";

  // Parent folder link
  if(DATA.rel_dir && CFG.allow_subdirectories){
    const parts = DATA.rel_dir.split("/").filter(Boolean);
    parts.pop();
    const parentHref = parts.length ? "/" + encPath(parts.join("/")) + "/" : "/";
    const tr = document.createElement("tr");
    tr.innerHTML = `
      <td><div class="name-cell"><span class="ico">↩</span><a class="fname" href="${parentHref}">.. (返回上一级)</a></div></td>
      ${CFG.show_file_size ? '<td class="col-size">-</td>' : ''}
      ${CFG.show_file_mtime ? '<td class="col-time">-</td>' : ''}
      <td class="col-act"></td>`;
    tbody.appendChild(tr);
  }

  const q = searchQuery.trim().toLowerCase();
  let list = entries.filter(e => !q || e.name.toLowerCase().includes(q));

  const dirMul = currentSortOrder === "desc" ? -1 : 1;
  list.sort((a, b) => {
    if(CFG.folders_first && a.is_dir !== b.is_dir) return a.is_dir ? -1 : 1;
    let cmp = 0;
    if(currentSortBy === "size") cmp = (a.size || 0) - (b.size || 0);
    else if(currentSortBy === "mtime") cmp = (a.mtime_ts || 0) - (b.mtime_ts || 0);
    else if(currentSortBy === "ext") cmp = (a.ext || "").localeCompare(b.ext || "") || a.name.localeCompare(b.name, "zh-CN");
    else cmp = a.name.localeCompare(b.name, "zh-CN", {numeric:true});
    return cmp * dirMul;
  });

  $("emptyState").style.display = list.length === 0 ? "block" : "none";

  list.forEach(e => {
    const tr = document.createElement("tr");
    const rel = DATA.rel_dir ? DATA.rel_dir + "/" + e.name : e.name;
    const urlPath = "/" + encPath(rel) + (e.is_dir ? "/" : "");

    const tdName = document.createElement("td");
    const nc = document.createElement("div");
    nc.className = "name-cell";
    const ico = document.createElement("span");
    ico.className = "ico";
    ico.textContent = fileIcon(e);
    nc.appendChild(ico);

    const link = document.createElement("a");
    link.className = "fname";
    if(e.is_dir){
      link.href = CFG.allow_subdirectories ? urlPath : "javascript:void(0)";
    }else{
      link.href = CFG.enable_download ? (urlPath + (CFG.force_download ? "?download=1" : "")) : "javascript:void(0)";
      if(CFG.force_download && CFG.enable_download) link.setAttribute("download", e.name);
    }
    link.textContent = e.name;
    nc.appendChild(link);

    if(!e.is_dir && CFG.show_file_ext_badge && e.ext){
      const b = document.createElement("span");
      b.className = "badge";
      b.textContent = e.ext.replace(/^\./, "");
      nc.appendChild(b);
    }
    tdName.appendChild(nc);
    tr.appendChild(tdName);

    if(CFG.show_file_size){
      const tdS = document.createElement("td");
      tdS.className = "col-size";
      if(e.is_dir){
        tdS.textContent = e.item_count >= 0 ? (e.item_count + " 项") : "文件夹";
      }else{
        tdS.textContent = fmtBytes(e.size);
      }
      tr.appendChild(tdS);
    }
    if(CFG.show_file_mtime){
      const tdT = document.createElement("td");
      tdT.className = "col-time";
      tdT.textContent = e.mtime_str || "-";
      tr.appendChild(tdT);
    }

    const tdA = document.createElement("td");
    tdA.className = "col-act";
    const acts = document.createElement("div");
    acts.className = "act-btns";

    if(e.is_dir){
      if(CFG.allow_subdirectories){
        const aOpen = document.createElement("a");
        aOpen.className = "btn btn-sm";
        aOpen.href = urlPath;
        aOpen.textContent = "打开";
        acts.appendChild(aOpen);
      }
    }else if(CFG.enable_download){
      if(CFG.enable_preview_links && !CFG.force_download && e.previewable){
        const aPrev = document.createElement("a");
        aPrev.className = "btn btn-sm";
        aPrev.href = urlPath + "?preview=1";
        aPrev.target = "_blank";
        aPrev.textContent = "预览";
        acts.appendChild(aPrev);
      }
      const aDl = document.createElement("a");
      aDl.className = "btn btn-sm btn-primary";
      aDl.href = urlPath + "?download=1";
      aDl.setAttribute("download", e.name);
      aDl.textContent = "⬇ 下载";
      acts.appendChild(aDl);
    }

    if(CFG.enable_rename){
      const bRen = document.createElement("button");
      bRen.className = "btn btn-sm";
      bRen.textContent = "重命名";
      bRen.onclick = () => doRename(e.name);
      acts.appendChild(bRen);
    }
    if(CFG.enable_delete){
      const bDel = document.createElement("button");
      bDel.className = "btn btn-sm btn-danger";
      bDel.textContent = "删除";
      bDel.onclick = () => doDelete(e.name, e.is_dir);
      acts.appendChild(bDel);
    }

    tdA.appendChild(acts);
    tr.appendChild(tdA);
    tbody.appendChild(tr);
  });
}

// Streaming Direct-to-Disk Upload
let activeUploads = 0;
function startUploads(fileList){
  if(!CFG.enable_upload) return toast("服务器未开启上传功能");
  const files = Array.from(fileList || []);
  if(!files.length) return;
  const maxB = CFG.max_upload_size_mb > 0 ? CFG.max_upload_size_mb * 1024 * 1024 : 0;
  $("uploadPanel").classList.add("active");
  files.forEach(file => uploadOne(file, maxB));
}

function uploadOne(file, maxB){
  const item = document.createElement("div");
  item.className = "up-item";
  item.innerHTML = `
    <div class="up-row">
      <span class="up-name"></span>
      <span class="up-meta">准备上传...</span>
    </div>
    <div class="bar"><div class="bar-fill"></div></div>`;
  item.querySelector(".up-name").textContent = file.name + " (" + fmtBytes(file.size) + ")";
  const meta = item.querySelector(".up-meta");
  const fill = item.querySelector(".bar-fill");
  $("uploadList").prepend(item);

  if(maxB > 0 && file.size > maxB){
    meta.textContent = `❌ 超过大小限制 (${CFG.max_upload_size_mb} MB)`;
    fill.classList.add("err");
    fill.style.width = "100%";
    item.dataset.done = "1";
    return;
  }

  const xhr = new XMLHttpRequest();
  const url = `/__api/upload?dir=${encodeURIComponent(DATA.rel_dir || "")}&filename=${encodeURIComponent(file.name)}`;
  xhr.open("POST", url, true);
  xhr.setRequestHeader("Content-Type", "application/octet-stream");

  const startTs = performance.now();
  let lastTs = startTs, lastLoaded = 0;
  activeUploads++;
  updateUploadSummary();

  const cancelBtn = document.createElement("button");
  cancelBtn.className = "btn btn-sm btn-danger";
  cancelBtn.style.marginLeft = "8px";
  cancelBtn.textContent = "取消";
  cancelBtn.onclick = () => xhr.abort();
  item.querySelector(".up-row").appendChild(cancelBtn);

  xhr.upload.onprogress = ev => {
    if(!ev.lengthComputable) return;
    const now = performance.now();
    const dt = Math.max(0.05, (now - lastTs) / 1000);
    const spd = (ev.loaded - lastLoaded) / dt;
    if(now - lastTs > 200){ lastTs = now; lastLoaded = ev.loaded; }
    const pct = Math.min(100, (ev.loaded * 100) / Math.max(1, ev.total));
    fill.style.width = pct.toFixed(1) + "%";
    meta.textContent = `${pct.toFixed(1)}% · ${fmtBytes(ev.loaded)}/${fmtBytes(ev.total)} · ${fmtBytes(spd)}/s`;
  };
  xhr.onload = () => {
    activeUploads = Math.max(0, activeUploads - 1);
    cancelBtn.remove();
    item.dataset.done = "1";
    let resp = {};
    try{ resp = JSON.parse(xhr.responseText); }catch(_){}
    if(xhr.status >= 200 && xhr.status < 300 && resp.ok){
      const dur = Math.max(0.01, (performance.now() - startTs) / 1000);
      fill.style.width = "100%";
      fill.classList.add("done");
      meta.textContent = `✅ 完成 (${resp.saved_name || file.name}) · 均速 ${fmtBytes(file.size / dur)}/s`;
      toast("上传成功: " + (resp.saved_name || file.name));
      if(activeUploads === 0) setTimeout(() => location.reload(), 650);
    }else{
      fill.style.width = "100%";
      fill.classList.add("err");
      meta.textContent = `❌ 失败 (${xhr.status}): ${resp.error || xhr.statusText}`;
    }
    updateUploadSummary();
  };
  xhr.onerror = () => {
    activeUploads = Math.max(0, activeUploads - 1);
    cancelBtn.remove();
    item.dataset.done = "1";
    fill.classList.add("err");
    meta.textContent = "❌ 网络传输中断";
    updateUploadSummary();
  };
  xhr.onabort = () => {
    activeUploads = Math.max(0, activeUploads - 1);
    cancelBtn.remove();
    item.dataset.done = "1";
    fill.classList.add("err");
    meta.textContent = "⚠ 已取消";
    updateUploadSummary();
  };
  xhr.send(file);
}

function updateUploadSummary(){
  $("uploadSummary").textContent = activeUploads > 0
    ? `正在直写磁盘上传 (${activeUploads} 个进行中)...`
    : "上传队列";
}

async function doMkdir(){
  const name = prompt("请输入新文件夹名称:");
  if(!name || !name.trim()) return;
  const r = await fetch(`/__api/mkdir?dir=${encodeURIComponent(DATA.rel_dir||"")}&name=${encodeURIComponent(name.trim())}`, {method:"POST"});
  const j = await r.json().catch(() => ({}));
  if(r.ok && j.ok){ toast("创建成功"); location.reload(); }
  else toast("创建失败: " + (j.error || r.status));
}
async function doDelete(name, isDir){
  if(!confirm(`确认删除${isDir ? "空文件夹" : "文件"} "${name}" 吗？此操作不可恢复！`)) return;
  const r = await fetch(`/__api/delete?dir=${encodeURIComponent(DATA.rel_dir||"")}&name=${encodeURIComponent(name)}`, {method:"POST"});
  const j = await r.json().catch(() => ({}));
  if(r.ok && j.ok){ toast("已删除"); location.reload(); }
  else toast("删除失败: " + (j.error || r.status));
}
async function doRename(oldName){
  const newName = prompt("请输入新名称:", oldName);
  if(!newName || newName.trim() === oldName) return;
  const r = await fetch(`/__api/rename?dir=${encodeURIComponent(DATA.rel_dir||"")}&old=${encodeURIComponent(oldName)}&new=${encodeURIComponent(newName.trim())}`, {method:"POST"});
  const j = await r.json().catch(() => ({}));
  if(r.ok && j.ok){ toast("重命名成功"); location.reload(); }
  else toast("重命名失败: " + (j.error || r.status));
}

$("btnUpload").onclick = () => $("fileInput").click();
$("fileInput").onchange = e => { startUploads(e.target.files); e.target.value = ""; };
$("btnMkdir").onclick = doMkdir;
$("btnRefresh").onclick = () => location.reload();
$("btnClearDone").onclick = () => {
  document.querySelectorAll(".up-item[data-done='1']").forEach(el => el.remove());
  if(!$("uploadList").children.length) $("uploadPanel").classList.remove("active");
};
$("btnTheme").onclick = () => {
  const cur = document.documentElement.getAttribute("data-theme");
  const next = cur === "dark" ? "light" : "dark";
  document.documentElement.setAttribute("data-theme", next);
  localStorage.setItem("lanshare_theme", next);
};
$("searchInput").oninput = e => { searchQuery = e.target.value; renderList(); };
$("sortBy").onchange = e => { currentSortBy = e.target.value; renderList(); };
$("sortOrder").onchange = e => { currentSortOrder = e.target.value; renderList(); };

if(CFG.enable_upload && CFG.enable_drag_upload){
  let dragDepth = 0;
  window.addEventListener("dragenter", e => { e.preventDefault(); dragDepth++; $("dropOverlay").classList.add("show"); });
  window.addEventListener("dragover", e => { e.preventDefault(); });
  window.addEventListener("dragleave", e => { e.preventDefault(); dragDepth--; if(dragDepth <= 0){ dragDepth = 0; $("dropOverlay").classList.remove("show"); } });
  window.addEventListener("drop", e => {
    e.preventDefault(); dragDepth = 0; $("dropOverlay").classList.remove("show");
    if(e.dataTransfer && e.dataTransfer.files && e.dataTransfer.files.length) startUploads(e.dataTransfer.files);
  });
}

initUI();
</script>
</body>
</html>
"""


# ==============================================================================
#  HTTP/1.1 Connection Handler (Direct-to-Disk Streaming + Range + Keep-Alive)
# ==============================================================================

class BufferedSocketReader:
    """Low-level buffered TCP reader so header bytes and body streaming never lose data."""
    def __init__(self, sock: socket.socket) -> None:
        self.sock = sock
        self.buf = bytearray()

    def read_until(self, delimiter: bytes, max_bytes: int = 65536) -> Optional[bytes]:
        while True:
            idx = self.buf.find(delimiter)
            if idx != -1:
                end = idx + len(delimiter)
                out = bytes(self.buf[:end])
                del self.buf[:end]
                return out
            if len(self.buf) > max_bytes:
                raise ValueError("HTTP header too large")
            chunk = self.sock.recv(8192)
            if not chunk:
                return None
            self.buf.extend(chunk)

    def read_chunk(self, max_len: int) -> bytes:
        if self.buf:
            take = min(max_len, len(self.buf))
            out = bytes(self.buf[:take])
            del self.buf[:take]
            return out
        return self.sock.recv(max_len)


class LanShareServer:
    def __init__(self, cfg: Config, cli_config_path: Optional[str] = None) -> None:
        self.cfg = cfg
        self.cli_config_path = cli_config_path
        self.stats = StatsManager(cfg)
        self.stop_event = threading.Event()
        self.listeners: List[socket.socket] = []
        self.self_exec_path = os.path.abspath(
            sys.executable if getattr(sys, "frozen", False) else __file__
        )
        self._cfg_lock = threading.RLock()

    def get_cfg(self) -> Config:
        with self._cfg_lock:
            return self.cfg

    def reload_config(self) -> str:
        new_cfg = load_config(self.cli_config_path)
        with self._cfg_lock:
            # Preserve bound network listening fields since sockets are already open
            new_cfg.enable_ipv4 = self.cfg.enable_ipv4
            new_cfg.enable_ipv6 = self.cfg.enable_ipv6
            new_cfg.bind_ipv4 = self.cfg.bind_ipv4
            new_cfg.bind_ipv6 = self.cfg.bind_ipv6
            new_cfg.port = self.cfg.port
            new_cfg.ipv4_port = self.cfg.ipv4_port
            new_cfg.ipv6_port = self.cfg.ipv6_port
            self.cfg = new_cfg
            self.stats.update_config(new_cfg)
        if new_cfg.config_loaded:
            msg = f"配置已热重载: {CONFIG_FILENAME} ({new_cfg.config_loaded_keys} 项)"
        else:
            msg = f"未检测到 {CONFIG_FILENAME}，保持默认配置（未创建文件）"
        self.stats.log("INFO", msg)
        return msg

    def start(self) -> bool:
        cfg = self.get_cfg()
        root_abs = cfg.resolved_root_dir()
        if not os.path.isdir(root_abs):
            self.stats.log("ERROR", f"共享根目录不存在: {root_abs}")
            return False

        v4_ips, v6_ips = detect_local_ips()
        bound_any = False

        # Bind IPv4 listener
        if cfg.enable_ipv4:
            p4 = cfg.effective_ipv4_port()
            try:
                s4 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                if cfg.reuse_addr:
                    s4.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                s4.bind((cfg.bind_ipv4, p4))
                s4.listen(cfg.listen_backlog)
                s4.settimeout(0.5)
                self.listeners.append(s4)
                self.stats.ipv4_status = f"LISTENING {cfg.bind_ipv4}:{p4}"
                if cfg.bind_ipv4 in ("0.0.0.0", ""):
                    self.stats.ipv4_urls = [f"http://{ip}:{p4}/" for ip in v4_ips]
                else:
                    self.stats.ipv4_urls = [f"http://{cfg.bind_ipv4}:{p4}/"]
                threading.Thread(target=self._accept_loop, args=(s4, "IPv4"), daemon=True).start()
                bound_any = True
                self.stats.log("INFO", f"IPv4 监听成功: {cfg.bind_ipv4}:{p4}")
            except OSError as e:
                self.stats.ipv4_status = f"ERROR: {e}"
                self.stats.log("ERROR", f"IPv4 绑定失败 ({cfg.bind_ipv4}:{p4}): {e}")
        else:
            self.stats.ipv4_status = "DISABLED"

        # Bind IPv6 listener (IPV6_V6ONLY = 1 so IPv4 & IPv6 bind cleanly side-by-side)
        if cfg.enable_ipv6:
            p6 = cfg.effective_ipv6_port()
            try:
                s6 = socket.socket(socket.AF_INET6, socket.SOCK_STREAM)
                if cfg.reuse_addr:
                    s6.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                try:
                    s6.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1)
                except OSError:
                    pass
                s6.bind((cfg.bind_ipv6, p6))
                s6.listen(cfg.listen_backlog)
                s6.settimeout(0.5)
                self.listeners.append(s6)
                self.stats.ipv6_status = f"LISTENING [{cfg.bind_ipv6}]:{p6}"
                if cfg.bind_ipv6 in ("::", ""):
                    self.stats.ipv6_urls = [f"http://[{ip}]:{p6}/" for ip in v6_ips]
                else:
                    self.stats.ipv6_urls = [f"http://[{cfg.bind_ipv6}]:{p6}/"]
                threading.Thread(target=self._accept_loop, args=(s6, "IPv6"), daemon=True).start()
                bound_any = True
                self.stats.log("INFO", f"IPv6 监听成功: [{cfg.bind_ipv6}]:{p6}")
            except OSError as e:
                self.stats.ipv6_status = f"ERROR: {e}"
                self.stats.log("WARN", f"IPv6 绑定失败 ([{cfg.bind_ipv6}]:{p6}): {e}")
        else:
            self.stats.ipv6_status = "DISABLED"

        if not bound_any:
            self.stats.log("ERROR", "IPv4 与 IPv6 均未能成功监听，服务无法启动")
            return False

        if cfg.config_loaded:
            self.stats.log("INFO", f"已加载配置文件: {CONFIG_FILENAME} ({cfg.config_loaded_keys} 项)")
            for w in cfg.config_warnings:
                self.stats.log("WARN", f"配置警告: {w}")
        else:
            self.stats.log("INFO", f"未找到 {CONFIG_FILENAME}，使用默认配置（未创建配置文件）")

        if cfg.open_browser_on_start:
            url = self.primary_local_url()
            if url:
                threading.Thread(target=lambda: webbrowser.open(url), daemon=True).start()

        return True

    def primary_local_url(self) -> str:
        cfg = self.get_cfg()
        if self.stats.ipv4_urls:
            return f"http://127.0.0.1:{cfg.effective_ipv4_port()}/"
        if self.stats.ipv6_urls:
            return f"http://[::1]:{cfg.effective_ipv6_port()}/"
        return ""

    def stop(self) -> None:
        self.stop_event.set()
        for s in self.listeners:
            try:
                s.close()
            except OSError:
                pass
        self.listeners.clear()

    def _accept_loop(self, listener: socket.socket, proto: str) -> None:
        while not self.stop_event.is_set():
            try:
                conn, addr = listener.accept()
            except socket.timeout:
                continue
            except OSError:
                if self.stop_event.is_set():
                    break
                continue

            client_ip = normalize_ip(addr[0])
            cfg = self.get_cfg()

            # Apply socket tuning
            try:
                if cfg.tcp_nodelay:
                    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                if cfg.socket_send_buf_kb > 0:
                    conn.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, cfg.socket_send_buf_kb * 1024)
                if cfg.socket_recv_buf_kb > 0:
                    conn.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, cfg.socket_recv_buf_kb * 1024)
                conn.settimeout(cfg.socket_timeout_sec)
            except OSError:
                pass

            # Check IP filter immediately
            if not check_ip_allowed(client_ip, cfg):
                self.stats.record_request(client_ip, "-", "-", 403)
                self.stats.log("WARN", f"IP 访问被拒绝 ({cfg.ip_filter_mode})", client_ip, "-", 403)
                try:
                    self._send_simple(conn, 403, "Forbidden", "IP Access Denied", cfg, keep_alive=False)
                except Exception:
                    pass
                conn.close()
                continue

            # Connection limit check
            ok, reason = self.stats.try_acquire_connection(client_ip)
            if not ok:
                self.stats.log("WARN", reason, client_ip, "-", 503)
                try:
                    self._send_simple(conn, 503, "Service Unavailable", reason, cfg, keep_alive=False)
                except Exception:
                    pass
                conn.close()
                continue

            threading.Thread(
                target=self._handle_connection,
                args=(conn, client_ip),
                daemon=True,
            ).start()

    def _handle_connection(self, conn: socket.socket, client_ip: str) -> None:
        reader = BufferedSocketReader(conn)
        first_req = True
        try:
            while not self.stop_event.is_set():
                cfg = self.get_cfg()
                conn.settimeout(cfg.socket_timeout_sec if first_req else cfg.keep_alive_timeout_sec)
                first_req = False

                try:
                    header_raw = reader.read_until(b"\r\n\r\n", max_bytes=65536)
                except socket.timeout:
                    break
                except ValueError:
                    self._send_simple(conn, 431, "Request Header Fields Too Large", "Header Too Large", cfg, False)
                    break
                except OSError:
                    break

                if not header_raw:
                    break

                conn.settimeout(cfg.socket_timeout_sec)
                header_text = header_raw[:-4].decode("iso-8859-1", errors="replace")
                lines = header_text.split("\r\n")
                if not lines or not lines[0].strip():
                    break

                req_parts = lines[0].split(" ")
                if len(req_parts) < 2:
                    self._send_simple(conn, 400, "Bad Request", "Invalid HTTP request line", cfg, False)
                    break

                method = req_parts[0].upper()
                raw_target = req_parts[1]
                http_ver = req_parts[2] if len(req_parts) >= 3 else "HTTP/1.1"

                headers: Dict[str, str] = {}
                for hl in lines[1:]:
                    if ":" in hl:
                        k, v = hl.split(":", 1)
                        headers[k.strip().lower()] = v.strip()

                conn_hdr = headers.get("connection", "").lower()
                want_ka = cfg.keep_alive and (
                    (http_ver == "HTTP/1.1" and "close" not in conn_hdr)
                    or (http_ver == "HTTP/1.0" and "keep-alive" in conn_hdr)
                )

                keep_going = self._dispatch_request(conn, reader, client_ip, method, raw_target, headers, want_ka)
                if not keep_going or not want_ka:
                    if not keep_going:
                        self._graceful_drain_close(conn)
                    break
        except Exception as e:
            self.stats.log("DEBUG", f"连接处理异常: {e}", client_ip)
        finally:
            try:
                conn.close()
            except OSError:
                pass
            self.stats.release_connection(client_ip)

    def _graceful_drain_close(self, conn: socket.socket) -> None:
        """Send FIN and briefly drain unread request body to prevent TCP RST hiding 4xx JSON errors."""
        try:
            conn.shutdown(socket.SHUT_WR)
            conn.settimeout(0.35)
            deadline = time.monotonic() + 0.8
            drained = 0
            while time.monotonic() < deadline and drained < 4 * 1024 * 1024:
                data = conn.recv(16384)
                if not data:
                    break
                drained += len(data)
        except OSError:
            pass

    def _base_headers(self, cfg: Config, keep_alive: bool) -> List[Tuple[str, str]]:
        hdrs: List[Tuple[str, str]] = [
            ("Server", f"LANFileShare/{APP_VERSION} ({ENGINE_NAME})"),
            ("Date", email.utils.formatdate(usegmt=True)),
            ("Connection", "keep-alive" if keep_alive else "close"),
        ]
        if keep_alive:
            hdrs.append(("Keep-Alive", f"timeout={cfg.keep_alive_timeout_sec}"))
        if cfg.enable_cors:
            hdrs.append(("Access-Control-Allow-Origin", cfg.cors_allow_origin))
            hdrs.append(("Access-Control-Allow-Methods", "GET, HEAD, POST, OPTIONS"))
            hdrs.append(("Access-Control-Allow-Headers", "Content-Type, Authorization, Range"))
        if cfg.send_security_headers:
            hdrs.append(("X-Content-Type-Options", "nosniff"))
            hdrs.append(("Referrer-Policy", "same-origin"))
        return hdrs

    def _send_headers(self, conn: socket.socket, status: int, reason: str, extra: List[Tuple[str, str]], cfg: Config, keep_alive: bool) -> None:
        all_hdrs = self._base_headers(cfg, keep_alive) + extra
        lines = [f"HTTP/1.1 {status} {reason}"]
        for k, v in all_hdrs:
            lines.append(f"{k}: {v}")
        lines.append("")
        lines.append("")
        conn.sendall("\r\n".join(lines).encode("iso-8859-1", errors="replace"))

    def _send_simple(self, conn: socket.socket, status: int, reason: str, body: str, cfg: Config, keep_alive: bool, content_type: str = "text/plain; charset=utf-8", extra_hdrs: Optional[List[Tuple[str, str]]] = None) -> None:
        data = body.encode("utf-8")
        hdrs = [("Content-Type", content_type), ("Content-Length", str(len(data)))]
        if extra_hdrs:
            hdrs.extend(extra_hdrs)
        self._send_headers(conn, status, reason, hdrs, cfg, keep_alive)
        if data:
            conn.sendall(data)

    def _send_json(self, conn: socket.socket, status: int, obj: Dict[str, Any], cfg: Config, keep_alive: bool) -> None:
        reason = {200: "OK", 201: "Created", 400: "Bad Request", 401: "Unauthorized", 403: "Forbidden",
                  404: "Not Found", 409: "Conflict", 413: "Payload Too Large", 500: "Internal Server Error",
                  507: "Insufficient Storage"}.get(status, "OK")
        body = json.dumps(obj, ensure_ascii=False)
        self._send_simple(conn, status, reason, body, cfg, keep_alive, "application/json; charset=utf-8")

    def _dispatch_request(
        self,
        conn: socket.socket,
        reader: BufferedSocketReader,
        client_ip: str,
        method: str,
        raw_target: str,
        headers: Dict[str, str],
        keep_alive: bool,
    ) -> bool:
        cfg = self.get_cfg()
        ua = headers.get("user-agent", "")
        parsed = urllib.parse.urlsplit(raw_target)
        url_path = urllib.parse.unquote(parsed.path)
        query = urllib.parse.parse_qs(parsed.query, keep_blank_values=True)

        # CORS Preflight
        if method == "OPTIONS":
            self.stats.record_request(client_ip, method, url_path, 204, ua)
            self._send_headers(conn, 204, "No Content", [("Content-Length", "0")], cfg, keep_alive)
            return keep_alive

        is_write = method in ("POST", "PUT", "DELETE")
        if not check_basic_auth(headers, cfg, is_write):
            self.stats.record_request(client_ip, method, url_path, 401, ua)
            self.stats.log("WARN", f"身份认证失败: {url_path}", client_ip, method, 401)
            self._send_simple(
                conn, 401, "Unauthorized", "Authentication Required", cfg, False,
                extra_hdrs=[("WWW-Authenticate", 'Basic realm="LAN File Share", charset="UTF-8"')],
            )
            return False

        if url_path == "/__api/health":
            self.stats.record_request(client_ip, method, url_path, 200, ua)
            self._send_json(conn, 200, {"ok": True, "engine": ENGINE_NAME, "version": APP_VERSION}, cfg, keep_alive)
            return keep_alive

        if method == "POST" and url_path == "/__api/upload":
            return self._handle_raw_upload(conn, reader, client_ip, query, headers, cfg, ua)

        if method == "POST" and (url_path == "/__api/upload-multipart" or "multipart/form-data" in headers.get("content-type", "").lower()):
            return self._handle_multipart_upload(conn, reader, client_ip, url_path, query, headers, cfg, ua)

        if method == "POST" and url_path == "/__api/mkdir":
            self._handle_mkdir(conn, client_ip, query, cfg, ua, keep_alive)
            return keep_alive

        if method == "POST" and url_path == "/__api/delete":
            self._handle_delete(conn, client_ip, query, cfg, ua, keep_alive)
            return keep_alive

        if method == "POST" and url_path == "/__api/rename":
            self._handle_rename(conn, client_ip, query, cfg, ua, keep_alive)
            return keep_alive

        if method in ("GET", "HEAD"):
            return self._handle_get_or_head(conn, client_ip, method, url_path, query, headers, cfg, ua, keep_alive)

        self.stats.record_request(client_ip, method, url_path, 405, ua)
        self._send_simple(conn, 405, "Method Not Allowed", "Method Not Allowed", cfg, keep_alive)
        return keep_alive

    # ---------- GET / HEAD (Directory Listing & File Download) ----------

    def _handle_get_or_head(
        self,
        conn: socket.socket,
        client_ip: str,
        method: str,
        url_path: str,
        query: Dict[str, List[str]],
        headers: Dict[str, str],
        cfg: Config,
        ua: str,
        keep_alive: bool,
    ) -> bool:
        root_abs = cfg.resolved_root_dir()
        rel = url_path.lstrip("/")
        full_path = resolve_safe_path(root_abs, rel, cfg)
        if full_path is None:
            self.stats.record_request(client_ip, method, url_path, 403, ua)
            self.stats.log("WARN", f"拒绝非法路径访问: {url_path}", client_ip, method, 403)
            self._send_simple(conn, 403, "Forbidden", "Forbidden Path", cfg, keep_alive)
            return keep_alive

        if not os.path.exists(full_path):
            self.stats.record_request(client_ip, method, url_path, 404, ua)
            self.stats.log("INFO", f"未找到资源: {url_path}", client_ip, method, 404)
            self._send_simple(conn, 404, "Not Found", "404 Not Found", cfg, keep_alive)
            return keep_alive

        # Hide protected files even on direct URL request!
        if os.path.normcase(full_path) != os.path.normcase(root_abs):
            if should_hide_entry(os.path.basename(full_path), full_path, cfg, self.self_exec_path):
                self.stats.record_request(client_ip, method, url_path, 403, ua)
                self.stats.log("WARN", f"阻止访问受隐藏保护的文件: {url_path}", client_ip, method, 403)
                self._send_simple(conn, 403, "Forbidden", "Access Denied", cfg, keep_alive)
                return keep_alive

        if os.path.isdir(full_path):
            if os.path.normcase(full_path) != os.path.normcase(root_abs) and not cfg.allow_subdirectories:
                self.stats.record_request(client_ip, method, url_path, 403, ua)
                self._send_simple(conn, 403, "Forbidden", "Subdirectories Disabled", cfg, keep_alive)
                return keep_alive
            if not url_path.endswith("/"):
                loc = urllib.parse.quote(url_path + "/", safe="/")
                self.stats.record_request(client_ip, method, url_path, 301, ua)
                self._send_headers(conn, 301, "Moved Permanently", [("Location", loc), ("Content-Length", "0")], cfg, keep_alive)
                return keep_alive
            return self._serve_directory(conn, client_ip, method, full_path, rel.strip("/"), cfg, ua, keep_alive)

        # File download
        if not cfg.enable_download:
            self.stats.record_request(client_ip, method, url_path, 403, ua)
            self.stats.log("WARN", f"下载功能已禁用: {url_path}", client_ip, method, 403)
            self._send_simple(conn, 403, "Forbidden", "Download Disabled", cfg, keep_alive)
            return keep_alive

        return self._serve_file(conn, client_ip, method, full_path, url_path, query, headers, cfg, ua, keep_alive)

    def _serve_directory(
        self,
        conn: socket.socket,
        client_ip: str,
        method: str,
        full_dir: str,
        rel_dir: str,
        cfg: Config,
        ua: str,
        keep_alive: bool,
    ) -> bool:
        items: List[Dict[str, Any]] = []
        try:
            with os.scandir(full_dir) as it:
                for entry in it:
                    name = entry.name
                    epath = entry.path
                    if not cfg.follow_symlinks and entry.is_symlink():
                        continue
                    if should_hide_entry(name, epath, cfg, self.self_exec_path):
                        continue
                    try:
                        st = entry.stat(follow_symlinks=cfg.follow_symlinks)
                    except OSError:
                        continue
                    is_dir = stat.S_ISDIR(st.st_mode)
                    if is_dir and not cfg.allow_subdirectories:
                        continue
                    ext = "" if is_dir else os.path.splitext(name)[1].lower()
                    item_cnt = -1
                    if is_dir and cfg.calculate_folder_count:
                        try:
                            item_cnt = sum(1 for _ in os.scandir(epath))
                        except OSError:
                            item_cnt = -1
                    try:
                        mtime_str = datetime.datetime.fromtimestamp(st.st_mtime).strftime(cfg.date_time_format)
                    except Exception:
                        mtime_str = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(st.st_mtime))
                    items.append({
                        "name": name,
                        "is_dir": is_dir,
                        "size": 0 if is_dir else st.st_size,
                        "mtime_ts": int(st.st_mtime),
                        "mtime_str": mtime_str,
                        "ext": ext,
                        "previewable": (not is_dir) and (ext in PREVIEWABLE_EXTS),
                        "item_count": item_cnt,
                    })
        except OSError as e:
            self.stats.record_request(client_ip, method, "/" + rel_dir, 500, ua)
            self._send_simple(conn, 500, "Internal Server Error", f"读取目录失败: {e}", cfg, keep_alive)
            return keep_alive

        payload = {
            "app_name": APP_NAME,
            "engine": ENGINE_NAME,
            "rel_dir": rel_dir,
            "entries": items,
            "cfg": {
                "allow_subdirectories": cfg.allow_subdirectories,
                "folders_first": cfg.folders_first,
                "default_sort_by": cfg.default_sort_by,
                "default_sort_order": cfg.default_sort_order,
                "enable_download": cfg.enable_download,
                "enable_upload": cfg.enable_upload,
                "enable_multi_upload": cfg.enable_multi_upload,
                "enable_drag_upload": cfg.enable_drag_upload,
                "force_download": cfg.force_download,
                "enable_mkdir": cfg.enable_mkdir,
                "enable_delete": cfg.enable_delete,
                "enable_rename": cfg.enable_rename,
                "enable_search": cfg.enable_search,
                "enable_preview_links": cfg.enable_preview_links,
                "max_upload_size_mb": cfg.max_upload_size_mb,
                "show_server_info": cfg.show_server_info,
                "show_file_size": cfg.show_file_size,
                "show_file_mtime": cfg.show_file_mtime,
                "show_file_ext_badge": cfg.show_file_ext_badge,
                "page_footer": cfg.page_footer,
            },
        }
        # Escape </script> safely inside inline script tag
        init_json = json.dumps(payload, ensure_ascii=False).replace("</", "<\\/")
        title_esc = html.escape(cfg.web_title)
        page_html = (
            WEB_HTML_TEMPLATE
            .replace("__THEME__", cfg.web_theme)
            .replace("__PAGE_TITLE__", title_esc)
            .replace("__INIT_JSON__", init_json)
        )
        body = page_html.encode("utf-8")
        self.stats.record_request(client_ip, method, "/" + rel_dir, 200, ua)
        self.stats.log("INFO", f"浏览目录 /{(rel_dir + '/') if rel_dir else ''} ({len(items)} 项)", client_ip, method, 200)
        hdrs = [
            ("Content-Type", "text/html; charset=utf-8"),
            ("Content-Length", str(len(body))),
            ("Cache-Control", "no-store"),
        ]
        self._send_headers(conn, 200, "OK", hdrs, cfg, keep_alive)
        if method != "HEAD":
            conn.sendall(body)
        return keep_alive

    def _serve_file(
        self,
        conn: socket.socket,
        client_ip: str,
        method: str,
        full_path: str,
        url_path: str,
        query: Dict[str, List[str]],
        headers: Dict[str, str],
        cfg: Config,
        ua: str,
        keep_alive: bool,
    ) -> bool:
        try:
            st = os.stat(full_path)
            file_size = st.st_size
            mtime = int(st.st_mtime)
        except OSError:
            self.stats.record_request(client_ip, method, url_path, 404, ua)
            self._send_simple(conn, 404, "Not Found", "Not Found", cfg, keep_alive)
            return keep_alive

        etag = f'"{file_size:x}-{mtime:x}"'
        last_mod = email.utils.formatdate(mtime, usegmt=True)
        cache_hdr = f"public, max-age={cfg.cache_control_max_age}" if cfg.cache_control_max_age > 0 else "no-cache"

        # 304 Not Modified check
        if cfg.enable_etag and "range" not in headers:
            inm = headers.get("if-none-match", "").strip()
            if inm and (inm == etag or inm == "*"):
                self.stats.record_request(client_ip, method, url_path, 304, ua)
                self._send_headers(conn, 304, "Not Modified", [("ETag", etag), ("Last-Modified", last_mod), ("Cache-Control", cache_hdr)], cfg, keep_alive)
                return keep_alive

        # Range request parsing
        start = 0
        end = file_size - 1
        status = 200
        reason = "OK"
        range_hdr = headers.get("range", "")
        if cfg.enable_range_requests and range_hdr.lower().startswith("bytes=") and file_size > 0:
            spec = range_hdr[6:].split(",", 1)[0].strip()
            if "-" in spec:
                s_part, e_part = spec.split("-", 1)
                try:
                    if s_part == "":
                        suffix = int(e_part)
                        if suffix <= 0:
                            raise ValueError()
                        start = max(0, file_size - suffix)
                        end = file_size - 1
                    else:
                        start = int(s_part)
                        end = int(e_part) if e_part else file_size - 1
                    if start < 0 or start >= file_size or end < start:
                        self.stats.record_request(client_ip, method, url_path, 416, ua)
                        self._send_headers(conn, 416, "Range Not Satisfiable", [("Content-Range", f"bytes */{file_size}"), ("Content-Length", "0")], cfg, keep_alive)
                        return keep_alive
                    end = min(end, file_size - 1)
                    status = 206
                    reason = "Partial Content"
                except ValueError:
                    start, end, status, reason = 0, file_size - 1, 200, "OK"

        content_len = (end - start + 1) if file_size > 0 else 0
        filename = os.path.basename(full_path)
        want_download = cfg.force_download or ("download" in query and query["download"][0] == "1")
        if "preview" in query and query["preview"][0] == "1" and not cfg.force_download:
            want_download = False

        hdrs = [
            ("Content-Type", guess_mime_type(full_path)),
            ("Content-Length", str(content_len)),
            ("Content-Disposition", make_content_disposition(filename, want_download)),
            ("Cache-Control", cache_hdr),
        ]
        if cfg.enable_etag:
            hdrs.append(("ETag", etag))
            hdrs.append(("Last-Modified", last_mod))
        if cfg.enable_range_requests:
            hdrs.append(("Accept-Ranges", "bytes"))
        if status == 206:
            hdrs.append(("Content-Range", f"bytes {start}-{end}/{file_size}"))

        self.stats.record_request(client_ip, method, url_path, status, ua)
        self._send_headers(conn, status, reason, hdrs, cfg, keep_alive)
        if method == "HEAD" or content_len == 0:
            return keep_alive

        tid = self.stats.start_transfer("DOWN", client_ip, filename, url_path, content_len)
        self.stats.log("INFO", f"开始下载 {filename} ({format_bytes(content_len)})", client_ip, method, status)

        chunk_size = cfg.io_chunk_bytes()
        remaining = content_len
        sent_total = 0
        conn_start = time.monotonic()
        ok = True
        try:
            with open(full_path, "rb") as f:
                if start > 0:
                    f.seek(start)
                while remaining > 0 and not self.stop_event.is_set():
                    cur_cfg = self.get_cfg()
                    eff_chunk = chunk_size
                    lim_k = min(x for x in (cur_cfg.download_speed_limit_kbps, cur_cfg.total_download_limit_kbps) if x > 0) if (cur_cfg.download_speed_limit_kbps > 0 or cur_cfg.total_download_limit_kbps > 0) else 0
                    if lim_k > 0:
                        eff_chunk = min(eff_chunk, max(4096, (lim_k * 1024) // 10))
                    to_read = min(eff_chunk, remaining)
                    data = f.read(to_read)
                    if not data:
                        break
                    conn.sendall(data)
                    n = len(data)
                    remaining -= n
                    sent_total += n
                    self.stats.add_transfer_bytes(tid, n)

                    # Global & per-connection rate limit
                    if cur_cfg.total_download_limit_kbps > 0:
                        self.stats.down_limiter.consume(n, cur_cfg.total_download_limit_kbps, self.stop_event)
                    if cur_cfg.download_speed_limit_kbps > 0:
                        target_sec = sent_total / (cur_cfg.download_speed_limit_kbps * 1024.0)
                        while not self.stop_event.is_set():
                            rem_sleep = target_sec - (time.monotonic() - conn_start)
                            if rem_sleep <= 0.003:
                                break
                            time.sleep(min(rem_sleep, 0.05))
        except OSError:
            ok = False
        finally:
            rec = self.stats.finish_transfer(tid, "DONE" if (ok and remaining == 0) else "ABORTED")
            if rec:
                spd = format_speed(rec.avg_speed(rec.end_mono))
                if rec.status == "DONE":
                    self.stats.log("INFO", f"下载完成 {filename} ({format_bytes(rec.transferred_bytes)}, 均速 {spd})", client_ip, method, status)
                else:
                    self.stats.log("WARN", f"下载中断 {filename} ({format_bytes(rec.transferred_bytes)}/{format_bytes(content_len)})", client_ip, method, status)
        return ok and keep_alive

    # ---------- Direct-to-Disk Raw Streaming Upload ----------

    def _validate_upload_target(
        self,
        rel_dir: str,
        raw_filename: str,
        content_len: Optional[int],
        cfg: Config,
    ) -> Tuple[Optional[str], str, Optional[str], int]:
        """Validate upload permissions, destination path, extension, size, disk space.
        Returns (dest_dir, clean_filename, error_msg, http_status)."""
        if not cfg.enable_upload:
            return None, "", "服务器未启用上传功能", 403

        clean_name = sanitize_filename(raw_filename, cfg.sanitize_filename)
        if not clean_name:
            return None, "", "无效的文件名", 400

        ext_ok, ext_err = check_extension_allowed(clean_name, cfg)
        if not ext_ok:
            return None, clean_name, ext_err, 403

        if content_len is not None and cfg.max_upload_size_mb > 0:
            limit_b = cfg.max_upload_size_mb * 1024 * 1024
            if content_len > limit_b:
                return None, clean_name, f"文件大小超过限制 ({cfg.max_upload_size_mb} MB)", 413

        root_abs = cfg.resolved_root_dir()
        target_rel = cfg.upload_dir.strip("/") if cfg.upload_dir.strip() else rel_dir.strip("/")
        dest_dir = resolve_safe_path(root_abs, target_rel, cfg)
        if dest_dir is None:
            return None, clean_name, "非法上传目标目录", 403

        if cfg.upload_dir.strip() and not os.path.exists(dest_dir):
            try:
                os.makedirs(dest_dir, exist_ok=True)
            except OSError as e:
                return None, clean_name, f"无法创建上传目录: {e}", 500

        if not os.path.isdir(dest_dir):
            return None, clean_name, "上传目标目录不存在", 404

        if cfg.min_free_disk_mb > 0:
            try:
                free_b = shutil.disk_usage(dest_dir).free
                need_b = cfg.min_free_disk_mb * 1024 * 1024 + (content_len or 0)
                if free_b < need_b:
                    return None, clean_name, f"磁盘剩余空间不足 (剩余 {format_bytes(free_b)})", 507
            except OSError:
                pass

        return dest_dir, clean_name, None, 200

    def _handle_raw_upload(
        self,
        conn: socket.socket,
        reader: BufferedSocketReader,
        client_ip: str,
        query: Dict[str, List[str]],
        headers: Dict[str, str],
        cfg: Config,
        ua: str,
    ) -> bool:
        rel_dir = query.get("dir", [""])[0]
        raw_name = query.get("filename", [""])[0]
        cl_str = headers.get("content-length")
        if cl_str is None:
            self.stats.record_request(client_ip, "POST", "/__api/upload", 411, ua)
            self._send_json(conn, 411, {"ok": False, "error": "缺少 Content-Length"}, cfg, False)
            return False
        try:
            content_len = int(cl_str)
            if content_len < 0:
                raise ValueError()
        except ValueError:
            self.stats.record_request(client_ip, "POST", "/__api/upload", 400, ua)
            self._send_json(conn, 400, {"ok": False, "error": "无效的 Content-Length"}, cfg, False)
            return False

        dest_dir, clean_name, err, err_code = self._validate_upload_target(rel_dir, raw_name, content_len, cfg)
        if err or dest_dir is None:
            self.stats.record_request(client_ip, "POST", "/__api/upload", err_code, ua)
            self.stats.log("WARN", f"拒绝上传 {raw_name}: {err}", client_ip, "POST", err_code)
            self._send_json(conn, err_code, {"ok": False, "error": err}, cfg, False)
            return False

        final_path, final_name, conflict_err = pick_upload_destination(dest_dir, clean_name, cfg.upload_conflict_policy)
        if conflict_err or final_path is None:
            self.stats.record_request(client_ip, "POST", "/__api/upload", 409, ua)
            self.stats.log("WARN", conflict_err or "文件冲突", client_ip, "POST", 409)
            self._send_json(conn, 409, {"ok": False, "error": conflict_err}, cfg, False)
            return False

        write_path = (final_path + f".lanshare.{threading.get_ident()}.part") if cfg.upload_atomic_part_file else final_path

        # Acknowledge Expect: 100-continue if client asked
        if "100-continue" in headers.get("expect", "").lower():
            try:
                conn.sendall(b"HTTP/1.1 100 Continue\r\n\r\n")
            except OSError:
                return False

        tid = self.stats.start_transfer("UP", client_ip, final_name, rel_dir or "/", content_len)
        self.stats.log("INFO", f"开始上传 {final_name} ({format_bytes(content_len)}) -> 直写磁盘", client_ip, "POST", 200)

        chunk_size = cfg.io_chunk_bytes()
        flush_threshold = cfg.disk_flush_interval_kb * 1024 if cfg.disk_flush_interval_kb > 0 else 0
        remaining = content_len
        written = 0
        since_flush = 0
        t0 = time.monotonic()
        completed = False
        io_err = ""

        try:
            with open(write_path, "wb", buffering=chunk_size) as fp:
                while remaining > 0 and not self.stop_event.is_set():
                    cur_cfg = self.get_cfg()
                    eff_chunk = chunk_size
                    lim_k = min(x for x in (cur_cfg.upload_speed_limit_kbps, cur_cfg.total_upload_limit_kbps) if x > 0) if (cur_cfg.upload_speed_limit_kbps > 0 or cur_cfg.total_upload_limit_kbps > 0) else 0
                    if lim_k > 0:
                        eff_chunk = min(eff_chunk, max(4096, (lim_k * 1024) // 10))
                    chunk = reader.read_chunk(min(eff_chunk, remaining))
                    if not chunk:
                        io_err = "客户端在传输完成前断开连接"
                        break
                    fp.write(chunk)
                    n = len(chunk)
                    remaining -= n
                    written += n
                    since_flush += n
                    self.stats.add_transfer_bytes(tid, n)

                    if flush_threshold > 0 and since_flush >= flush_threshold:
                        fp.flush()
                        since_flush = 0

                    if cur_cfg.total_upload_limit_kbps > 0:
                        self.stats.up_limiter.consume(n, cur_cfg.total_upload_limit_kbps, self.stop_event)
                    if cur_cfg.upload_speed_limit_kbps > 0:
                        target_sec = written / (cur_cfg.upload_speed_limit_kbps * 1024.0)
                        while not self.stop_event.is_set():
                            rem_sleep = target_sec - (time.monotonic() - t0)
                            if rem_sleep <= 0.003:
                                break
                            time.sleep(min(rem_sleep, 0.05))
                fp.flush()
            if remaining == 0:
                if write_path != final_path:
                    os.replace(write_path, final_path)
                completed = True
        except OSError as e:
            io_err = f"磁盘写入错误: {e}"
        finally:
            if not completed and cfg.upload_delete_incomplete:
                try:
                    if os.path.exists(write_path):
                        os.remove(write_path)
                except OSError:
                    pass

        rec = self.stats.finish_transfer(tid, "DONE" if completed else "ABORTED")
        elapsed = max(0.001, time.monotonic() - t0)
        spd_bps = written / elapsed

        if completed:
            self.stats.record_request(client_ip, "POST", f"/__api/upload/{final_name}", 200, ua)
            self.stats.log("INFO", f"上传完成 {final_name} ({format_bytes(written)}, 均速 {format_speed(spd_bps)})", client_ip, "POST", 200)
            self._send_json(conn, 200, {
                "ok": True,
                "saved_name": final_name,
                "size": written,
                "elapsed_ms": int(elapsed * 1000),
                "speed_bps": int(spd_bps),
            }, cfg, False)
        else:
            self.stats.record_request(client_ip, "POST", f"/__api/upload/{final_name}", 500, ua)
            self.stats.log("WARN", f"上传中断 {final_name}: {io_err} ({format_bytes(written)}/{format_bytes(content_len)})", client_ip, "POST", 500)
            try:
                self._send_json(conn, 500, {"ok": False, "error": io_err or "上传未完成"}, cfg, False)
            except OSError:
                pass
        return False

    # ---------- Streaming Multipart/Form-Data Upload (Zero Full-File Buffering) ----------

    def _handle_multipart_upload(
        self,
        conn: socket.socket,
        reader: BufferedSocketReader,
        client_ip: str,
        url_path: str,
        query: Dict[str, List[str]],
        headers: Dict[str, str],
        cfg: Config,
        ua: str,
    ) -> bool:
        if not cfg.enable_upload:
            self.stats.record_request(client_ip, "POST", url_path, 403, ua)
            self._send_json(conn, 403, {"ok": False, "error": "上传功能未启用"}, cfg, False)
            return False

        ct = headers.get("content-type", "")
        m = re.search(r'boundary=([^;\s]+)', ct, re.IGNORECASE)
        cl_str = headers.get("content-length")
        if not m or cl_str is None:
            self.stats.record_request(client_ip, "POST", url_path, 400, ua)
            self._send_json(conn, 400, {"ok": False, "error": "缺少 multipart boundary 或 Content-Length"}, cfg, False)
            return False

        boundary_val = m.group(1).strip('"')
        delim = b"--" + boundary_val.encode("iso-8859-1")
        next_delim = b"\r\n" + delim
        total_body = int(cl_str)
        rel_dir = query.get("dir", [url_path.strip("/") if url_path != "/__api/upload-multipart" else ""])[0]

        if "100-continue" in headers.get("expect", "").lower():
            try:
                conn.sendall(b"HTTP/1.1 100 Continue\r\n\r\n")
            except OSError:
                return False

        buf = bytearray()
        body_rem = total_body
        chunk_size = cfg.io_chunk_bytes()

        def fill_buf(min_bytes: int) -> bool:
            nonlocal body_rem
            while len(buf) < min_bytes and body_rem > 0 and not self.stop_event.is_set():
                data = reader.read_chunk(min(chunk_size, body_rem))
                if not data:
                    return False
                buf.extend(data)
                body_rem -= len(data)
            return len(buf) >= min_bytes

        saved_files: List[Dict[str, Any]] = []
        max_b = cfg.max_upload_size_mb * 1024 * 1024 if cfg.max_upload_size_mb > 0 else 0

        # Find initial boundary
        if not fill_buf(len(delim) + 2):
            self._send_json(conn, 400, {"ok": False, "error": "无效的 multipart 请求体"}, cfg, False)
            return False
        pos = buf.find(delim)
        if pos < 0:
            self._send_json(conn, 400, {"ok": False, "error": "未找到 multipart 分隔符"}, cfg, False)
            return False
        del buf[:pos + len(delim)]

        while not self.stop_event.is_set():
            if not fill_buf(2):
                break
            if buf[:2] == b"--":
                break  # Final boundary
            if buf[:2] == b"\r\n":
                del buf[:2]

            # Read part headers
            while True:
                h_end = buf.find(b"\r\n\r\n")
                if h_end != -1:
                    part_hdr_bytes = bytes(buf[:h_end])
                    del buf[:h_end + 4]
                    break
                if len(buf) > 32768 or not fill_buf(len(buf) + 1):
                    self._send_json(conn, 400, {"ok": False, "error": "multipart 头部不完整"}, cfg, False)
                    return False

            part_hdr_str = part_hdr_bytes.decode("utf-8", errors="replace")
            fn_match = re.search(r'filename="([^"]*)"', part_hdr_str)
            if not fn_match:
                # Skip non-file form field streamingly
                while True:
                    idx = buf.find(next_delim)
                    if idx != -1:
                        del buf[:idx + 2 + len(delim)]
                        break
                    keep = len(next_delim)
                    if len(buf) > keep:
                        del buf[:len(buf) - keep]
                    if not fill_buf(len(buf) + 1):
                        break
                continue

            raw_fn = fn_match.group(1)
            dest_dir, clean_name, err, err_code = self._validate_upload_target(rel_dir, raw_fn, None, cfg)
            if err or dest_dir is None:
                self.stats.record_request(client_ip, "POST", url_path, err_code, ua)
                self._send_json(conn, err_code, {"ok": False, "error": err}, cfg, False)
                return False

            final_path, final_name, conflict_err = pick_upload_destination(dest_dir, clean_name, cfg.upload_conflict_policy)
            if conflict_err or final_path is None:
                self.stats.record_request(client_ip, "POST", url_path, 409, ua)
                self._send_json(conn, 409, {"ok": False, "error": conflict_err}, cfg, False)
                return False

            write_path = (final_path + f".lanshare.{threading.get_ident()}.part") if cfg.upload_atomic_part_file else final_path
            tid = self.stats.start_transfer("UP", client_ip, final_name, rel_dir or "/", -1)
            self.stats.log("INFO", f"开始上传(表单流) {final_name} -> 直写磁盘", client_ip, "POST", 200)

            written = 0
            t0 = time.monotonic()
            part_done = False
            too_large = False
            try:
                with open(write_path, "wb", buffering=chunk_size) as fp:
                    guard = len(next_delim)
                    while not self.stop_event.is_set():
                        idx = buf.find(next_delim)
                        if idx != -1:
                            if idx > 0:
                                piece = bytes(buf[:idx])
                                written += len(piece)
                                if max_b > 0 and written > max_b:
                                    too_large = True
                                    break
                                fp.write(piece)
                                self.stats.add_transfer_bytes(tid, len(piece))
                            del buf[:idx + 2 + len(delim)]
                            part_done = True
                            break
                        if len(buf) > guard:
                            safe_len = len(buf) - guard
                            piece = bytes(buf[:safe_len])
                            del buf[:safe_len]
                            written += len(piece)
                            if max_b > 0 and written > max_b:
                                too_large = True
                                break
                            fp.write(piece)
                            self.stats.add_transfer_bytes(tid, len(piece))
                            cur_cfg = self.get_cfg()
                            if cur_cfg.total_upload_limit_kbps > 0:
                                self.stats.up_limiter.consume(len(piece), cur_cfg.total_upload_limit_kbps, self.stop_event)
                            if cur_cfg.upload_speed_limit_kbps > 0:
                                target_sec = written / (cur_cfg.upload_speed_limit_kbps * 1024.0)
                                elapsed = time.monotonic() - t0
                                if target_sec > elapsed + 0.003:
                                    time.sleep(min(target_sec - elapsed, 0.2))
                        if not fill_buf(len(buf) + 1):
                            break
                    fp.flush()
                if part_done and not too_large:
                    if write_path != final_path:
                        os.replace(write_path, final_path)
            except OSError:
                part_done = False
            finally:
                if (not part_done or too_large) and cfg.upload_delete_incomplete:
                    try:
                        if os.path.exists(write_path):
                            os.remove(write_path)
                    except OSError:
                        pass

            self.stats.finish_transfer(tid, "DONE" if (part_done and not too_large) else "ABORTED")
            if too_large:
                self._send_json(conn, 413, {"ok": False, "error": f"文件超过最大限制 ({cfg.max_upload_size_mb} MB)"}, cfg, False)
                return False
            if not part_done:
                self._send_json(conn, 500, {"ok": False, "error": "上传中断"}, cfg, False)
                return False

            elapsed = max(0.001, time.monotonic() - t0)
            self.stats.log("INFO", f"上传完成(表单流) {final_name} ({format_bytes(written)}, 均速 {format_speed(written/elapsed)})", client_ip, "POST", 200)
            saved_files.append({"saved_name": final_name, "size": written})

        self.stats.record_request(client_ip, "POST", url_path, 200, ua)
        self._send_json(conn, 200, {"ok": True, "files": saved_files}, cfg, False)
        return False

    # ---------- Optional Write APIs (Mkdir / Delete / Rename) ----------

    def _handle_mkdir(self, conn: socket.socket, client_ip: str, query: Dict[str, List[str]], cfg: Config, ua: str, keep_alive: bool) -> None:
        if not cfg.enable_mkdir:
            self.stats.record_request(client_ip, "POST", "/__api/mkdir", 403, ua)
            self._send_json(conn, 403, {"ok": False, "error": "新建文件夹功能未启用"}, cfg, keep_alive)
            return
        rel_dir = query.get("dir", [""])[0]
        name = sanitize_filename(query.get("name", [""])[0], True)
        dest_dir = resolve_safe_path(cfg.resolved_root_dir(), rel_dir, cfg)
        if not dest_dir or not name:
            self.stats.record_request(client_ip, "POST", "/__api/mkdir", 400, ua)
            self._send_json(conn, 400, {"ok": False, "error": "参数无效"}, cfg, keep_alive)
            return
        target = os.path.join(dest_dir, name)
        try:
            os.mkdir(target)
            self.stats.record_request(client_ip, "POST", f"/__api/mkdir/{name}", 200, ua)
            self.stats.log("INFO", f"新建文件夹: {name}", client_ip, "POST", 200)
            self._send_json(conn, 200, {"ok": True, "name": name}, cfg, keep_alive)
        except OSError as e:
            self.stats.record_request(client_ip, "POST", "/__api/mkdir", 409, ua)
            self._send_json(conn, 409, {"ok": False, "error": str(e)}, cfg, keep_alive)

    def _handle_delete(self, conn: socket.socket, client_ip: str, query: Dict[str, List[str]], cfg: Config, ua: str, keep_alive: bool) -> None:
        if not cfg.enable_delete:
            self.stats.record_request(client_ip, "POST", "/__api/delete", 403, ua)
            self._send_json(conn, 403, {"ok": False, "error": "删除功能未启用"}, cfg, keep_alive)
            return
        rel_dir = query.get("dir", [""])[0]
        name = sanitize_filename(query.get("name", [""])[0], False)
        rel = f"{rel_dir.strip('/')}/{name}".strip("/") if rel_dir.strip("/") else name
        target = resolve_safe_path(cfg.resolved_root_dir(), rel, cfg)
        if not target or not os.path.exists(target) or should_hide_entry(name, target, cfg, self.self_exec_path):
            self.stats.record_request(client_ip, "POST", "/__api/delete", 403, ua)
            self._send_json(conn, 403, {"ok": False, "error": "目标不存在或受保护"}, cfg, keep_alive)
            return
        try:
            if os.path.isdir(target):
                os.rmdir(target)
            else:
                os.remove(target)
            self.stats.record_request(client_ip, "POST", f"/__api/delete/{name}", 200, ua)
            self.stats.log("WARN", f"已删除: {rel}", client_ip, "POST", 200)
            self._send_json(conn, 200, {"ok": True}, cfg, keep_alive)
        except OSError as e:
            self.stats.record_request(client_ip, "POST", "/__api/delete", 409, ua)
            self._send_json(conn, 409, {"ok": False, "error": str(e)}, cfg, keep_alive)

    def _handle_rename(self, conn: socket.socket, client_ip: str, query: Dict[str, List[str]], cfg: Config, ua: str, keep_alive: bool) -> None:
        if not cfg.enable_rename:
            self.stats.record_request(client_ip, "POST", "/__api/rename", 403, ua)
            self._send_json(conn, 403, {"ok": False, "error": "重命名功能未启用"}, cfg, keep_alive)
            return
        rel_dir = query.get("dir", [""])[0]
        old_name = sanitize_filename(query.get("old", [""])[0], False)
        new_name = sanitize_filename(query.get("new", [""])[0], cfg.sanitize_filename)
        dest_dir = resolve_safe_path(cfg.resolved_root_dir(), rel_dir, cfg)
        if not dest_dir or not old_name or not new_name:
            self._send_json(conn, 400, {"ok": False, "error": "无效文件名"}, cfg, keep_alive)
            return
        src = os.path.join(dest_dir, old_name)
        dst = os.path.join(dest_dir, new_name)
        if not os.path.exists(src) or should_hide_entry(old_name, src, cfg, self.self_exec_path):
            self._send_json(conn, 403, {"ok": False, "error": "源文件不存在或受保护"}, cfg, keep_alive)
            return
        if os.path.exists(dst):
            self._send_json(conn, 409, {"ok": False, "error": "目标名称已存在"}, cfg, keep_alive)
            return
        try:
            os.rename(src, dst)
            self.stats.record_request(client_ip, "POST", f"/__api/rename/{old_name}->{new_name}", 200, ua)
            self.stats.log("INFO", f"重命名: {old_name} -> {new_name}", client_ip, "POST", 200)
            self._send_json(conn, 200, {"ok": True}, cfg, keep_alive)
        except OSError as e:
            self._send_json(conn, 500, {"ok": False, "error": str(e)}, cfg, keep_alive)


# ==============================================================================
#  Real-Time Flicker-Free Terminal Dashboard (Full Telemetry & Hotkeys)
# ==============================================================================

class TerminalDashboard:
    def __init__(self, server: LanShareServer) -> None:
        self.server = server
        self.view_mode = 1  # 1:Overview 2:FullConfig 3:Transfers 4:Visitors 5:Logs
        self.paused = False
        self.config_scroll = 0
        self._last_banner = ""
        self._banner_until = 0.0

    def _c(self, code: str, text: str) -> str:
        if not self.server.get_cfg().enable_color:
            return text
        return f"\x1b[{code}m{text}\x1b[0m"

    def set_banner(self, msg: str, sec: float = 3.5) -> None:
        self._last_banner = msg
        self._banner_until = time.monotonic() + sec

    def run(self) -> None:
        is_tty = sys.stdout.isatty()
        cfg = self.server.get_cfg()
        if not cfg.enable_dashboard or not is_tty:
            self._run_plain_loop()
            return

        enable_windows_console(cfg.console_title)
        # Hide cursor & clear screen once
        sys.stdout.write("\x1b[?25l\x1b[2J\x1b[H")
        sys.stdout.flush()

        try:
            while not self.server.stop_event.is_set():
                self._poll_keys()
                if self.server.stop_event.is_set():
                    break
                if not self.paused:
                    frame = self._render_frame()
                    sys.stdout.write(frame)
                    sys.stdout.flush()
                wait_sec = self.server.get_cfg().refresh_interval_ms / 1000.0
                # Sleep in 50ms slices so hotkeys feel instant
                end_t = time.monotonic() + wait_sec
                while time.monotonic() < end_t and not self.server.stop_event.is_set():
                    if self._poll_keys():
                        break
                    time.sleep(0.05)
        finally:
            sys.stdout.write("\x1b[?25h\x1b[0m\n")
            sys.stdout.flush()

    def _run_plain_loop(self) -> None:
        cfg = self.server.get_cfg()
        print("=" * 76)
        print(f" {APP_NAME} v{APP_VERSION} ({ENGINE_NAME}) - 共享目录: {cfg.resolved_root_dir()}")
        print(f" 配置文件: {'已加载 ' + CONFIG_FILENAME if cfg.config_loaded else '未找到(使用默认配置，未创建)'}")
        print(f" IPv4: {self.server.stats.ipv4_status} | URLs: {', '.join(self.server.stats.ipv4_urls)}")
        print(f" IPv6: {self.server.stats.ipv6_status} | URLs: {', '.join(self.server.stats.ipv6_urls)}")
        print("=" * 76, flush=True)
        while not self.server.stop_event.is_set():
            time.sleep(0.25)

    def _poll_keys(self) -> bool:
        if msvcrt is None or not sys.stdin.isatty():
            return False
        handled = False
        while msvcrt.kbhit():
            ch = msvcrt.getwch()
            if ch in ("\x00", "\xe0"):
                ext = msvcrt.getwch()
                if self.view_mode == 2:
                    if ext == "H":  # Up
                        self.config_scroll = max(0, self.config_scroll - 3)
                        handled = True
                    elif ext == "P":  # Down
                        self.config_scroll += 3
                        handled = True
                continue
            low = ch.lower()
            if low in ("q", "\x03"):
                self.server.stop()
                return True
            elif low in ("1", "2", "3", "4", "5"):
                self.view_mode = int(low)
                self.paused = False
                handled = True
            elif low == "p":
                self.paused = not self.paused
                self.set_banner("界面已暂停刷新 (按 P 恢复)" if self.paused else "已恢复实时刷新")
                if self.paused:
                    sys.stdout.write(self._render_frame())
                    sys.stdout.flush()
                handled = True
            elif low == "r":
                msg = self.server.reload_config()
                self.set_banner(msg)
                handled = True
            elif low == "c":
                self.server.stats.clear_logs()
                self.set_banner("已清空界面日志缓冲")
                handled = True
            elif low == "o":
                url = self.server.primary_local_url()
                if url:
                    webbrowser.open(url)
                    self.set_banner(f"已在默认浏览器打开: {url}")
                handled = True
            elif low in ("j", " "):
                if self.view_mode == 2:
                    self.config_scroll += 5
                    handled = True
            elif low == "k":
                if self.view_mode == 2:
                    self.config_scroll = max(0, self.config_scroll - 5)
                    handled = True
        return handled

    def _render_frame(self) -> str:
        tsize = shutil.get_terminal_size((116, 36))
        W = max(78, tsize.columns - 1)
        H = max(24, tsize.lines)
        cfg = self.server.get_cfg()
        st = self.server.stats
        now_mono = time.monotonic()
        now_str = time.strftime("%Y-%m-%d %H:%M:%S")
        uptime = format_duration(now_mono - st.start_mono)

        with st.lock:
            down_bps = st.down_window.rate_bps(now_mono)
            up_bps = st.up_window.rate_bps(now_mono)
            peak_down = st.peak_down_bps
            peak_up = st.peak_up_bps
            active_conns = st.active_connections
            peak_conns = st.peak_connections
            tot_req = st.total_requests
            tot_down_b = st.total_bytes_down
            tot_up_b = st.total_bytes_up
            tot_down_f = st.total_downloads
            tot_up_f = st.total_uploads
            tot_err = st.total_errors
            tot_blk = st.total_blocked
            v4_status = st.ipv4_status
            v6_status = st.ipv6_status
            v4_urls = list(st.ipv4_urls)
            v6_urls = list(st.ipv6_urls)
            active_x = list(st.active_transfers.values())
            recent_x = list(st.recent_transfers)
            visitors = sorted(st.visitors.values(), key=lambda v: (v.active_conns > 0, v.last_seen), reverse=True)
            logs = list(st.logs)

        lines: List[str] = []

        def hr(title: str = "") -> str:
            if not title:
                return self._c("90", "─" * W)
            tag = f"─ {title} "
            rem = max(0, W - display_width(tag))
            return self._c("36;1", tag) + self._c("90", "─" * rem)

        # ---- Top Header ----
        status_badge = self._c("42;30;1", " RUNNING ") if not self.paused else self._c("43;30;1", " PAUSED ")
        head_left = f" {APP_NAME} v{APP_VERSION} [{ENGINE_NAME}]  运行: {uptime}  连接: {active_conns}/{cfg.max_connections} (峰值 {peak_conns})"
        head_right = f"{now_str} "
        mid_gap = max(1, W - 9 - display_width(head_left) - display_width(head_right))
        lines.append(status_badge + self._c("1;97", head_left) + (" " * mid_gap) + self._c("90", head_right))

        root_str = cfg.resolved_root_dir()
        cfg_tag = (
            self._c("32", f"已加载 {CONFIG_FILENAME} ({cfg.config_loaded_keys}项)")
            if cfg.config_loaded
            else self._c("33", f"默认配置 (未检测到 {CONFIG_FILENAME}, 未自动创建)")
        )
        lines.append(f" 目录: {self._c('97', fit_text(root_str, max(20, W - 52)))}  配置: {cfg_tag}")

        # ---- Tabs Bar ----
        tabs = [
            (1, "[1]总览"), (2, "[2]完整配置(92项)"), (3, f"[3]传输({len(active_x)}活跃/{len(recent_x)}历史)"),
            (4, f"[4]访客({len(visitors)})"), (5, f"[5]日志({len(logs)})"),
        ]
        tab_str = " " + "  ".join(self._c("46;30;1", t) if self.view_mode == idx else self._c("90", t) for idx, t in tabs)
        hotkeys = "  [R]重载 [O]打开 [P]暂停 [C]清日志 [Q]退出"
        lines.append(tab_str + self._c("90", hotkeys))

        if self._last_banner and now_mono < self._banner_until:
            lines.append(self._c("33;1", " ▶ " + fit_text(self._last_banner, W - 4)))

        if self.view_mode == 2:
            self._render_full_config(lines, cfg, W, H, hr)
        elif self.view_mode == 3:
            self._render_transfers_view(lines, active_x, recent_x, now_mono, W, H, hr)
        elif self.view_mode == 4:
            self._render_visitors_view(lines, visitors, W, H, hr)
        elif self.view_mode == 5:
            self._render_logs_view(lines, logs, W, H, hr)
        else:
            # ---- Mode 1: Comprehensive Overview ----
            if cfg.show_network_panel:
                lines.append(hr("网络监听与局域网访问地址 (IPv4 + IPv6 双栈)"))
                v4_c = "32;1" if v4_status.startswith("LISTENING") else ("31;1" if v4_status.startswith("ERROR") else "90")
                v6_c = "32;1" if v6_status.startswith("LISTENING") else ("33;1" if v6_status.startswith("ERROR") else "90")
                u4 = "  ".join(v4_urls[:3]) if v4_urls else "-"
                u6 = "  ".join(v6_urls[:2]) if v6_urls else "-"
                lines.append(f" {self._c(v4_c, fit_text('IPv4 ' + v4_status, 28))} │ {self._c('96', fit_text(u4, W - 32))}")
                lines.append(f" {self._c(v6_c, fit_text('IPv6 ' + v6_status, 28))} │ {self._c('96', fit_text(u6, W - 32))}")

            if cfg.show_config_panel:
                lines.append(hr("当前核心配置与功能开关 (按 [2] 查看全部 92 项细化参数)"))
                on = lambda b: self._c("32;1", "ON ") if b else self._c("90", "OFF")
                r1 = (
                    f" 下载:{on(cfg.enable_download)} 上传:{on(cfg.enable_upload)} 多选:{on(cfg.enable_multi_upload)} "
                    f"续传:{on(cfg.enable_range_requests)} 子目录:{on(cfg.allow_subdirectories)} 隐藏文件:{on(cfg.show_hidden_files)} "
                    f"新建:{on(cfg.enable_mkdir)} 重命名:{on(cfg.enable_rename)} 删除:{on(cfg.enable_delete)}"
                )
                lim_d = f"{cfg.download_speed_limit_kbps}KB/s" if cfg.download_speed_limit_kbps else "不限"
                lim_u = f"{cfg.upload_speed_limit_kbps}KB/s" if cfg.upload_speed_limit_kbps else "不限"
                max_u = f"{cfg.max_upload_size_mb}MB" if cfg.max_upload_size_mb else "不限"
                auth_s = self._c("33;1", "仅写保护" if cfg.auth_protect_upload_only else "全站密码") if cfg.enable_auth else self._c("90", "关")
                r2 = (
                    f" 认证:{auth_s}  IP过滤:{cfg.ip_filter_mode}  冲突:{cfg.upload_conflict_policy}  "
                    f"直写模式:{'临时.part' if cfg.upload_atomic_part_file else '直写目标'}  块:{cfg.io_buffer_size_kb}KB  "
                    f"单文件上限:{max_u}  限速(↓/↑):{lim_d}/{lim_u}  写日志:{'ON' if cfg.log_to_file else 'OFF'}"
                )
                lines.append(r1)
                lines.append(r2)

            # ---- Live Throughput Summary ----
            lines.append(hr("实时吞吐与流量统计"))
            lines.append(
                f" ↓实时下载: {self._c('32;1', fit_text(format_speed(down_bps), 13))} "
                f"(峰值 {fit_text(format_speed(peak_down), 11)})  累计: {self._c('97', fit_text(format_bytes(tot_down_b), 10))} ({tot_down_f}次)  │  "
                f"请求:{tot_req}  访客:{len(visitors)}  异常:{tot_err}  拦截:{tot_blk}"
            )
            lines.append(
                f" ↑实时上传: {self._c('35;1', fit_text(format_speed(up_bps), 13))} "
                f"(峰值 {fit_text(format_speed(peak_up), 11)})  累计: {self._c('97', fit_text(format_bytes(tot_up_b), 10))} ({tot_up_f}次)  │  "
                f"当前活跃传输: {self._c('36;1', str(len(active_x)))}  KeepAlive:{'ON' if cfg.keep_alive else 'OFF'}  超时:{cfg.socket_timeout_sec}s"
            )

            # ---- Active Transfers Panel ----
            if cfg.show_transfers_panel:
                lines.append(hr(f"实时文件传输任务 (活跃 {len(active_x)} / 近期完成 {len(recent_x)})"))
                show_list = active_x[:cfg.max_visible_transfers]
                if not show_list and recent_x:
                    # Show latest 2 recent completed tasks when idle so user sees recent speed
                    show_list = recent_x[:min(2, cfg.max_visible_transfers)]
                if not show_list:
                    lines.append(self._c("90", "   (当前无活跃文件传输任务)"))
                else:
                    for rec in show_list:
                        lines.append(self._format_transfer_line(rec, now_mono, W))

            # ---- Visitors / Clients Panel ----
            if cfg.show_clients_panel:
                lines.append(hr(f"访客与在线客户端 (共 {len(visitors)} 个独立 IP)"))
                if not visitors:
                    lines.append(self._c("90", "   (等待局域网设备访问...)"))
                else:
                    hdr = f" {'状态':<4} {'客户端IP':<22} {'设备/端':<13} {'连接':>4} {'请求':>5} {'已下载':>10} {'已上传':>10} {'最近访问路径'}"
                    lines.append(self._c("90", fit_text(hdr, W)))
                    for v in visitors[:cfg.max_visible_clients]:
                        lines.append(self._format_visitor_line(v, W))

            # ---- Live Access Logs ----
            if cfg.show_logs_panel:
                lines.append(hr("实时访问与后台事件日志"))
                avail = max(3, min(cfg.max_visible_logs, H - len(lines) - 1))
                for entry in logs[-avail:]:
                    lines.append(self._format_log_line(entry, W))

        # Pad / truncate to terminal height & emit single flicker-free write
        visible = lines[:max(1, H - 1)]
        out = ["\x1b[H"]
        for ln in visible:
            out.append(ln + "\x1b[K\n")
        out.append("\x1b[J")
        return "".join(out)

    def _format_transfer_line(self, rec: TransferRecord, now_mono: float, W: int) -> str:
        is_up = rec.direction == "UP"
        tag = self._c("35;1", "↑上传") if is_up else self._c("32;1", "↓下载")
        st_s = "" if rec.status == "RUNNING" else f"[{rec.status}] "
        spd = format_speed(rec.current_speed(now_mono))
        pct = rec.progress_pct()
        bar_w = 14
        if pct is not None:
            filled = int(round((pct / 100.0) * bar_w))
            bar = "[" + "█" * filled + "░" * (bar_w - filled) + f"] {pct:5.1f}%"
        else:
            bar = "[   流式传输   ]   --.-%"
        eta = rec.eta_sec(now_mono)
        eta_s = f"ETA {format_duration(eta)}" if (eta is not None and rec.status == "RUNNING") else format_duration((rec.end_mono or now_mono) - rec.start_mono)
        sz_s = f"{format_bytes(rec.transferred_bytes)}/{format_bytes(rec.total_bytes)}" if rec.total_bytes >= 0 else format_bytes(rec.transferred_bytes)
        fixed = 6 + 18 + 23 + 20 + 13 + 11
        fn_w = max(12, W - fixed)
        return (
            f" {tag} {fit_text(rec.client_ip, 17)} {fit_text(st_s + rec.filename, fn_w)} "
            f"{self._c('36', bar)} {fit_text(sz_s, 19, 'right')} {self._c('33;1', fit_text(spd, 12, 'right'))} {fit_text(eta_s, 10, 'right')}"
        )

    def _format_visitor_line(self, v: VisitorStats, W: int) -> str:
        dot = self._c("32;1", "在线") if v.active_conns > 0 else self._c("90", "空闲")
        ip_s = f"[{v.ip_ver}]{v.ip}"
        path_w = max(10, W - 78)
        last_s = f"{v.last_method} {v.last_status or ''} {v.last_path}".strip()
        return (
            f" {dot} {fit_text(ip_s, 22)} {fit_text(v.device, 13)} "
            f"{v.active_conns:>4} {v.total_requests:>5} "
            f"{fit_text(format_bytes(v.bytes_down), 10, 'right')} {fit_text(format_bytes(v.bytes_up), 10, 'right')} "
            f"{fit_text(last_s, path_w)}"
        )

    def _format_log_line(self, e: LogEntry, W: int) -> str:
        lv_c = {"ERROR": "31;1", "WARN": "33;1", "INFO": "36", "DEBUG": "90"}.get(e.level, "37")
        st_c = "32" if 200 <= e.status < 300 else ("33" if 300 <= e.status < 400 else ("31" if e.status >= 400 else "90"))
        st_s = f"{e.status:>3}" if e.status else "  -"
        msg_w = max(16, W - 44)
        return (
            f" {self._c('90', e.timestamp)} {self._c(lv_c, f'{e.level:<5}')} "
            f"{fit_text(e.client_ip, 16)} {fit_text(e.method, 4)} {self._c(st_c, st_s)} {fit_text(e.message, msg_w)}"
        )

    def _render_full_config(self, lines: List[str], cfg: Config, W: int, H: int, hr) -> None:
        lines.append(hr("全部 92 项细化配置参数 (↑/↓ 或 K/J 滚动, 按 [R] 热重载)"))
        flat: List[str] = []
        for sec, keys in CONFIG_SECTIONS:
            flat.append(self._c("36;1", f" [{sec}]"))
            for k in keys:
                v = getattr(cfg, k)
                if k == "auth_password" and v:
                    sv = "******"
                elif isinstance(v, bool):
                    sv = self._c("32;1", "true") if v else self._c("90", "false")
                else:
                    sv = self._c("97", str(v) if str(v) != "" else "(空)")
                desc = CONFIG_COMMENTS.get(k, "")
                flat.append(f"   {fit_text(k, 28)} = {sv}   {self._c('90', desc)}")
        avail = max(5, H - len(lines) - 2)
        max_sc = max(0, len(flat) - avail)
        self.config_scroll = min(self.config_scroll, max_sc)
        lines.extend(flat[self.config_scroll:self.config_scroll + avail])
        lines.append(self._c("90", f" 进度 {self.config_scroll + 1}-{min(len(flat), self.config_scroll + avail)} / {len(flat)} 行"))

    def _render_transfers_view(self, lines: List[str], active_x: List[TransferRecord], recent_x: List[TransferRecord], now_mono: float, W: int, H: int, hr) -> None:
        lines.append(hr(f"活跃传输 ({len(active_x)})"))
        if not active_x:
            lines.append(self._c("90", "   (无进行中的传输)"))
        for rec in active_x[:12]:
            lines.append(self._format_transfer_line(rec, now_mono, W))
        lines.append(hr(f"历史传输记录 ({len(recent_x)})"))
        avail = max(3, H - len(lines) - 1)
        if not recent_x:
            lines.append(self._c("90", "   (暂无历史传输记录)"))
        for rec in recent_x[:avail]:
            lines.append(self._format_transfer_line(rec, now_mono, W))

    def _render_visitors_view(self, lines: List[str], visitors: List[VisitorStats], W: int, H: int, hr) -> None:
        lines.append(hr(f"访客详细列表 ({len(visitors)} 个客户端 IP)"))
        hdr = f" {'状态':<4} {'客户端IP':<22} {'设备/端':<13} {'连接':>4} {'请求':>5} {'已下载':>10} {'已上传':>10} {'最近动作'}"
        lines.append(self._c("90", fit_text(hdr, W)))
        avail = max(3, H - len(lines) - 1)
        for v in visitors[:avail]:
            lines.append(self._format_visitor_line(v, W))

    def _render_logs_view(self, lines: List[str], logs: List[LogEntry], W: int, H: int, hr) -> None:
        lines.append(hr(f"完整实时日志 (最新 {len(logs)} 条, 按 [C] 清空)"))
        avail = max(5, H - len(lines) - 1)
        for entry in logs[-avail:]:
            lines.append(self._format_log_line(entry, W))


# ==============================================================================
#  CLI Entrypoint
# ==============================================================================

def pause_before_exit(cfg: Config) -> None:
    if cfg.pause_on_exit and sys.stdin.isatty() and msvcrt is not None:
        try:
            print("\n按任意键退出...", end="", flush=True)
            msvcrt.getch()
        except Exception:
            pass


def main() -> int:
    parser = argparse.ArgumentParser(
        description=f"{APP_NAME} ({ENGINE_NAME}) - 双栈 IPv4/IPv6 局域网文件互传工具",
    )
    parser.add_argument("--config", "-c", default=None, help=f"指定配置文件路径（默认读取当前目录 {CONFIG_FILENAME}，不存在则不创建）")
    parser.add_argument("--port", "-p", type=int, default=None, help="临时覆盖监听端口")
    parser.add_argument("--dir", "-d", default=None, help="临时覆盖共享目录")
    parser.add_argument("--no-tui", action="store_true", help="关闭全屏终端仪表盘，改用普通日志输出")
    parser.add_argument("--generate-config", nargs="?", const=CONFIG_FILENAME, default=None,
                        help=f"手动生成一份完整注释的默认配置文件（默认: {CONFIG_FILENAME}）并退出")
    args = parser.parse_args()

    if args.generate_config:
        out_path = os.path.abspath(args.generate_config)
        generate_config_file(out_path)
        print(f"已生成默认配置文件: {out_path}")
        return 0

    cfg = load_config(args.config)
    if args.port is not None:
        cfg.port = max(1, min(65535, args.port))
    if args.dir is not None:
        cfg.root_dir = args.dir
    if args.no_tui:
        cfg.enable_dashboard = False

    server = LanShareServer(cfg, args.config)

    def _sig_handler(_signum: int, _frame: Any) -> None:
        server.stop()

    signal.signal(signal.SIGINT, _sig_handler)
    if hasattr(signal, "SIGTERM"):
        signal.signal(signal.SIGTERM, _sig_handler)

    if not server.start():
        print("服务器启动失败，请检查端口占用或配置项。", file=sys.stderr)
        pause_before_exit(cfg)
        return 1

    dash = TerminalDashboard(server)
    try:
        dash.run()
    except KeyboardInterrupt:
        pass
    finally:
        server.stop()
        print("服务器已安全停止。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
