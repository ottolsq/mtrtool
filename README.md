# mtrtool

[English](README.en.md)

极轻量、零第三方运行时依赖的 Ubuntu 单机终端运维工具（C11 + ncursesw，中英双语，Braille 折线图，飞书 Webhook 告警）。

- 架构文档：[`docs/architecture.md`](docs/architecture.md)
- 许可证：MIT（见 [`LICENSE`](LICENSE)）

## 项目简介与当前状态

`mtrtool` 面向 2 vCPU / 3.6 GiB RAM 的 Ubuntu 24.04 单机场景，目标是在低开销下提供 CPU、内存/Swap、GPU（如有）、公网/内网出带宽、磁盘使用与 IO、服务资源表的终端仪表盘，并支持阈值告警与飞书通知。

**当前阶段：v0.1 架构 + 仓库骨架（skeleton only）。** 采集器、TUI、告警与飞书发送尚未实现，不会伪造数据。

已经可用：

- `Makefile`：`make` 构建仓库根目录的 `mtrtool`（`build/obj/*.o`），`-std=c11 -O2 -Wall -Wextra -Werror` 零警告；`make test` 在工具链支持时使用 ASan + UBSan 构建并运行单元测试；`make clean`。
- CLI 解析：`--help`/`-h`、`--version`、`--lang zh|en`、`--config <path>`、子命令 `tui`（默认）/`watch`/`test-feishu`；帮助与版本不需要 TTY，退出码 0；错误提示双语。
- 配置解析：`src/config.c` 实现 INI 解析（`[section]`、`key = value`、`#`/`;` 整行注释与安全行尾注释、空白裁剪、成对单/双引号、行号错误、未知键/未知段警告）、默认值、范围校验、`MTRTOOL_FEISHU_WEBHOOK`/`MTRTOOL_FEISHU_SECRET` 覆盖，以及含密钥配置文件权限过宽的警告（不建议自动改权限，仅提示）。
- 双语字符串表：`src/i18n.c`（`i18n_set_lang` / `i18n_get`，默认 zh，未知 key 返回 key 本身）。
- 基础工具：UTF-8 显示宽度（`wcwidth`，CJK=2，非法字节安全处理）；`format_bytes` / `format_rate` / `format_ms`。
- Braille 画布与折线图：`src/charts.c` 提供 2×4 子像素 Braille 画布与 `braille_chart_render`，自动缩放、空/单点/平线/NaN 安全处理。
- 指标数据结构与辅助：`src/metrics.h/.c` 定义快照、磁盘、服务记录、环形缓冲 `metric_ring_*` 与计数器 `counter_delta`（计数回退时丢弃样本并重建基线）。
- 单元测试：`tests/test_unit.c` 覆盖配置解析/默认值/环境变量/行号错误、i18n 切换、UTF-8 宽度、格式化、Braille 画布与折线、环形缓冲与 Δ 公式、占位模块返回未实现。
- 示例与配置：`config.example.ini`、`systemd/mtrtool.service`、`LICENSE`、`docs/architecture.md`（架构文档原文副本）。

仍为占位（stub，调用返回 `MTRTOOL_ERR_NOT_IMPLEMENTED`，CLI 子命令向 stderr 输出本地化“v0.1 骨架尚未实现”并以非零码 2 退出）：

- `src/collectors.c`：CPU/内存/网络/磁盘/磁盘使用/服务/GPU 采集器。
- `src/ui.c`：ncursesw TUI 三页面与按键交互。
- `src/alerts.c`：告警状态机与 `watch` 常驻循环。
- `src/feishu.c`：飞书 JSON 构造、HMAC 签名、`curl` 发送、`test-feishu`。

## 依赖与构建环境

- 构建工具：`gcc`（本机 13.3）、`make`。
- 头文件/库：`libncurses-dev`（Ubuntu 官方包，提供 `/usr/include/ncurses.h` 与 `-lncursesw`）、libcrypto（`libssl-dev` 已存在，链接 `-lcrypto`）。
- 运行时：使用系统已有的 `libncursesw6`、`libcrypto3` 与 `/usr/bin/curl`（飞书 webhook 发送用），**不新增运行时依赖**。本阶段不安装任何包、不修改系统文件。

## 构建、测试与运行

```sh
make
make test
./mtrtool --help
./mtrtool --version
./mtrtool --lang en --help
```

说明：`make test` 需要从仓库根目录执行（测试读取 `tests/fixtures/`）。默认子命令为 `tui`，当前版本会输出“未实现”提示并以退出码 2 结束。

## 配置

- 默认路径：`~/.config/mtrtool/config.ini`，可用 `--config <path>` 覆盖；示例见 [`config.example.ini`](config.example.ini)。
- 优先级：命令行 > 环境变量 > 配置文件 > 内置默认值。
- 环境变量：`MTRTOOL_FEISHU_WEBHOOK`、`MTRTOOL_FEISHU_SECRET`（非空时覆盖配置文件中的 `webhook` / `secret`）。
- **切勿把真实 webhook 或 secret 提交到仓库。** 推荐用环境变量或权限为 `0600` 的配置文件；若配置文件含非空 webhook/secret 且对 group/other 可读，程序只打印风险警告，不自动修改权限。
- 默认配置文件不存在时回退到内置默认值；显式传入的 `--config` 文件不存在或解析失败会报错并退出非零。
- 配置项覆盖：`[general] language`；`[sampling]` 四项采样间隔；`[network]` 公网/内网接口列表（逗号分隔，默认 `eth0` / `tailscale0`）；`[alerts] enabled`；`[alerts.feishu] webhook/secret/timeout_seconds`；六条规则 `[rules.cpu]`、`[rules.memory]`、`[rules.swap]`、`[rules.disk]`、`[rules.io_busy]`、`[rules.await]` 的 `enabled/warn/crit/for_seconds/cooldown_seconds`。

