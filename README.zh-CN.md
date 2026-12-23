# mtrtool

[English](README.md)

面向单台 Ubuntu 24.04 的轻量终端运维工具（C11 + ncursesw）：中英双语仪表盘、Braille 折线图、常驻守护进程、定长历史存储、
JSONL 事件日志、每日体检报告与飞书 webhook 告警。仅只读采集 `/proc`、`/sys`、cgroup v2 与文件系统统计，不会杀进程或修改服务。

## 当前状态
- **v0.4a（已合并，PR #5，2026-12-23）：** 已落地数据底座：`mtrtool daemon`（`watch` 别名）、定长二进制历史 + meta、JSONL 事件、
  按本地日期保留清理、单实例/报告锁、`export` CSV、`report`、每日 24h 报告（默认本地 10:00，飞书投递 + 30 天归档）、systemd 系统
  服务示例，以及新增的 `[storage]`/`[report]`/`[ui]` 配置项。
- **当前 TUI：** v0.2/v0.3 三页 TUI 未改动，只读，仍使用内存采集与环形缓冲；5 页改版与 1h/24h/7d 历史视图属于
  **v0.4b（计划中，尚未实现）**。
- **已验证与待验证：** 测试使用 fake curl、注入时钟与 fixtures，不访问真实飞书/网络；真实 systemd 安装、7 天留存运行与
  真实飞书 webhook 投递仍需维护者验证。详见 [docs/known-issues.md](docs/known-issues.md)。

## 依赖与快速开始
- Ubuntu 24.04；构建工具 `gcc`（本机 13.3 验证）+ `make`；头文件/库 `libncurses-dev`、`libssl-dev`。
- 运行时使用系统已有的 `libncursesw6`、`libcrypto3` 与 `/usr/bin/curl`（仅在告警/报告/`test-feishu` 时调用）；仅链接
  `-lncursesw -lcrypto -lm`，无第三方运行时依赖。

```sh
make                       # 构建 ./mtrtool（-Os 且 strip 的发布二进制）
make test                  # 构建并运行单元/集成测试（工具链支持时启用 ASan+UBSan）
./mtrtool                  # TUI（需要真实 TTY 且 TERM != dumb）；`--lang en|zh` 运行时覆盖语言
./mtrtool daemon --config ~/.config/mtrtool/config.ini   # 常驻守护；`watch` 为兼容别名
./mtrtool test-feishu --config ~/.config/mtrtool/config.ini
./mtrtool report --config ~/.config/mtrtool/config.ini           # 打印过去 24h 报告
./mtrtool report --config ~/.config/mtrtool/config.ini --send    # 归档并经飞书发送
./mtrtool export --range 1h --type host --out host.csv           # 导出原始历史 CSV
```

说明：`make test` 需在仓库根目录运行（fixtures 位于 `tests/fixtures/`，临时数据在 `build/test_tmp/`），并会同时构建
`mtrtool` 供子进程集成测试使用；`--help`/`--version`（`mtrtool 0.4.0`）不需要 TTY。默认 `storage.dir=/var/lib/mtrtool` 需要
写权限（一次性运行请改临时 `[storage] dir` 或设 `enabled=false`）。退出码与 `report.err.cancel_state` 说明见
[docs/implementation.md](docs/implementation.md)。

TUI 按键（v0.2/v0.3；v0.4b 会更新）：页面 `1` 总览、`2` 服务、`3` 磁盘详情；`1/2/3` 切页；`←/→` 切换时间窗口（60s / 5min /
15min，受 `history_seconds` 限制）；`↑/↓` 滚动/选择；`l` 中英切换；`p` 暂停/恢复；`r` 清空历史并重建基线；`c/m/i` 服务排序；
`?` 可滚动帮助；`q` 退出。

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
  已解析校验但当前 TUI 未使用）；`[alerts] enabled=false`；`[alerts.feishu]` 的 `webhook`、`secret`、`timeout_seconds=5`；
  `[rules.*]`（`cpu`、`memory`、`swap`、`disk`、`io_busy`、`await`）的 `enabled/warn/crit/for_seconds/cooldown_seconds`。
