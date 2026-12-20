# mtrtool 架构方案 v0.1

- 日期：2026-12-20
- 状态：已由维护者确认（C11 + ncursesw、INI/key=value 配置、默认口径、MIT）
- 代码仓库：https://github.com/ottolsq/mtrtool
- 范围：单机 Ubuntu 轻量运维工具（v1 先做本机）

## 1. 背景与目标

运行本工具的服务器为 2 vCPU / 3.6 GiB RAM / 1.9 GiB Swap 的 Ubuntu 24.04 CVM，同时在跑 Orca、多个 Bot/Agent、Docker 开发栈与其他项目；2026-12-18 曾因内存耗尽触发全局 OOM 与两次非正常重启，排查时缺少低开销的实时预警与 OOM 前现场记录。

`mtrtool` 的 v1 目标：一个**极轻量、零第三方运行时依赖**的本机终端运维工具，提供：

- 终端仪表盘（TUI）：CPU、内存/内存利用率、GPU（如有）、内网/公网出带宽、磁盘使用与 IO、服务资源表；每个关键指标配折线图，不只显示数字；
- 中英双语（v1 内置 zh/en 两套文案，运行时可切换）；
- 告警：阈值 + 持续时间 + 滞回 + 冷却，飞书自定义机器人 webhook 通知；
- 常驻告警模式（`watch`），可由 systemd 用户服务托管。

明确不做 / 后置：Web UI、多机/多平台适配、事件日志持久化、自动修复/杀进程、自动规则学习、复杂权限系统。

## 2. 关键决策

| 决策 | 结论 | 理由 |
|---|---|---|
| 实现语言 | C11 + ncursesw | 运行时最轻（预计 2–5 MB RSS）；本机 gcc 13.3 已有；`libncurses-dev` 已安装（构建期依赖，Ubuntu 官方源，不新增运行时依赖） |
| 配置格式 | 简单 INI（`key=value`，带 `[section]`） | 不引入 JSON/TOML 解析库；约 100 行手写解析器足够 |
| 指标采集 | 直接读取 `/proc`、`/sys`、cgroup v2 | 1 秒采样不 fork 外部命令；比解析 `iostat`/`systemd-cgtop` 输出更稳、更快；这些命令只用于开发期对照验证 |
| 心跳/定时 | `clock_gettime(CLOCK_MONOTONIC)` + 单进程事件循环 | 避免系统时间跳变；无额外线程 |
| 存储 | 仅内存环形缓冲（默认 900 点 @1s = 15 分钟） | 无数据库、无磁盘写入 |
| 终端渲染 | 自绘 Unicode Braille 折线（2×4 子像素/字符）+ ncursesw | 不依赖 rich/textual 等库；ncursesw 处理输入/颜色/resize；`wcwidth` 处理中文对齐 |
| 飞书 webhook | `fork`/`exec` 调用系统 `curl` 发送 HTTPS POST；可选签名用已安装的 `libcrypto` | 不链接 libcurl（无 libcurl 开发头文件）；调用仅在告警/测试时发生，不在采样热路径；`curl` 负责 TLS/证书校验 |
| 告警执行位置 | 由 `mtrtool watch` 常驻进程负责；TUI 默认只读展示，不重复发告警 | 避免 TUI 与 watch 双发；watch 交给 systemd 用户服务可 7×24 运行 |
| 许可证 | MIT | 维护者确认 |

## 3. 范围

### 3.1 v1 包含

- 运行形态：`mtrtool`（默认进入 TUI）、`mtrtool tui`、`mtrtool watch`、`mtrtool test-feishu`；支持 `--lang zh|en`、`--config <path>`、`--help`、`--version`。
- 主机指标：CPU 利用率；内存使用量（MB）与利用率（含 Swap，已确认附带）；GPU 状态（检测到才采集和显示）；公网出带宽、内网出带宽（Mbps）；磁盘使用；磁盘读/写流量（KB/s）、IO 等待时间（ms）、IO 服务时间（ms）、IO 繁忙比率（%）。
- 服务视图：活跃 systemd 系统服务、用户服务（如 `orca-serve`）与 Docker 容器（cgroup scope），列：Service / Tasks / %CPU / Memory / Input/s / Output/s。
- 告警：飞书 webhook 配置、默认规则阈值、持续/冷却/滞回、恢复通知、测试命令。
- 双语文案与终端折线图；80×24 与 120×30 终端适配。

### 3.2 v1 不包含

- Web UI、多机中心、跨平台适配、安装包/.deb 分发；
- 事件日志落盘/检索（先做后续版本）；
- 自动修复、自动杀进程、远程终端、命令执行；
- nftables 按目的地址拆分公网/内网流量、腾讯云监控 API 接入（后续可选）；
- 历史数据持久化（重启后窗口清空）。

## 4. 进程形态与数据流