## 指标口径摘要（计划于 v0.2 实现）

所有速率均用单调时钟真实间隔 `Δt` 计算；计数器回退（Δ<0）丢弃该样本并重建基线。

| 指标 | 数据源 | 口径 |
|---|---|---|
| CPU 利用率 % | `/proc/stat` 首行 `cpu` | `busy = total - idle - iowait`；`Δbusy / Δtotal × 100` |
| 内存 / Swap | `/proc/meminfo` | 内存 `used = MemTotal - MemAvailable`（MB 与 %）；Swap 单独计算 `SwapTotal - SwapFree` |
| GPU | `/dev/nvidia*` + `nvidia-smi` 或 AMD sysfs | 存在才采集；本机无 GPU，不产生子进程 |
| 公网 / 内网出带宽 Mbps | `/proc/net/dev` | 配置接口的 `Δtx_bytes × 8 / 1_000_000 / Δt`；默认 public=`eth0`、internal=`tailscale0`（单网卡口径误差已在架构文档标注） |
| 磁盘使用 | `statvfs` | 真实挂载文件系统已用/总量/百分比，跳过伪文件系统 |
| 磁盘读/写 KB/s | `/proc/diskstats` | 整盘 `Δsectors × 512 / 1024 / Δt` |
| IO await ms | `/proc/diskstats` | `(Δms_reading + Δms_writing) / Δ(reads + writes)` |
| IO svctm ms | `/proc/diskstats` | `Δms_doing_IO / Δ(reads + writes)`（近似口径） |
| IO busy % | `/proc/diskstats` | `Δms_doing_IO / Δwall_ms × 100` |
| 服务表 | cgroup v2 | Service / Tasks (`pids.current`) / %CPU (`Δusage_usec`) / Memory (`memory.current`) / Input/s (`Δrbytes`) / Output/s (`Δwbytes`)；覆盖活跃 systemd 系统/用户服务与 Docker cgroup scope |

## TUI 计划按键

页面：`1` 总览（Overview）、`2` 服务（Services）、`3` 磁盘详情（Disk Details）。每项指标显示当前值 + Braille 折线 + min/max，无数据显示 `--`。

按键：`1/2/3` 切页；`←/→` 切换时间窗口（60s / 5min / 15min）；`l` 中英切换；`p` 暂停采集显示；`r` 清空当前窗口；`?` 帮助；`q` 退出。

## 飞书告警与 `watch` 概述

- 告警规则：`enabled`、`warn`、`crit`、`for_seconds`（持续越线后触发）、`cooldown_seconds`（同级冷却）、滞回恢复（`value <= warn` 恢复；CRIT 降回 WARN 用 `value <= crit`）、级别升级、恢复通知。
- 由 `mtrtool watch` 常驻进程负责采集、判定与发送；TUI 默认只读展示，不重复发告警。
- 飞书自定义机器人 webhook：JSON `msg_type: "text"`，消息含主机名、规则名（按语言）、级别、当前值、阈值、持续时长、时间戳；可选签名按 `timestamp + "\n" + secret` 做 HMAC-SHA256 后 Base64，附 `timestamp`/`sign`；通过 `fork` + `exec /usr/bin/curl` 发送，不链接 libcurl。`mtrtool test-feishu` 发送测试消息并打印结果（v0.3 实现）。

`mtrtool watch` 与 `systemd/mtrtool.service` 使用步骤（v0.3 起可用）：

1. 构建并安装二进制：`make && install -m 0755 mtrtool ~/.local/bin/mtrtool`。
2. 准备配置：`mkdir -p ~/.config/mtrtool && cp config.example.ini ~/.config/mtrtool/config.ini`，按需编辑；设置 `language`、阈值，以及（可选）`alerts.enabled = true`。
3. 注入密钥（推荐）：创建权限 `0600` 的 `~/.config/mtrtool/feishu.env`，内容为 `MTRTOOL_FEISHU_WEBHOOK=...` 与可选的 `MTRTOOL_FEISHU_SECRET=...`，不要提交到仓库。
4. 安装用户服务：`mkdir -p ~/.config/systemd/user && cp systemd/mtrtool.service ~/.config/systemd/user/mtrtool.service`；如使用 `feishu.env`，取消该单元中 `EnvironmentFile=%h/.config/mtrtool/feishu.env` 的注释。
5. 启动并设开机自启：`systemctl --user daemon-reload && systemctl --user enable --now mtrtool.service`。
6. 查看状态与日志：`systemctl --user status mtrtool.service`、`journalctl --user -u mtrtool.service -f`。

## 路线图

- **v0.1（当前）**：架构文档 + 仓库骨架（Makefile、配置示例、systemd 单元、README、LICENSE、CLI/i18n/配置解析/Braille 画布/环形缓冲与单元测试；采集/TUI/告警/飞书为占位）。
- **v0.2**：全部采集器 + `metrics` 环形缓冲接入 + TUI 三页折线图 + 中英切换。
- **v0.3**：告警状态机 + 飞书发送/签名 + `watch` + `test-feishu` + systemd 用户服务实测。
- **后续**：事件日志持久化、Docker 容器名映射、nftables/云监控带宽口径、多机支持、Web UI（另行设计）。

## 许可证

MIT License，见 [`LICENSE`](LICENSE)（`Copyright (c) 2026 ottolsq`）。
