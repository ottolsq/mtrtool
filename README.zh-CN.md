# mtrtool

[English](README.md)

面向单台 Ubuntu 24.04 的轻量终端运维工具（C11 + ncursesw）：中英双语五页仪表盘、ANSI Shadow 启动页/标识、带坐标轴的 Braille 折线图、常驻守护进程、
定长历史存储、JSONL 事件日志、每日体检报告与飞书 webhook 告警。仅只读采集 `/proc`、`/sys`、cgroup v2 与文件系统统计，不会杀进程或修改服务。

## 当前状态
- **v0.4b / 版本 0.5.1（本次交付）：** 五页 TUI 改版——ANSI Shadow 启动页/logo（固定主题：黑底、白/绿强调、警告黄/严重红/暗灰坐标轴）、系统、
  网络与 GPU、磁盘（每挂载点 Braille donut + `f` 手动刷新）、磁盘 IO（聚合或 `d` 切换单盘）、服务（PID、全部列升降序排序、长名 `…`
  截断 + 选中完整名称/cgroup 路径详情）。折线图包含 X 时间刻度、Y nice 刻度与单位、固定资源上下限（CPU/内存%/Swap%/磁盘/IO busy
  0–100%，内存/Swap 使用量 0–总量）、阈值线/标注、当前/min/max/avg 摘要，并在 1h/24h/7d 历史（10s/1m/5m 聚合）上拼接实时数据、断档留空。
  `?` 可滚动帮助包含 logo、全部按键、时间窗口与系统信息；`l` 实时中英切换。0.5.1 TUI 小修移除启动页/帮助页标语、启动页按键提示与
  帮助页版本改版描述（仅保留 `mtrtool 0.5.1`）、帮助滚动到顶部/底部边界时不再重绘，并让历史状态提示只出现在依赖历史的页面（1/2/4），
  第 3、5 页保留各自状态提示。
- **v0.4a（已合并，PR #5，2026-12-23）：** 数据底座：`mtrtool daemon`（`watch` 别名）、定长二进制历史 + meta、JSONL 事件、按本地日期
  保留清理、单实例/报告锁、`export` CSV、`report`、每日 24h 报告（默认本地 10:00，飞书投递 + 30 天归档）、systemd 系统服务示例，以及
  `[storage]`/`[report]`/`[ui]` 配置项。
- **已验证与待验证：** 测试使用 fake curl、注入时钟、fixtures 与工作区临时目录，不访问真实飞书/网络；真实 systemd 安装、7 天留存运行、
  真实飞书投递、真实 GPU 硬件与真实长时间 7d 历史仍需维护者验证。详见 [docs/known-issues.md](docs/known-issues.md)。

## 依赖与快速开始
- Ubuntu 24.04；构建工具 `gcc`（本机 13.3 验证）+ `make`；头文件/库 `libncurses-dev`、`libssl-dev`。
- 运行时使用系统已有的 `libncursesw6`、`libcrypto3` 与 `/usr/bin/curl`（仅在告警/报告/`test-feishu` 时调用）；仅链接
  `-lncursesw -lcrypto -lm`，无第三方运行时依赖。

```sh
make                       # 构建 ./mtrtool（-Os 且 strip 的发布二进制）
make test                  # 构建并运行单元/集成/PTY 测试（工具链支持时启用 ASan+UBSan）
./mtrtool                  # TUI（需要真实 TTY 且 TERM != dumb）；`--lang en|zh` 运行时覆盖语言
./mtrtool daemon --config ~/.config/mtrtool/config.ini   # 常驻守护；`watch` 为兼容别名
./mtrtool test-feishu --config ~/.config/mtrtool/config.ini
./mtrtool report --config ~/.config/mtrtool/config.ini           # 打印过去 24h 报告
./mtrtool report --config ~/.config/mtrtool/config.ini --send    # 归档并经飞书发送
./mtrtool export --range 1h --type host --out host.csv           # 导出原始历史 CSV
```

说明：`make test` 需在仓库根目录运行（fixtures 位于 `tests/fixtures/`，临时数据在 `build/test_tmp/`），并会同时构建
`mtrtool` 供子进程/PTY 集成测试使用；`--help`/`--version`（`mtrtool 0.5.1`）不需要 TTY。默认 `storage.dir=/var/lib/mtrtool` 需要
写权限（一次性运行请改临时 `[storage] dir` 或设 `enabled=false`）。退出码与 `report.err.cancel_state` 说明见
[docs/implementation.md](docs/implementation.md)。

