# mtrtool v0.4 架构方案 v0.1（v0.4a 数据底座 + v0.4b TUI 改版）

- 日期：2026-12-22
- 状态：维护者已确认（阈值保持现状；systemd 系统服务；5 页拆分；每日 10:00 报告；先 v0.4a 再 v0.4b）
- 适用仓库：https://github.com/ottolsq/mtrtool
- 目标：补上 12-18 OOM 复盘暴露的持久化/回看/每日体检缺口，同时保持极轻量（守护目标 RSS < 15 MB、CPU < 0.5% 单核、无新运行时依赖）。

## 1. 背景与目标

v0.2/v0.3 的 TUI 只能看进程内 15 分钟窗口和实时状态，进程退出即丢失；`watch` 只做阈值告警，不是默认常驻。服务器异常后无法回看过去资源状态，也无法在守护挂掉时从历史发现。

v0.4 目标：
- 常驻采集守护（`mtrtool daemon`，systemd 系统服务托管）：采集 + 历史落盘 + 阈值告警 + 事件日志 + 每日体检报告 + 采样中断检测。
- 历史可回看：默认存储 5s 原始样本 7 天；TUI 打开后既能看到历史（默认 1h）也能看实时；展示时从 5s 原始按需聚合：1h→10s、24h→1min、7d→5min。
- 每日体检报告：默认每天 10:00（本机时区）推送过去 24h 简版到飞书，并归档 30 天。
- 事件日志：告警/恢复/启停/采样中断/存储错误/日报收发等 JSONL 文本，保留 30 天。
- v0.4b（后续阶段）：5 页 TUI 改版（ANSI Shadow、黑/白/绿经典终端色、固定 Y 轴上下限、Services 加 PID/全列升降序、挂载 donut 等）。本文档定义数据底座供 v0.4b 使用。

## 2. 配置新增项

现有配置全部保留（默认阈值不变）。新增：

```ini
[storage]
enabled = true                 # false 时 daemon 只采集+告警，不落盘
dir = /var/lib/mtrtool         # 历史/事件/日报目录（可配置）
raw_interval_seconds = 5       # 原始样本间隔（秒）
raw_retention_days = 7         # 5s 原始样本保留天数
event_retention_days = 30      # 事件日志保留天数
report_retention_days = 30     # 日报归档保留天数

[report]
enabled = true
daily_time = 10:00             # 本机时区 HH:MM（00:00–23:59）

[ui]
default_range = 1h             # TUI 默认历史范围：1h / 24h / 7d（v0.4b 使用）
```

校验：`raw_interval_seconds` 1–300；保留天数 1–3650；`daily_time` 合法 HH:MM；`default_range ∈ {1h,24h,7d}`；`dir` 非空绝对路径；`language` 等既有校验不变。优先级：命令行 > 环境变量 > 配置文件 > 内置默认值；新增环境变量 `MTRTOOL_STORAGE_DIR` 可覆盖 `[storage] dir`（可选实现，文档写明）。

## 3. 存储格式：定长二进制记录文件

零第三方依赖；文件按本地日期切分，定长记录；目录结构（位于 `[storage] dir`）：

```
/var/lib/mtrtool/
├── lock                          # flock 单实例锁（当天 daemon 持有 LOCK_EX|LOCK_NB）
├── state                         # 小文本状态：last_report_date=YYYY-MM-DD 等
├── history/
│   ├── host-YYYYMMDD.bin         # 主机核心指标（每 raw_interval 秒 1 条定长记录）
│   ├── disk-<dev>-YYYYMMDD.bin   # 每块物理盘 IO 指标（定长记录）
│   ├── mount-<hash>-YYYYMMDD.bin # 每个挂载点使用率（定长记录）
│   └── svc-<hash>-YYYYMMDD.bin   # 每个活跃 cgroup 服务资源（定长记录）
├── meta/
│   ├── mounts.tsv                # hash\tmount_key\tmount 显示名\tdevice\tfstype
│   └── services.tsv              # hash\t完整 cgroup 路径\t显示名
├── events/events-YYYYMMDD.log    # JSONL 文本事件日志（30 天）
└── reports/report-YYYYMMDD-HHMM.txt  # 每日报告归档纯文本（30 天）
```

