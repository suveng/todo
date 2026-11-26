# Todo — Ubuntu 原生极简待办（GTK4 + CLI + MCP）

C + GTK4 写的原生待办工具：**两个二进制、零解释器、零运行时依赖**（只链 glib）。界面、命令行、
AI agent（MCP）共用同一份 TSV 数据。

```
二进制    todo      52 KB（CLI + MCP，不链接 GTK）
         todo-gui  37 KB（GTK4 界面，虚拟化列表）
启动     todo list           0.8 ms（50 次平均）
         todo-gui 首帧      51 ms（GTK 初始化占大头）
排序     2000 条           0.05 ms（缓存 days，不做逐次日期计算）
序列化   2000 条 JSON      0.35 ms（257 KB）
渲染     2000 条首帧       111 ms（GtkListView 虚拟化；GtkListBox 要 273 ms）
```

## 安装

```bash
sudo snap install utodo            # Snap Store / App Center（strict 沙箱）
# 或从源码： meson setup build --prefix=/usr && ninja -C build && sudo meson install -C build
```

snap 版命令是 `utodo.todo`（snap 名 `utodo`，商店里 `todo` 已被别人占用），
本机装了 `/usr/local/bin/todo` 包装脚本，日常仍敲 `todo`。数据位置随安装方式不同：

| 安装方式 | 数据 |
|---|---|
| snap（`utodo`） | `~/snap/utodo/common/tasks.tsv` |
| 源码 / deb | `~/.local/share/todo/tasks.tsv` |

snap 里中文输入靠 stage 进来的 `fcitx5-frontend-gtk4` + 给 `todo-gui` 加的
`GTK_PATH`（gnome 扩展默认只指到 gnome-platform，看不到 snap 自己 stage 的输入法模块）。

## 用法

```bash
todo                                   # 打开窗口（exec todo-gui）
todo add "把 classic 申请发到论坛" --due 今天
todo add "传商店截图" --due +2d
todo list [--all] [--json]
todo done 3 / undone 3 / rm 3
todo remind [--json]                   # 过期 / 今天 / 7 天内
todo bench 2000                        # 压测：生成/排序/序列化
```

日期写法：`2026-11-28`、`+3d`、`今天`、`明天`、`后天`，留空表示不设到期。

## MCP（给 pi / 其他 agent）

服务器就在 `todo` 二进制里（`todo mcp`，stdio JSON-RPC 2.0，每行一条消息），
不依赖 Python/Node，自带一个只认本协议需要子集的 JSON 解析器。

```bash
pi mcp add todo -- todo mcp     # 写入 ~/.pi/agent/mcp.json
pi mcp list                     # todo: connected, 5 tools
```

工具：`todo_remind`（会话开始先调）、`todo_list`、`todo_add`、`todo_complete`、`todo_remove`。

## 单实例

重复启动 `todo-gui` 不会开出第二个窗口/第二个顶栏图标：第二个进程发现
`<数据目录>/ui.sock` 已被占用，就发一句 `show` 给主实例再退出（不用 D-Bus ——
strict snap 里占不了 well-known name）。所以点应用图标永远是把已有窗口叫到前面。

## 数据

| 内容 | 路径 |
|---|---|
| 数据 | `~/.local/share/todo/tasks.tsv`（TAB 分隔，一行一条，`\\t`/`\\n` 转义） |
| 写入 | 临时文件 + `rename`，CLI/MCP/GUI 并发写不会坏 |
| 刷新 | GUI 用 `GFileMonitor` 监听，agent 改完文件界面自动更新 |

## 性能相关的实现取舍

- **CLI 不链接 GTK**：`todo` 只依赖 glib，`todo list` 0.8 ms；GUI 单独 `todo-gui`，
  无参数时 `todo` 直接 `execv` 过去。链接 libgtk4 会让每次 CLI 调用多 ~8 ms。
- **排序缓存**：加载时把「距今天数」算进 `Task.days`，比较函数只读整数。
  之前每次比较都 `g_date_time_new_local`，2000 条排序要 ~100 ms，现在 0.05 ms。
- **虚拟化列表**：`GtkListView` + `GListStore`，屏幕外的行不建控件（2000 条 273 ms → 111 ms）；
  行控件在 factory 的 `setup` 里建一次，`bind` 时只改文字和 CSS 类。
- **行内不做 I/O**：勾选/删除时才读写文件，一次 `tasks_save`。

## 已知限制

- 只支持一层清单（没有子任务/标签/重复规则），刻意保持极简。
- 日期是本地时区的「自然日」，跨时区旅行后 `今天` 会按新时区重算。