TUI 按键（v0.4b）：`1`–`5` 系统 / 网络与 GPU / 磁盘 / 磁盘 IO / 服务；`←/→` 切换时间范围 1h / 24h / 7d；`↑/↓` 选择/滚动；`l`
实时中英切换；`p` 暂停/恢复（冻结显示与采样）；`r` 重置实时基线与实时环（历史继续显示，不修改历史存储文件）；`f` 立即刷新挂载使用
（另有 5s 自动刷新）；`d` 在磁盘 IO 页切换聚合/每块物理盘；服务页 `t/c/m/i/o/n/P` 按 任务/%CPU/内存/输入/输出/名称/PID 排序（再按同键
切换升/降序；`p` 仍为暂停）；`?` 打开可滚动帮助（`↑/↓`/`PgUp/PgDn`/`j/k` 滚动，`l` 在帮助内切换语言，其他键关闭；滚动到
顶部/底部边界继续按键不再重绘）；`q` 退出并恢复终端/光标（SIGINT/SIGTERM 同样恢复）。启动时显示 ANSI Shadow logo 与版本行启动页
（无提示文字），可按任意键或约 2 秒后进入主界面。

## 配置
- 用户路径 `~/.config/mtrtool/config.ini`（或 `--config <path>`）；systemd 服务实际使用 `/etc/mtrtool/config.ini`。优先级：
  命令行 > 环境变量 > 配置文件 > 内置默认值。默认配置不存在时回退内置默认值；显式 `--config` 缺失或非法会报错并非零退出。
  完整示例见 [`config.example.ini`](config.example.ini)。

```ini
[storage]
enabled = true
dir = /var/lib/mtrtool
[report]
enabled = true
daily_time = 10:00
[ui]
default_range = 1h
[alerts]
enabled = false
[alerts.feishu]
webhook =
secret =
timeout_seconds = 5
```

- 配置项与默认值：`[general] language=zh`（`zh`/`en`）；`[sampling] interval_seconds=1`、`history_seconds=900`（每序列点数与
  最大图表窗口）、`disk_usage_seconds=5`、`services_seconds=2`；`[network] public_interfaces=eth0`、
  `internal_interfaces=tailscale0`（逗号分隔）；`[storage] enabled=true`、`dir=/var/lib/mtrtool`（必须绝对路径，
  `MTRTOOL_STORAGE_DIR` 可覆盖）、`raw_interval_seconds=5`、`raw_retention_days=7`、`event_retention_days=30`、
  `report_retention_days=30`；`[report] enabled=true`、`daily_time=10:00`（本地 `HH:MM`）；`[ui] default_range=1h`（1h/24h/7d，
  决定 TUI 启动时的历史窗口）；`[alerts] enabled=false`；`[alerts.feishu]` 的 `webhook`、`secret`、`timeout_seconds=5`；
  `[rules.*]`（`cpu`、`memory`、`swap`、`disk`、`io_busy`、`await`）的 `enabled/warn/crit/for_seconds/cooldown_seconds`。
- 环境变量：`MTRTOOL_FEISHU_WEBHOOK`、`MTRTOOL_FEISHU_SECRET`、`MTRTOOL_STORAGE_DIR`（非空值覆盖配置文件，默认配置缺失时也
  生效）。仅测试用变量包括 `MTRTOOL_CURL_PATH`、`MTRTOOL_TEST_NOW_EPOCH` 与采集器路径覆盖；完整清单见 [docs/testing.md](docs/testing.md) 与
  [docs/implementation.md](docs/implementation.md)。
- 切勿提交真实 webhook/secret；若含非空 webhook/secret 的配置文件对 group/other 可读，程序仅打印警告，不会自动修改权限。

## 飞书告警与每日报告
启用告警：设置 `[alerts] enabled = true`，配置 webhook/secret（环境变量或 `0600` 配置文件），至少保留一条
`[rules.*] enabled = true`，先用 `./mtrtool test-feishu --config ~/.config/mtrtool/config.ini` 验证，再运行
`mtrtool daemon --config ...`。默认规则（阈值同时用于 TUI 数值/参考线着色；daemon 仅评估启用的规则）：