定长二进制文件共同格式：
- 文件头：magic 8 字节（每类文件独立，如 `MTRHOST1`）、`u32 version=1`、`u32 record_size`、`u32 reserved`；写入时先写头再追加记录。
- 每条记录：首字段 `int64_t epoch_seconds`（本地时间归属按写时本地日期，展示用 epoch 转本地时间）；后续为固定字段（IEEE-754 double 或小整数）。大小固定、与平台对齐一致（打包/序列化时用显式小端编码或固定布局），写入前 memcpy 到定长缓冲区，一次性 `write()` 整条记录。
- 主机记录字段建议（约 160 B）：epoch、cpu_pct、mem_used_mb、mem_total_mb、mem_util_pct、swap_used_mb、swap_total_mb、swap_util_pct、net_public_tx_mbps、net_internal_tx_mbps、disk_read_kbps、disk_write_kbps、io_await_ms、io_svctm_ms、io_busy_pct、load1、load5、load15（可选 uptime）。不可用值写 NAN。
- 磁盘记录：epoch + read_kbps、write_kbps、await_ms、svctm_ms、busy_pct；文件名用物理盘名（如 `disk-vda-YYYYMMDD.bin`）。
- 挂载记录：epoch + used_bytes、total_bytes、avail_bytes、use_pct；stale 用 NAN/标志（可用 epoch + use_pct；建议加 u32 flags）。文件名用 mount_key 的稳定哈希（如 FNV-1a 64 位十六进制）。
- 服务记录：epoch + tasks(u32)、cpu_pct、memory_bytes、input_bps、output_bps；文件名用完整 cgroup 路径的稳定哈希。
- 读取容错：忽略尾部不完整记录（崩溃/写入中断）；头部 magic/version/record_size 不匹配按损坏处理并跳过该文件（记录事件/告警不崩溃）；文件缺失按无数据处理。
- 写入：每条记录一次 write 落 OS 缓存（不每条 fsync；事件日志与报告落盘后立即 flush/fsync 可选说明）；本地午夜滚动到新日期文件；同一路径每日只追加。
- 保留清理：daemon 启动时及此后每日/每小时清理：删除超过 `raw_retention_days` 的 `history/*.bin`、超过 `event_retention_days` 的 events 文件、超过 `report_retention_days` 的 reports 文件，并清理 meta 中无对应近期文件的条目（可保留或清理，文档写明）。
- 单实例：daemon 启动时以 `flock(LOCK_EX|LOCK_NB)` 打开 `lock`；拿不到锁则输出本地化错误并退出非零（不干扰运行中的实例）。

## 4. 读取、聚合与导出

- 库 API（供 v0.4b TUI 与 `export` 使用）：按时间范围（默认 1h/24h/7d 或自定义起止）读取相关日期文件，按桶聚合：
  - 1h → 10s 桶；24h → 60s 桶；7d → 300s 桶；
  - 每桶对每指标输出 avg / min / max（缺失桶留空/gap，不伪造 0）；
  - 桶对齐：以范围起点或整点 epoch 取整（文档明确并测试）；读取仅流式扫描窗口内文件，不整文件常驻内存；不读超出范围的文件。
- 存储原始分辨率始终 5s；不落盘任何聚合结果；阈值边界/当前值保持实时采集。
- CLI：`mtrtool export --range 1h|24h|7d [--from <epoch|ISO> --to <epoch|ISO>] --type host|disk|mount|service [--name <dev|mount_key|hash>] --out <file.csv>`：输出 CSV（含表头，主机导出含全部主机列；指定类型可导对应序列）；范围非法/无数据给出本地化错误与明确退出码。`--help/--version` 保留；版本 0.4.0。
- `mtrtool report [--config <path>] [--send]`：读取存储计算过去 24h 报告并在 stdout 打印（默认不发送）；`--send` 时通过飞书发送并归档（受 webhook 配置约束），供手动验证/补发。

