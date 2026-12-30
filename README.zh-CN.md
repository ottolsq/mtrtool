# mtrtool

[English](README.md)

Ubuntu 24.04 轻量终端运维工具（C11 + ncursesw）：中英双语五页仪表盘、ANSI Shadow 标识、Braille 折线图、常驻守护进程、
定长历史存储、JSONL 事件、每日报告与飞书告警；仅只读采集 `/proc`、`/sys`、cgroup v2 与文件系统，不改服务/不杀进程。

## 当前状态
- **版本 0.5.10：** 五页 TUI（ANSI Shadow 启动页/logo、黑白绿主题、坐标轴/刻度/阈值、1h/24h/7d 历史/实时拼接、挂载 donut、
  服务列排序），以及 `daemon`、定长历史存储、`export`/`report`、每日飞书报告与 webhook 告警；
  0.5.6 性能优化、0.5.7 拆分与 0.5.8–0.5.10 修复，二进制 326 KB，含 `make check-docs` 与 CI。
- **已验证与待验证：** 测试用 fake curl/注入时钟/fixtures；systemd 服务（2026-12-23 起）、每日飞书（12-26/12-28 重试）与
  真实告警（12-27 CRIT+恢复）已验证；7 天留存、GPU/TTY、7d 历史与新 unit 待验证。详见 [docs/known-issues.md](docs/known-issues.md)。

## 依赖与快速开始
- Ubuntu 24.04；构建工具 `gcc` + `make`；头文件/库 `libncurses-dev`、`libssl-dev`。
- 运行时使用系统 `libncursesw6`、`libcrypto3`、glibc ≥ 2.36（DT_RELR）与 `/usr/bin/curl`（仅告警/报告/`test-feishu`）；仅链接
  `-lncursesw -lcrypto -lm`，无第三方运行时依赖。

```sh
make                       # 构建 ./mtrtool（-Os PIE/DT_RELR，326 KB）
make test                  # check-docs + 单元/集成/PTY 测试（支持时启用 ASan+UBSan）
./mtrtool                  # TUI（需要真实 TTY 且 TERM != dumb）；`--lang en|zh` 运行时覆盖语言
./mtrtool daemon --config ~/.config/mtrtool/config.ini   # 常驻守护；`watch` 为兼容别名
./mtrtool test-feishu --config ~/.config/mtrtool/config.ini
./mtrtool report --config ~/.config/mtrtool/config.ini           # 打印过去 24h 报告
./mtrtool report --config ~/.config/mtrtool/config.ini --send    # 归档并经飞书发送
./mtrtool export --range 1h --type host --out host.csv           # 导出原始历史 CSV
```

说明：`make test` 需在仓库根目录运行（fixtures `tests/fixtures/`，临时 `build/test_tmp/`），构建 `build/mtrtool_test`
（`-DMTRTOOL_TEST_HOOKS`）与 `./mtrtool`；`make check-docs` 校验 README 预算/本地链接（CI 见
`.github/workflows/ci.yml`）；`--help`/`--version`（`mtrtool 0.5.10`）无需 TTY。默认 `storage.dir` 须可写（临时 `[storage] dir` 或
`enabled=false`）；退出码见 [docs/implementation.md](docs/implementation.md)。

TUI 按键：`1`–`5` 切页（系统 / 网络与 GPU / 磁盘 / 磁盘 IO / 服务）、`←/→` 切换 1h/24h/7d 范围、`↑/↓` 选择/滚动、`l` 中英切换、
`p` 暂停、`r` 重置实时环、`f` 刷新挂载、`d` 磁盘 IO 聚合/单盘、`?` 帮助、`q` 退出；服务页排序键 `t/c/m/i/o/n/P`
（任务/%CPU/内存/输入/输出/名称/PID，同键切换升/降序；`p` 暂停）。启动页仅显示 logo/版本，任意键或约 2 秒关闭。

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

