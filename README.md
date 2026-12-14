# 局域网文件互传工具（LAN File Share — Python 版 & C 原生版）

一款零第三方依赖、开箱即用、同时绑定 **IPv4 + IPv6 双栈** 的局域网文件互传工具，提供 **Python 版** 与 **C 语言原生重写版（.exe）** 两套实现，共用同一套极细化配置文件与网页前端。

## 核心特性

1. **IPv4 + IPv6 双栈同时监听**
   - 默认同时绑定 `0.0.0.0:8080`（IPv4）与 `[::]:8080`（IPv6，独立 `IPV6_V6ONLY=1` 双监听，互不干扰）。
   - 自动检测并列出本机所有局域网 IPv4 与 IPv6 访问链接，手机/电脑扫码或输入即可访问。
2. **直接读取当前目录 & 现代化响应式网页端**
   - 直接读取启动程序所在的当前工作目录（文件和子文件夹），支持进入子目录、搜索过滤、按名称/大小/时间/类型排序、浅色/深色主题切换。
   - **顶部醒目「上传文件」按钮**：支持单选/多选上传、全屏拖拽上传、实时进度条、实时上传速率与中途取消。
   - **上传直接写入磁盘**：原生流式直写（支持 raw 流与 `multipart/form-data` 表单流），不把大文件缓存进内存，数十 GB 文件也仅占用恒定几百 KB 内存。
   - 支持 **HTTP Range 断点续传** 与视频/音频在线拖动播放、**ETag / 304 缓存**、中文文件名 RFC 5987 原名下载。
3. **全功能实时终端后台仪表盘**
   - 双击启动弹出终端窗口，无闪烁 ANSI 实时刷新展示：
     - 服务运行状态、运行时间、当前/峰值并发连接数、共享目录、配置文件加载状态
     - IPv4 & IPv6 监听状态与全部局域网访问 URL
     - 当前生效的核心配置开关一览（按 `[2]` 可滚动查看全部 **92 项** 细化参数）
     - 实时下载/上传总速度、历史峰值速度、累计流量与传输次数
     - 每个活跃/近期文件传输任务的实时进度条、速度、已传/总大小与预计剩余时间（ETA）
     - **谁在访问**：所有访客 IP（标识 `[v4]` / `[v6]`）、解析后的设备/浏览器类型（Win/Android/iOS/Edge/Chrome/WeChat 等）、在线状态、请求数、下载/上传流量与最近访问路径
     - 彩色实时访问与后台事件日志
   - 终端快捷键：`[1]` 总览 · `[2]` 完整配置(92项) · `[3]` 传输详情 · `[4]` 访客详情 · `[5]` 全屏日志 · `[R]` 热重载配置 · `[O]` 打开浏览器 · `[P]` 暂停刷新 · `[C]` 清空日志 · `[Q]` 安全退出。
4. **固定不冲突配置文件（不存在绝不自动创建）**
   - 固定文件名：**`__LANSHARE_CONFIG__.ini`**
   - 若当前目录没有该文件，**绝不会自动创建**，直接以内置默认配置运行，保持您的目录绝对干净。
   - 内含 **8 大分类、92 项极细化配置与功能开关**，参考模板见 [`__LANSHARE_CONFIG__.example.ini`](./__LANSHARE_CONFIG__.example.ini)，或使用 `--generate-config` 手动生成。

---

## 目录结构

```text
lan-file-share/
├── __LANSHARE_CONFIG__.example.ini   # 92 项完整带注释的配置模板（复制到目标目录并改名为 __LANSHARE_CONFIG__.ini 即可生效）
├── python/
│   └── lan_share.py                  # Python 3 零依赖单文件版（仅标准库）
├── c/
│   ├── lan_share.h                   # C 语言核心数据结构与声明
│   ├── web_ui.h                      # 嵌入式离线网页模板（与 Python 版 100% 一致）
│   ├── config_and_util.c             # 92 项 INI 解析、Win32 Unicode 文件系统、IP 枚举与安全校验
│   ├── stats_and_tui.c               # 线程安全实时速率统计与 5 视图终端仪表盘
│   ├── http_server.c                 # WinSock2 双栈多线程 HTTP/1.1 引擎（直写磁盘流式上传 + Range）
│   ├── main.c                        # CLI 入口与信号处理
│   └── build.ps1                     # MinGW-w64 GCC 一键编译脚本
├── dist/
│   ├── lan_share_c.exe               # C 语言原生静态编译可执行文件（极轻量、零外部 DLL 依赖）
│   └── lan_share_py.exe              # Python 独立打包可执行文件（如已打包）
└── README.md
```

---

## 快速使用

### 方式一：直接运行 C 语言原生版（推荐，极致轻量高速）
将 `dist/lan_share_c.exe` 复制到任意想要共享的文件夹，**直接双击运行**即可（或命令行启动）：
```powershell
.\dist\lan_share_c.exe
# 常用命令行参数（Python 版与 C 版参数完全一致）：
.\dist\lan_share_c.exe --port 9090 --dir D:\ShareFolder
.\dist\lan_share_c.exe --config D:\my_cfg.ini
.\dist\lan_share_c.exe --no-tui
.\dist\lan_share_c.exe --generate-config
```

### 方式二：运行 Python 版（源码或 exe）
```powershell
python .\python\lan_share.py
# 或直接双击/运行打包好的 Python exe：
.\dist\lan_share_py.exe
```

### 自定义配置
1. 将 `__LANSHARE_CONFIG__.example.ini` 复制到要共享的目录，重命名为 **`__LANSHARE_CONFIG__.ini`**；
2. 按需修改其中的 92 项配置（端口、双栈开关、上传/下载/新建/删除/重命名开关、限速、账号密码认证、IP 黑白名单、文件过滤、缓冲区大小、终端面板开关等）；
3. 启动程序自动加载；运行中修改后在终端按 `[R]` 即可热重载。