```
系统虚拟文件 /proc /sys /sys/fs/cgroup
        │  1s tick（服务/磁盘使用低频）
        ▼
 collectors ──► metrics snapshot ──► 固定大小环形缓冲（内存）
                                      │
                    ┌─────────────────┴──────────────────┐
                    ▼                                    ▼
             TUI 渲染（curses/Braille）          watch 告警引擎 ─► curl 飞书
```

- 单进程；`watch` 模式下无 UI，只采集 + 规则判定 + 发送告警；TUI 模式采集 + 渲染（不发送告警，避免与 watch 双发）。
- 信号：`SIGINT`/`SIGTERM` 正常退出；TUI 处理 `KEY_RESIZE`；忽略 `SIGPIPE`（或忽略写管道错误）。
- 计时：采样按 `CLOCK_MONOTONIC` 计时，允许轻度漂移，下一 tick 对齐到最近间隔；所有速率均用真实 `Δt` 计算。
- GPU 检测：启动时探测 `/dev/nvidia*` + `nvidia-smi` 或 AMD sysfs；无 GPU 则整块隐藏或显示“未检测到 GPU / No GPU detected”；本机无 GPU，不产生任何子进程。
- 飞书告警发送：异步 `fork` + `exec /usr/bin/curl`，父进程不等待（设置超时与同时最多一个在途，防堆积）；告警频率受冷却限制。

## 5. 目录与模块职责

```
mtrtool/
├── Makefile
├── README.md                 # 中英双语
├── LICENSE                   # MIT
├── config.example.ini
├── docs/architecture.md      # 本方案副本
├── systemd/mtrtool.service   # 用户级常驻服务示例
├── src/
│   ├── main.c                # CLI 解析、子命令分发
│   ├── config.c/.h           # INI 解析、默认值、校验
│   ├── i18n.c/.h             # zh/en 文案表、语言切换
│   ├── util.c/.h             # UTF-8 显示宽度、格式化（字节/毫秒/数值）、时间
│   ├── charts.c/.h           # Braille 画布与折线图渲染
│   ├── metrics.h             # 快照/环形缓冲/服务记录数据结构
│   ├── collectors.c/.h       # 采集器入口（后续可拆 cpu/memory/network/disk/cgroup/gpu）
│   ├── alerts.c/.h           # 规则状态机（阈值/持续/滞回/冷却）
│   ├── feishu.c/.h           # JSON 构造、转义、可选 HMAC 签名、curl 调用
│   └── ui.c/.h               # curses 页面、按键、布局
└── tests/
    ├── test_unit.c           # 单元测试（配置、i18n、宽度、Braille 画布、环形缓冲）
    └── fixtures/             # 测试用样本
```

## 6. 指标口径

所有速率统一用单调时钟真实间隔 `Δt` 计算；计数器回退/重置（Δ<0）时丢弃该样本并重建基线，不产生负值尖峰。

| 指标 | 数据源 | 公式 / 口径 | 采样 |
|---|---|---|---|
| CPU 利用率 % | `/proc/stat` 第一行 `cpu` | `busy = total - idle - iowait`；`% = Δbusy / Δtotal × 100` | 1 s |
| 内存使用量 MB / % | `/proc/meminfo` | `used = MemTotal - MemAvailable`；`MB = KiB / 1024`；`% = used / MemTotal × 100` | 1 s |
| Swap 使用 MB / % | `/proc/meminfo` | `used = SwapTotal - SwapFree`；`%` 同上（界面标为 Swap，不混入主内存分子） | 1 s |
| GPU 状态 | `/dev/nvidia*` + `nvidia-smi --query-gpu=utilization.gpu,memory.used,memory.total,temperature.gpu --format=csv,noheader,nounits`；AMD 读 `/sys/class/drm/card*/device/gpu_busy_percent` | 利用率 %、显存 used/total MB、温度 °C；无卡则隐藏 | 2 s（仅存在 GPU 时） |
| 公网出带宽 Mbps | `/proc/net/dev` 配置接口（默认 `eth0`） | `Δtx_bytes × 8 / 1_000_000 / Δt` | 1 s |
| 内网出带宽 Mbps | `/proc/net/dev` 配置接口（默认 `tailscale0`） | 同上；单物理网卡 eth0 同时承载 VPC/公网/Tailscale 外层，按接口口径展示并在文档/界面标注，后续可换 nftables/云监控口径 | 1 s |
| 磁盘使用 | `statvfs` 真实挂载文件系统（`ext4`/`xfs`/`btrfs`/`vfat` 等；跳过伪文件系统与重复挂载） | 已用/总量/百分比；本机示例 `/` 35G/59G 62% | 5 s |
| 磁盘读/写流量 KB/s | `/proc/diskstats` 整盘（跳过分区、loop、ram、sr） | `Δsectors × 512 / 1024 / Δt` | 1 s |
| IO 等待时间 ms（await） | `/proc/diskstats` | `(Δms_reading + Δms_writing) / Δ(reads + writes)`（含排队时间；可附读写分项） | 1 s |
| IO 服务时间 ms（svctm） | `/proc/diskstats` | `Δms_doing_IO / Δ(reads + writes)`（近似口径，同 iostat 历史定义；界面标注 svctm） | 1 s |
| IO 繁忙比率 %（busy） | `/proc/diskstats` | `Δms_doing_IO / Δwall_ms × 100`（同 iostat `%util`） | 1 s |
| 服务资源 | cgroup v2 文件 | Tasks=`pids.current`；%CPU=`Δusage_usec / (Δt×1e6) × 100`（可超 100，同 cgtop）；Memory=`memory.current`；Input/s=`Δio.stat rbytes / Δt`；Output/s=`Δio.stat wbytes / Δt`（字节/秒，格式化为 B/s、KB/s、MB/s） | 2 s |