## 5. 常驻守护 `mtrtool daemon`

- 入口：`mtrtool daemon [--config <path>]`；`watch` 保留为兼容别名（同 daemon 行为）；`--help` 中英更新。
- 不依赖 TTY/curses；信号 `SIGINT/SIGTERM/SIGHUP` 优雅退出（退出码 0；取消并回收在途 curl/helper；打印/记录 stop 事件）。忽略 SIGPIPE。
- 启动流程：加载配置（默认文件缺失走默认值并应用 env 覆盖，保持现有行为）→ 若 `storage.enabled` 则创建目录（不可创建/不可写：本地化错误、事件不可写时 stderr，退出 1）→ 获取单实例锁 → 初始化采集 ctx 与告警规则状态（复用 v0.3 告警状态机与飞书异步发送）→ 记录 `daemon_start` 事件 → 进入事件循环。
- 事件循环：唤醒时间取最早到期：采集器调度（沿用现有 `collectors_ctx_next_due` 与 50ms 异步轮询）、历史写入（每 `raw_interval_seconds`，由独立单调时钟节拍触发，但与采样对齐：采集后写；若仍用默认 `[sampling] interval_seconds=1`，则每 5s 写一次当前快照；确保样本时间戳取实际采样时刻）、每日报告检查、信号。
- 每 `raw_interval_seconds` 写一条主机记录；同时把本周期内的有效磁盘/挂载/服务数据写入各自文件（只写有数据/可用的项；不可用写 NAN 或跳过并记录，文档明确；挂载 stale 仍记录 NAN 并带 stale 标志）；更新 meta 映射（新挂载/新服务）。
- 告警：沿用 v0.3 规则与取值（cpu/memory/swap/disk/io_busy/await），只对有限值评估；事件产生时：写事件日志（`alert_triggered`/`alert_escalated`/`alert_recovered` 等，含规则、级别、值、阈值、时间），并通过 v0.3 异步飞书发送（单在途、失败脱敏日志、继续运行）；发送成功/失败写事件日志。
- 采样中断检测：若两次历史写入间隔（单调时钟）> `raw_interval_seconds × 2.5`（或事件循环明显停滞），写 `sampling_gap` 事件（含 gap 秒数）；恢复后写 `sampling_resumed`（可选）；报告中的采样覆盖率按实际记录数/期望记录数计算。系统时间跳变（墙钟与单调钟不一致或日期回退）写 `clock_jump` 事件并避免重复/覆盖文件（文档说明）。
- 事件日志：`events/events-YYYYMMDD.log`，每行合法 JSON：`{"ts":<epoch>,"time":"ISO-8601","type":"...","level":"info|warn|error","message":"..."}`（可带规则等额外字段）；事件类型至少：`daemon_start`、`daemon_stop`、`alert_triggered`/`alert_escalated`/`alert_recovered`、`alert_send_failed`、`report_sent`/`report_failed`、`sampling_gap`、`clock_jump`、`storage_error`、`cleanup`。追加后 flush；超过 30 天清理。
- 每日体检报告：
  - 触发：本地时区每天 `daily_time`（默认 10:00）；同一本地日期只发一次（`state` 记录 `last_report_date`）；若 daemon 在当天 `daily_time` 之后首次启动且当日未发送，则补发一次（catch-up，文档写明）；`report.enabled=false` 跳过；`storage.enabled=false` 时打印/stderr 警告并跳过（无 24h 历史可算）。
  - 计算窗口：发送时刻往前 24h（可用数据不足 24h 时按实际范围并在报告中注明）；若窗口内无记录则跳过并记事件。
  - 内容（中英按 language，纯文本）：标题/主机名/本地时间戳；运行时长与 load（当前或均峰）；CPU 平均/峰值；内存 平均/峰值（MB 与 %）；Swap 平均/峰值；各挂载点当前使用率（used/total）及 24h 内峰值、较前一日（若有 48h 数据可算变化，否则注明无对比）；磁盘 IO 读写均/峰、await 峰值、busy 峰值；公网/内网出带宽 均/峰 Mbps；服务 Top 3–5（按 24h 内存或 CPU 峰值，从 svc 历史聚合；无则省略）；告警/恢复次数摘要（从 events 日志统计）；采样完整性（实际记录数/期望数、gaps 列表/次数）。
  - 发送与归档：报告文本先写 `reports/report-YYYYMMDD-HHMM.txt`，再通过飞书 webhook 发送（无 webhook 时记 `report_failed` 并写 stderr 警告，不退出）；成功后 `state.last_report_date` 更新；失败可按有限重试（如最多 3 次，间隔≥5 分钟或下次循环）避免刷屏；归档按 `report_retention_days` 清理。