- 配置项与默认值：`[general] language=zh`（`zh`/`en`）；`[sampling] interval_seconds=1`、`history_seconds=900`（每序列点数/最大窗口）、
  `disk_usage_seconds=5`、`services_seconds=2`；`[network] public_interfaces=eth0`、`internal_interfaces=tailscale0`（逗号分隔）；
  `[storage] enabled=true`、`dir=/var/lib/mtrtool`（须绝对路径，`MTRTOOL_STORAGE_DIR` 可覆盖）、`raw_interval_seconds=5`、
  `raw_retention_days=7`、`event_retention_days=30`、`report_retention_days=30`；`[report] enabled=true`、`daily_time=10:00`（本地 `HH:MM`）；
  `[ui] default_range=1h`（1h/24h/7d，TUI 初始窗口）；`[alerts] enabled=false`；`[alerts.feishu]`：`webhook`、`secret`、
  `timeout_seconds=5`；`[rules.*]`（`cpu`、`memory`、`swap`、`disk`、`io_busy`、`await`）的 `enabled/warn/crit/for_seconds/cooldown_seconds`。
- 环境变量：`MTRTOOL_FEISHU_WEBHOOK`、`MTRTOOL_FEISHU_SECRET`、`MTRTOOL_STORAGE_DIR`（非空值覆盖配置/默认回退）。
  测试覆盖项（`MTRTOOL_CURL_PATH`、`MTRTOOL_TEST_*`、采集器路径）仅在 `build/mtrtool_test` 编译，生产 `./mtrtool` 忽略。
- 切勿提交真实 webhook/secret；含凭据且 group/other 可读的配置仅告警不改权限。外部名称在 TUI/日报/飞书/事件/CSV 中
  清洗（控制/ESC/双向符），CSV 公式前缀文本加 `'` 中和；配置/meta/事件/state/proc 有行长上限；重复配置键后值覆盖。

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

投递仅接受 `https://`，单在途 `fork`/`execve` `/usr/bin/curl`，首参 `-q`，加 `--proto =https`、`--proto-redir =https`、`--max-redirs 0`；
URL 经 stdin curl 配置（`-K -`）传入，载荷经继承 fd 传入，仅保留最小环境（PATH/代理/CA）。JSON `msg_type: "text"`；可选签名
`Base64(HMAC-SHA256(key=timestamp + "\n" + secret, msg=""))`，顶层 `timestamp`/`sign`；成功需退出码 0、HTTP 2xx 与顶层 `code: 0`/`StatusCode: 0` 的合法 JSON；失败脱敏记录。

daemon 在 `daily_time`（默认本地 10:00，每个本地日期一次，当天晚启动会补发）发送过去 24h 纯文本报告，发送前先归档到
`reports/report-YYYYMMDD-HHMM.txt`。`mtrtool report` 只打印报告、无副作用；`report --send` 归档并手动发送。投递状态由
`report-state/YYYY-MM-DD` 按日期持久记录；状态机与人工恢复步骤见 [docs/implementation.md](docs/implementation.md)。

## 历史存储与 TUI 历史视图
- 根目录默认 `/var/lib/mtrtool`（须绝对路径，`MTRTOOL_STORAGE_DIR` 可覆盖；目录 `0700`、文件 `0600`）；`enabled=false` 时不落盘但仍采集/告警。
  单实例 `lock`；`report.lock`；历史/事件写锁有界等待 200ms（超时/中断跳过写入）；数据文件须为普通文件、单硬链接、owner 一致且 group/other 不可写。
- 落盘内容：5s 原始样本写入 `history/*.bin`（默认保留 7 天）；JSONL 事件写入 `events/events-YYYYMMDD.log`，日报归档写入
  `reports/report-YYYYMMDD-HHMM.txt`（均默认保留 30 天）。daemon 启动时与之后每小时按本地日期清理
  （`(today - file_date) > retention_days` 删除）。
- 仅落盘原始样本。TUI 按需聚合：1h→10s、24h→60s、7d→300s（avg/min/max；空桶为断档，不填 0），图表页每 5s 刷新窗口并拼接 1s 实时环；
  `[ui] default_range` 决定初始窗口。
- 守护未运行、存储禁用/不可读或历史短于窗口时，历史页（1 系统 / 2 网络与 GPU / 4 磁盘 IO）显示本地化提示并继续实时折线（不伪造数据）；
  GPU 仅实时、不落盘、停止不补采。
- 目录布局、二进制格式、事件、export/report 语义与安全规则见 [docs/implementation.md](docs/implementation.md)；设计文档见
  [docs/architecture-v0.4.md](docs/architecture-v0.4.md)。