| 规则 | WARN | CRIT | `for_seconds` | `cooldown_seconds` |
|---|---|---|---|---|
| `cpu` | 85% | 95% | 60 | 900 |
| `memory` | 85% | 92% | 30 | 900 |
| `swap` | 80% | 90% | 60 | 900 |
| `disk` | 85% | 90% | 60 | 900 |
| `io_busy` | 85% | 95% | 60 | 900 |
| `await` | 100 ms | 500 ms | 60 | 900 |

级别为 OK / WARN / CRIT。持续超过阈值 `for_seconds` 后进入 FIRING（WARN 或 CRIT）；升级到 CRIT 绕过冷却；恢复使用滞回
（`value <= warn`；CRIT 在 `<= crit` 时降回 WARN）；同级重发遵守 `cooldown_seconds`；禁用规则与非有限值不会触发或恢复。

投递使用单在途 `fork`/`exec` `/usr/bin/curl`（不链接 libcurl）。载荷为 JSON `msg_type: "text"`；可选签名为
`Base64(HMAC-SHA256(secret, timestamp + "\n" + secret))`，顶层带 `timestamp`/`sign`。成功条件为 curl 退出码 0 且 stdout 是
完整合法 UTF-8 JSON 对象，顶层数值 `code: 0` 或 `StatusCode: 0`；失败仅记录简短脱敏原因，从不输出完整 webhook/secret。

daemon 在 `daily_time`（默认本地 10:00，每个本地日期一次，当天晚启动会补发）发送过去 24h 纯文本报告，发送前先归档到
`reports/report-YYYYMMDD-HHMM.txt`。`mtrtool report` 只打印报告、无副作用；`report --send` 归档并手动发送。投递状态由
`report-state/YYYY-MM-DD` 按日期持久记录；状态机与人工恢复步骤见 [docs/implementation.md](docs/implementation.md)。

## 历史存储（v0.4a）与 TUI 历史视图（v0.4b）
- 根目录默认 `/var/lib/mtrtool`（必须绝对路径，`MTRTOOL_STORAGE_DIR` 可覆盖；目录 `0700`、文件 `0600`）；
  `[storage] enabled=false` 时关闭落盘，但 daemon 仍采集和告警。`daemon`/`watch` 持有单实例锁；`report --send` 使用
  `report.lock` 串行化。
- 落盘内容：5s 原始样本写入 `history/*.bin`（默认保留 7 天）；JSONL 事件写入 `events/events-YYYYMMDD.log`，日报归档写入
  `reports/report-YYYYMMDD-HHMM.txt`（均默认保留 30 天）。daemon 启动时与之后每小时按本地日期清理
  （`(today - file_date) > retention_days` 删除）。
- 仅落盘原始样本。TUI 通过既有 history API 按需聚合读取：1h→10s、24h→60s、7d→300s 桶（avg/min/max；空桶保留为空档，不填 0）；
  启动/切换范围时加载所选窗口，图表页可见时每 5s 刷新该窗口，并用实时 1s 环形缓冲拼接最新尾段。`[ui] default_range` 决定初始窗口。
- 若守护未运行、存储被禁用/不可读、或历史短于所选窗口，依赖历史的页面（1 系统 / 2 网络与 GPU / 4 磁盘 IO）给出本地化状态提示并
  继续显示实时折线（不伪造数据；不可用值显示 `--`）；第 3 页磁盘与第 5 页服务为纯实时页面，始终保留各自提示（挂载提示、排序键
  提示）；帮助浮层仍显示历史状态说明。GPU 历史未落盘（v0.4a 记录格式无 GPU 字段），GPU 图仅显示本次运行的实时数据。
- 目录布局、二进制格式、事件、export/report 语义与安全规则见 [docs/implementation.md](docs/implementation.md)；设计文档见
  [docs/architecture-v0.4.md](docs/architecture-v0.4.md)。

## systemd 系统服务
[`systemd/mtrtool.service`](systemd/mtrtool.service) 是系统服务示例（仓库不负责安装）。它以 `User=ubuntu` 运行
`/usr/local/bin/mtrtool daemon --config /etc/mtrtool/config.ini`，包含 `StateDirectory=mtrtool`（创建归属 `ubuntu:ubuntu` 的
`/var/lib/mtrtool`）、`Restart=always`、`KillMode=process`、`MemoryMax=64M`、`Nice=10` 与
`EnvironmentFile=-/etc/mtrtool/feishu.env`。维护者安装步骤：