- 兼容与测试性：允许注入时钟（如 `MTRTOOL_TEST_NOW_EPOCH` 仅用于测试；代码注释/文档注明测试专用）或库层注入，保证日报触发可测；复用 `MTRTOOL_CURL_PATH` fake curl；测试不得访问真实网络或写入 `/var/lib`、`/etc`。

## 6. 存储与资源预算

- 记录大小估算：host ~160 B、disk ~48 B、mount ~48 B、svc ~48 B；按 5s 每类每秒 ~20–60 B → host 约 2.8 MB/天、加磁盘/挂载/服务合计约 4–8 MB/天，7 天约 30–60 MB；current root free ~19 GB。文档给出估算。
- 守护目标：RSS < 15 MB（期望 10–15 MB），CPU < 0.5% 单核（5s 写盘 + 1s 采样 + 告警），无热路径子进程（curl 仅告警/日报时）；二进制 < 350 KB。
- systemd 系统服务（`systemd/mtrtool.service` 更新为示例）：
  ```ini
  [Unit]
  Description=mtrtool monitoring daemon
  After=network-online.target
  Wants=network-online.target
  [Service]
  User=ubuntu
  Group=ubuntu
  ExecStart=/usr/local/bin/mtrtool daemon --config /etc/mtrtool/config.ini
  Restart=always
  RestartSec=5
  StateDirectory=mtrtool
  Nice=10
  MemoryMax=64M
  EnvironmentFile=-/etc/mtrtool/feishu.env
  [Install]
  WantedBy=multi-user.target
  ```
  说明：`StateDirectory=mtrtool` 创建 `/var/lib/mtrtool` 归属 `ubuntu`；`/etc/mtrtool/config.ini` 权限 `0600 ubuntu:ubuntu`（含 webhook 时）或 webhook 放 `/etc/mtrtool/feishu.env`（root 0600，经 EnvironmentFile 注入，systemd 以 root 读取）。README 给出安装/启用命令，但 agent 不在本机执行安装（由维护者执行）。

## 7. 里程碑拆分

- **v0.4a（本阶段实现）**：配置新增项、定长二进制存储读写/滚动/保留、读取与聚合库、`export`、`report`、`daemon`（采集+存储+告警+事件+日报+采样中断）、`watch` 别名、systemd 服务单元更新、i18n、README×2、config.example、单元测试与集成测试、性能测量。
- **v0.4b（后续）**：5 页 TUI 改版（ANSI Shadow 启动页、经典黑/白/绿主题、固定 Y 轴上下限与刻度/单位、X 轴时间刻度、1h/24h/7d 历史范围 10s/1m/5m 聚合与实时拼接、断档显示、Services 加 PID/全列升降序/长名截断+选中行详情、每挂载 donut + `f` 手动刷新、帮助/按键更新）；读取 v0.4a 存储库与历史 API。

## 8. 待验证/开放项

1. 真实 systemd 系统服务安装与 7 天运行留存量（由维护者安装后观察）；
2. 真实飞书 webhook 投递日报与告警（维护者提供配置后实测）；
3. 暂不落盘原始数据时段的补采策略不做（daemon 不在时不采样）；
4. v0.4b 视觉稿（ANSI Shadow 字形、Braille 画布是否够用、80×24 是否需分页）在 v0.4b 阶段再细化。