## systemd 系统服务
[`systemd/mtrtool.service`](systemd/mtrtool.service) 是示例 unit（仓库不负责安装）：`User=ubuntu` 运行
`/usr/local/bin/mtrtool daemon --config /etc/mtrtool/config.ini`；`StateDirectory=mtrtool`（`/var/lib/mtrtool`）、`Restart=always`、
`KillMode=mixed`（仅 SIGTERM 主进程，强制停止清理 cgroup）、`MemoryMax=64M`、`Nice=10`、`EnvironmentFile=-/etc/mtrtool/feishu.env`，
沙箱（`NoNewPrivileges`、空 capability、`ProtectSystem=strict`+`ReadWritePaths=/var/lib/mtrtool`、`ProtectHome`、`PrivateTmp`、`UMask=0077`、
`StateDirectoryMode=0700`、内核/cgroup/地址族/W^X/原生架构；无 `PrivateDevices`）；自定义 `[storage] dir`/`MTRTOOL_STORAGE_DIR` 在
`/var/lib/mtrtool` 外须加 `ReadWritePaths=<dir>` drop-in，勿放宽默认加固。步骤：

1. 构建并安装：`make && sudo install -m 0755 mtrtool /usr/local/bin/mtrtool`。
2. 准备配置：`sudo install -d -o root -g ubuntu -m 0750 /etc/mtrtool`，再
   `sudo install -o root -g ubuntu -m 0640 config.example.ini /etc/mtrtool/config.ini`（或 `ubuntu:ubuntu 0600`）；
   按需编辑 `language`、`[storage]`、`[report]`、`[alerts]` 与阈值。
3. 可选密钥文件：`/etc/mtrtool/feishu.env`（`root:root 0600`，用 `umask 077` 写入），内容为
   `MTRTOOL_FEISHU_WEBHOOK=...` 与可选的 `MTRTOOL_FEISHU_SECRET=...`；systemd 以 root 读取后再降权。
4. 先验证发送：`mtrtool test-feishu --config /etc/mtrtool/config.ini`（可加 `--lang`）。
5. 安装并启动：`sudo install -m 0644 systemd/mtrtool.service /etc/systemd/system/mtrtool.service`，然后
   `sudo systemctl daemon-reload && sudo systemctl enable --now mtrtool.service`（重装并 `daemon-reload`）。
6. 查看状态/日志：`sudo systemctl status mtrtool.service`、`journalctl -u mtrtool.service -f`。启动日志为
   `mtrtool daemon started: host=... rules=N storage=<dir>` 并写 `daemon_start` 事件；SIGINT/SIGTERM/SIGHUP 优雅停止并退出 0。

`report-state` 人工处理：先核实飞书。已送达切勿删除 `report-state/YYYY-MM-DD`；仅在 daemon 停止且无并发发送时可持久化送达水位；
确认未送达且无并发发送时删除该日期记录以允许重试。旧版 `report.pending` 自动迁移；详见 [docs/implementation.md](docs/implementation.md)。

## 已知限制
- 已验证（2026-12-23 起）：systemd 服务、每日飞书报告（12-26/12-28 重试）与真实告警（12-27 CRIT+恢复）；待验证：7 天留存、GPU、
  真实 TTY、7d 历史、时钟回退/跨午夜及新 systemd 沙箱。GPU 仅实时、停止不补采；已知问题见 [docs/known-issues.md](docs/known-issues.md)。

## 路线图与文档
- **后续：** 事件日志增强、Docker 容器名映射、nftables/云监控带宽口径、多机支持、Web UI（另行设计）。已发布版本：v0.1 骨架、
  v0.2 采集器 + 三页 TUI、v0.3 告警/飞书/watch、v0.4a 数据底座、v0.4b TUI（0.5.0–0.5.10）；详见 [CHANGELOG.md](CHANGELOG.md)。

文档索引：[architecture.md](docs/architecture.md)、[architecture-v0.4.md](docs/architecture-v0.4.md)、
[implementation.md](docs/implementation.md)（存储/daemon/日报/export/TUI/env）、[testing.md](docs/testing.md)（测试/PTY/env）、
[known-issues.md](docs/known-issues.md)（已知问题与技术债）、[CHANGELOG.md](CHANGELOG.md)、[`config.example.ini`](config.example.ini)、
[systemd](systemd/mtrtool.service)。

## 许可证
MIT License，见 [`LICENSE`](LICENSE)（`Copyright (c) 2026 ottolsq`）。