说明：

- `/proc/diskstats` 字段顺序：4 reads completed、6 sectors read、7 ms reading、8 writes completed、10 sectors written、11 ms writing、13 ms doing IOs、14 weighted ms doing IOs。
- 公式实现后须与同时间窗 `iostat -dx`（`rkB/s`、`wkB/s`、`r_await/w_await` 加权、`%util`）交叉校验。
- 服务表覆盖活跃 systemd 服务单元与 Docker cgroup scope；Docker 容器名后续可解析（先显示 12 位 ID 或短名）。默认按 `%CPU` 降序，支持按 CPU/内存/IO 切换排序；只显示 `Tasks > 0` 的 cgroup，排除 `.slice` 中间节点。

## 7. 终端界面与双语

- 页面（`1/2/3` 切换）：
  1. **总览 / Overview**：CPU、内存（含 Swap）、GPU（如有）、公网出、内网出、磁盘核心指标，每项显示当前值 + Braille 折线 + min/max；
  2. **服务 / Services**：资源表（Service、Tasks、%CPU、Memory、Input/s、Output/s），可排序/滚动；详情可显示单服务小折线；
  3. **磁盘详情 / Disk Details**：每块物理盘或挂载点的读/写、await、svctm、busy% 大折线图。
- 折线：Braille 画布（每字符 2×4 点），Y 轴自动缩放并显示 min/max/当前值；X 轴为最近窗口（`←/→` 切换 60s / 5min / 15min）；阈值线/超阈值变红；1 秒刷新；异常/无数据时给出 `--`，不显示伪造数据。
- 按键：`1/2/3` 切页；`←/→` 时间窗口；`l` 中英切换；`p` 暂停采集显示；`r` 清空当前窗口；`?` 帮助；`q` 退出。
- 双语文案：`i18n.c` 内置 zh/en 字典，`language = zh|en`；全部标签、帮助、错误、告警文本双语；UTF-8 输出；`setlocale(LC_ALL, "")` 后使用 `wcwidth()` 计算显示宽度，测试 80×24 / 120×30 与中英切换对齐。
- 颜色：curses `init_pair`；终端不支持颜色时退化单色，不崩溃。

## 8. 配置

路径：`~/.config/mtrtool/config.ini`（可用 `--config` 覆盖）。优先级：命令行 > 环境变量 > 配置文件 > 内置默认值。

示例文件 `config.example.ini` 包含：

```ini
[general]
language = zh

[sampling]
interval_seconds = 1
history_seconds = 900
disk_usage_seconds = 5
services_seconds = 2

[network]
public_interfaces = eth0
internal_interfaces = tailscale0

[alerts]
enabled = false

[alerts.feishu]
# 建议用环境变量 MTRTOOL_FEISHU_WEBHOOK 注入，避免密钥进仓库
webhook =
# 可选签名密钥（环境变量 MTRTOOL_FEISHU_SECRET）
secret =
timeout_seconds = 5

[rules.cpu]
enabled = true
warn = 85
crit = 95
for_seconds = 60
cooldown_seconds = 900

[rules.memory]
enabled = true
warn = 85
crit = 92
for_seconds = 30
cooldown_seconds = 900

[rules.swap]
enabled = true
warn = 80
crit = 90
for_seconds = 60
cooldown_seconds = 900

[rules.disk]
enabled = true
warn = 85
crit = 90
for_seconds = 60
cooldown_seconds = 900

[rules.io_busy]
enabled = true
warn = 85
crit = 95
for_seconds = 60
cooldown_seconds = 900

[rules.await]
enabled = true
warn = 100
crit = 500
for_seconds = 60
cooldown_seconds = 900
```