- 环境变量：`MTRTOOL_FEISHU_WEBHOOK`、`MTRTOOL_FEISHU_SECRET`、`MTRTOOL_STORAGE_DIR`（非空值覆盖配置文件，默认配置缺失时也
  生效）。仅测试用变量包括 `MTRTOOL_CURL_PATH`、`MTRTOOL_TEST_NOW_EPOCH`；完整清单见 [docs/testing.md](docs/testing.md) 与
  [docs/implementation.md](docs/implementation.md)。
- 切勿提交真实 webhook/secret；若含非空 webhook/secret 的配置文件对 group/other 可读，程序仅打印警告，不会自动修改权限。

## 飞书告警与每日报告
启用告警：设置 `[alerts] enabled = true`，配置 webhook/secret（环境变量或 `0600` 配置文件），至少保留一条
`[rules.*] enabled = true`，先用 `./mtrtool test-feishu --config ~/.config/mtrtool/config.ini` 验证，再运行
`mtrtool daemon --config ...`。默认规则（阈值同时用于 TUI 着色；daemon 仅评估启用的规则）：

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

## 历史存储（v0.4a）
- 根目录默认 `/var/lib/mtrtool`（必须绝对路径，`MTRTOOL_STORAGE_DIR` 可覆盖；目录 `0700`、文件 `0600`）；
  `[storage] enabled=false` 时关闭落盘，但 daemon 仍采集和告警。`daemon`/`watch` 持有单实例锁；`report --send` 使用
  `report.lock` 串行化。
- 落盘内容：5s 原始样本写入 `history/*.bin`（默认保留 7 天）；JSONL 事件写入 `events/events-YYYYMMDD.log`，日报归档写入
  `reports/report-YYYYMMDD-HHMM.txt`（均默认保留 30 天）。daemon 启动时与之后每小时按本地日期清理
  （`(today - file_date) > retention_days` 删除）。
- 仅落盘原始样本；聚合结果与其他粒度不落盘。展示聚合（1h→10s、24h→1m、7d→5m）属于 **v0.4b**，当前 `[ui] default_range`
  未使用。daemon 停止期间不补采；按日期只追加的文件与事件日志会保留断档。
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
- 维护者尚未真实验证：systemd 安装/启停与 journalctl、真实 7 天留存运行、真实飞书 webhook 投递、真实主机时钟回退/跨午夜
  （测试使用注入时钟、fixtures 与 fake curl）。
- v0.4b TUI 改版与 1h/24h/7d 历史视图尚未实现；当前 TUI 只读且仅实时，`[ui] default_range` 尚无效果。daemon 停止期间不补采
  （设计如此）。
- v0.4a 合并时接受的已知审查限制：最终轮 4 P1 + 6 P2 + 2 P3，加上更早豁免的 10 P2 + 3 P3（合计 4 P1 + 16 P2 + 5 P3）。
  影响范围限于极端日报状态机/存储边界场景与测试细节；逐项清单与后续跟进见 [docs/known-issues.md](docs/known-issues.md)。

## 路线图与文档
- **v0.4b（下一步）：** 基于 v0.4a 存储/历史 API 的 5 页 TUI 改版：ANSI Shadow 启动页、黑/白/绿经典主题、固定 Y 轴上下限与
  单位/刻度、1h/24h/7d 历史范围 + 10s/1m/5m 聚合、实时拼接与断档显示、Services PID/全列排序/详情、每挂载 donut + `f` 刷新、
  帮助/按键更新。
- **后续：** Docker 容器名映射、nftables/云监控带宽口径、多机支持、Web UI（另行设计）。已发布版本：v0.1 骨架、v0.2 采集器 +
  三页 TUI、v0.3 告警/飞书/watch、v0.4a 数据底座；详见 [CHANGELOG.md](CHANGELOG.md)。

文档索引：[architecture.md](docs/architecture.md)（v0.2/v0.3，未改动）、[architecture-v0.4.md](docs/architecture-v0.4.md)
（已确认 v0.4 设计原文）、[implementation.md](docs/implementation.md)（存储、daemon、日报状态机、export/report、环境变量与测试
hook）、[testing.md](docs/testing.md)（测试运行、集成/PTY、测试专用 env）、[known-issues.md](docs/known-issues.md)（合并时
已知限制）、[CHANGELOG.md](CHANGELOG.md)、[`config.example.ini`](config.example.ini)、
[`systemd/mtrtool.service`](systemd/mtrtool.service)。

## 许可证
MIT License，见 [`LICENSE`](LICENSE)（`Copyright (c) 2026 ottolsq`）。
