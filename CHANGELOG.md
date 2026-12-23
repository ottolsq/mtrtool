# Changelog

Release history for `mtrtool` (only merged milestones are listed; future work is tracked in the roadmap).
Entries summarize merged facts; review limitations accepted at merge are recorded in
[docs/known-issues.md](docs/known-issues.md).

## v0.4a — 2026-12-23 (PR #5)

Data foundation: persistent history, daemon, export/report and daily Feishu report.
中文简述：数据底座——历史落盘、常驻 daemon、导出/报告与每日飞书体检报告。

- Added `mtrtool daemon` (with `watch` compatibility alias): sampling, fixed-size binary history + meta,
  JSONL event log, local-date retention cleanup, sampling-gap/clock-jump detection, single-instance lock,
  and the daily 24 h text report (10:00 local default, Feishu delivery + 30-day archive).
- Added `<storage>/report-state/YYYY-MM-DD` durable per-date report state (`intent`/`unknown`/`failed`/
  `delivered`), report-level locking via `report.lock`, manual `mtrtool report` (preview) and
  `mtrtool report --send` (archive + Feishu), and receipt/event reconciliation.
- Added `mtrtool export` for raw CSV export of `host`/`disk`/`mount`/`service` series with range filters,
  atomic output replacement, and storage-alias protection.
- Added `[storage]`, `[report]`, `[ui]` config sections (`dir=/var/lib/mtrtool`, `raw_interval_seconds=5`,
  `raw_retention_days=7`, `event_retention_days=30`, `report_retention_days=30`, `daily_time=10:00`,
  `default_range=1h`) and `MTRTOOL_STORAGE_DIR`.
- Updated `systemd/mtrtool.service` to a system service example (`User=ubuntu`, `/etc/mtrtool/config.ini`,
  `StateDirectory=mtrtool`, `KillMode=process`, optional `feishu.env`).
- Added v0.4a tests (storage/codec, cleanup, symlink safety, aggregation, export, report state machine,
  daemon integration) and reviewed resource usage (RSS ~8.9 MB, binary ~298 KiB in the measured 20 s run).
- Documented known limitations accepted at merge in [docs/known-issues.md](docs/known-issues.md).

## v0.3 — 2026-12-21 (PR #4)

Alerts, `watch`, and Feishu webhook delivery.
中文简述：告警状态机、`watch` 常驻与飞书 webhook 投递/签名。

- Added the alert state machine (`OK`/`PENDING`/`FIRING` WARN/CRIT/`RECOVERED`) with sustained breach,
  hysteresis recovery, cooldown, escalation bypass, disabled/NaN handling, and localized event text.
- Added Feishu payload/signing (`HMAC-SHA256` + Base64 via libcrypto) and `fork`/`exec` `/usr/bin/curl`
  delivery with bounded stdout/stderr capture, strict top-level `code`/`StatusCode: 0` success check,
  redacted errors, and timeout/kill handling.
- Added `mtrtool watch` (now the `daemon` alias) and `mtrtool test-feishu`; added fake-curl and subprocess
  integration tests plus resource measurements.

## v0.2 — 2026-12-21 (PR #3)

Collectors and the three-page TUI.
中文简述：直接读取 `/proc`、`/sys`、cgroup v2 的采集器、内存环形缓冲与三页 Braille 折线 TUI。

- Added CPU, memory/Swap, GPU (NVIDIA/AMD, async), network bandwidth, disk usage (helper child processes),
  disk IO, and cgroup v2 service collectors with fixture-based unit tests.
- Added the `metrics` ring store/window helpers and the ncursesw three-page TUI (Overview, Services, Disk
  Details) with Braille charts, threshold coloring, pause/reset, and live zh/en switching.
- Expanded tests (UTF-8 widths, formatting, collectors, mount helpers, GPU async, scheduler) and PTY
  verification; no third-party runtime dependencies added.

## v0.1 — 2026-12-20 (PR #1, PR #2)

Architecture and repository skeleton.
中文简述：架构文档、可构建骨架、基础模块、配置示例、systemd 用户单元与双语 README。

- Added `docs/architecture.md`, `LICENSE` (MIT), `config.example.ini`, systemd user unit example, Makefile
  (`make`, `make test`, `make clean`; `-lncursesw -lcrypto -lm`), and `.gitignore`.
- Added CLI parsing, INI config parser/defaults/validation, bilingual zh/en string table, UTF-8 width helpers,
  formatting utilities, Braille canvas/chart basics, ring buffers, and unit tests.
- Split documentation into default English `README.md` and self-contained `README.zh-CN.md` with top language
  switch links; no webhook/secret committed.