- 解析器：`[section]`、`key = value`、`#`/`;` 注释、行尾空白、简单引号支持；未知键警告、非法值报错并指出行号。
- 安全：若配置文件含非空 webhook/secret 且权限允许 group/other 读取（`mode & 077 != 0`），提示风险（不自动修改权限）；日志/UI 不打印完整 webhook/secret。

## 9. 告警与飞书

- 规则：每个规则包含 `enabled`、`warn`、`crit`、`for_seconds`、`cooldown_seconds`。状态机：
  - `OK → PENDING`：首次越过阈值；持续 `for_seconds` 后进入 `FIRING(WARN/CRIT)` 并发送；
  - `WARN/CRIT` 升级：立即（或按实现约定持续极短）发送升级告警；降到阈值以下回到 `OK`（可配置恢复通知，默认发送一次恢复消息）；
  - 冷却：同一规则同一级别在 `cooldown_seconds` 内不重复发送，除非级别升级；
  - 滞回：为避免抖动，恢复判定使用 `value <= warn`（CRIT 降回 WARN 用 `value <= crit`），`for_seconds` 仅用于进入告警，不等同于冷却。
- 飞书消息：POST 自定义机器人 webhook；JSON `msg_type: "text"`，`content.text` 包含：主机名、规则名（中英按 language）、级别、当前值、阈值、持续时长、时间戳；测试命令 `mtrtool test-feishu` 发送一条测试消息并打印结果。开启签名时按飞书规则：`string_to_sign = timestamp + "\n" + secret`，HMAC-SHA256 后 Base64，JSON 附 `timestamp` 与 `sign`（见 https://open.feishu.cn/document/uktmuktmuktm/uctm5yjl3eto24ynxkjn）。
- 发送方式：`fork` + `exec /usr/bin/curl --silent --show-error --max-time <timeout> -X POST -H 'Content-Type: application/json' --data-binary @- <webhook>`，stdin 传 JSON；父进程异步回收子进程，失败只写 stderr（事件日志后置，v1 不落盘）。
- 不自动杀进程/不自动修复；内存防护后续可接 systemd-oomd/earlyoom/oomd，mtrtool 只负责预警和告警。

## 10. 性能与资源约束

- 目标：RSS < 10 MB（预计 2–5 MB），CPU < 0.5% 单核（1 秒采样），二进制 < 300 KB；无第三方运行时依赖。
- 热路径不 fork/exec、不动态分配（初始化后固定环形缓冲）；`curl` 仅告警/测试时 fork；GPU 不存在时零子进程。
- `mtrtool watch` systemd 用户服务建议配置：`Nice=10`、`MemoryMax=64M`、`Restart=on-failure`、`RestartSec=5`。
- 不写磁盘（不落历史数据），除读取配置外无文件写入；TUI 进入 alternate screen，退出恢复终端。

## 11. 测试与验收

- 单元测试（stdlib + C 断言；`make test` 用 `-fsanitize=address,undefined` 跑）：INI 解析与默认值/错误行号、i18n 切换、UTF-8 宽度、Braille 画布尺寸/数据映射、环形缓冲与 Δ 公式（含计数器回退）、服务排序。
- 公式校验：同窗口对照 `iostat -dx`、`systemd-cgtop`、`/proc/stat` 与 `free`；记录差异。
- 手工验证：真实终端 80×24 / 120×30 下 TUI 三页、折线、中英切换、resize、`q` 退出恢复；`watch` 用 systemd 用户服务跑 60 秒并记录 RSS/CPU；`test-feishu` 用维护者真实 webhook 验证（仓库不放任何真实 webhook/secret）。
- 交付证据：diff 范围、`make` / `make test` 原始输出、未实现/未测项。

## 12. 里程碑

- **v0.1（当前）**：架构方案 + 仓库骨架（Makefile、目录、配置示例、systemd 单元、README、LICENSE、CLI/i18n/配置解析/Braille 画布基础与单元测试；采集/UI/告警/飞书为待实现模块）。
- **v0.2**：全部采集器 + `metrics` 环形缓冲 + TUI 三页折线图 + 中英切换。
- **v0.3**：告警状态机 + 飞书发送/签名 + `watch` + `test-feishu` + systemd 单元实测。
- **后续**：事件日志、Docker 容器名映射、nftables/云监控带宽口径、多机/Web UI（另行设计）。

## 13. 待验证/开放项

1. 单物理网卡下公网/内网带宽按接口口径的误差与界面标注方式（需在实现后实测并说明）；
2. `svctm`/`await` 与 `iostat -dx` 的误差边界；
3. Docker 容器 cgroup 名称映射方式（`docker-<id>.scope` → 容器名）；
4. 真实终端下 ncursesw + 中文宽度与 Braille 渲染效果（Orca 终端/常见 SSH 客户端）；
5. 飞书 webhook 签名/消息格式需维护者提供真实 webhook 后实测；
6. C 方案实际 RSS/CPU 基准（如明显偏离预算再评估）。