1. 构建并安装：`make && sudo install -m 0755 mtrtool /usr/local/bin/mtrtool`。
2. 准备配置：`sudo install -d -o root -g ubuntu -m 0750 /etc/mtrtool`，再
   `sudo install -o root -g ubuntu -m 0640 config.example.ini /etc/mtrtool/config.ini`（或 `ubuntu:ubuntu 0600`）；
   按需编辑 `language`、`[storage]`、`[report]`、`[alerts]` 与阈值。
3. 可选密钥文件：`/etc/mtrtool/feishu.env`（`root:root 0600`，用 `umask 077` 写入），内容为
   `MTRTOOL_FEISHU_WEBHOOK=...` 与可选的 `MTRTOOL_FEISHU_SECRET=...`；systemd 以 root 读取后再降权。
4. 先验证发送：`mtrtool test-feishu --config /etc/mtrtool/config.ini`（需要时加 `--lang en` 或 `zh`）。
5. 安装并启动：`sudo install -m 0644 systemd/mtrtool.service /etc/systemd/system/mtrtool.service`，然后
   `sudo systemctl daemon-reload && sudo systemctl enable --now mtrtool.service`。
6. 查看状态/日志：`sudo systemctl status mtrtool.service`、`journalctl -u mtrtool.service -f`。启动日志为
   `mtrtool daemon started: host=... rules=N storage=<dir>` 并写 `daemon_start` 事件；SIGINT/SIGTERM/SIGHUP 优雅停止并退出 0。

`report-state` 人工处理：先在飞书核实。若已送达，切勿删除 `report-state/YYYY-MM-DD`；仅在停止 daemon 且确认无并发发送时
才可持久化送达水位。若确认未送达且无并发发送，删除该日期记录以允许重试。旧版中间格式 `report.pending`（合并前已被按日期
记录取代）表示未确认发送，请人工核对处理。详见 [docs/implementation.md](docs/implementation.md)。

## 已知限制
- 维护者尚未真实验证：systemd 安装/启停与 journalctl、真实 7 天留存运行、真实飞书 webhook 投递、真实 GPU 硬件、真实 7d 历史数据量、
  真实主机时钟回退/跨午夜（测试使用注入时钟、fixtures、fake curl 与合成 PTY 历史文件）。
- GPU 历史未落盘（v0.4a 落盘格式无 GPU 字段），GPU 图仅实时；daemon 停止期间不补采（设计如此）；TUI 每 5s 通过既有聚合 API
  重读所选窗口（受原始保留期约束）。
- v0.4a 合并时接受的已知审查限制（4 P1 + 16 P2 + 5 P3）仍记录在 [docs/known-issues.md](docs/known-issues.md)；v0.4b 未改动
  daemon/存储/日报/export 状态机。

## 路线图与文档
- **v0.4b（已实现，版本 0.5.0；TUI 小修 0.5.1）：** 五页 TUI 改版、ANSI Shadow 启动页/logo、经典黑白绿固定主题、坐标轴/单位/刻度、1h/24h/7d 历史与
  实时拼接/断档、Services PID/全列升降序/详情、挂载 donut + `f` 刷新、帮助/按键更新。
- **后续：** 事件日志增强、Docker 容器名映射、nftables/云监控带宽口径、多机支持、Web UI（另行设计）。已发布版本：v0.1 骨架、v0.2 采集器 +
  三页 TUI、v0.3 告警/飞书/watch、v0.4a 数据底座、v0.4b TUI；详见 [CHANGELOG.md](CHANGELOG.md)。

文档索引：[architecture.md](docs/architecture.md)（v0.2/v0.3，未改动）、[architecture-v0.4.md](docs/architecture-v0.4.md)
（已确认 v0.4 设计原文）、[implementation.md](docs/implementation.md)（存储、daemon、日报状态机、export/report、TUI、环境变量与测试
hook）、[testing.md](docs/testing.md)（测试运行、集成/PTY、测试专用 env）、[known-issues.md](docs/known-issues.md)（v0.4a 合并时
已知限制）、[CHANGELOG.md](CHANGELOG.md)、[`config.example.ini`](config.example.ini)、
[`systemd/mtrtool.service`](systemd/mtrtool.service)。

## 许可证
MIT License，见 [`LICENSE`](LICENSE)（`Copyright (c) 2026 ottolsq`）。
