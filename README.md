# mtrtool

[简体中文](README.zh-CN.md)

Lightweight single-host terminal ops tool for Ubuntu 24.04 (C11 + ncursesw): bilingual zh/en dashboard, Braille charts, persistent daemon, fixed-size history
storage, JSONL events, daily health report, and Feishu webhook alerts. It samples `/proc`, `/sys`, cgroup v2 and filesystem stats, and never kills processes or
changes services.

## Current status
- **v0.4a (merged, PR #5, 2026-12-23):** `mtrtool daemon` (`watch` alias), fixed-size binary history + meta, JSONL events, local-date retention cleanup,
  single-instance/report locks, `export` CSV, `report`, daily 24 h report (10:00 local default, Feishu delivery + 30-day archive), systemd unit example, new
  `[storage]`/`[report]`/`[ui]` config sections.
- **TUI today:** the v0.2/v0.3 three-page TUI is unchanged, read-only, and still uses live collectors/rings. The 5-page redesign and 1h/24h/7d historical views
  are **v0.4b (planned, not implemented)**.
- **Validated vs pending:** tests use fake curl, injected clocks and fixtures with no real Feishu or network calls; real systemd installation, a 7-day retention
  run, and real Feishu delivery still need maintainer verification. See [docs/known-issues.md](docs/known-issues.md).

## Requirements and quick start
- Ubuntu 24.04; build with `gcc` (13.3 tested) + `make`; headers `libncurses-dev` and `libssl-dev`.
- Runtime: system `libncursesw6`, `libcrypto3`, `/usr/bin/curl` (only alerts/reports/test-feishu); links only `-lncursesw -lcrypto -lm`; no third-party runtime
  libraries.

```sh
make                       # build ./mtrtool (stripped release binary, -Os)
make test                  # build + run unit/integration tests (ASan+UBSan when available)
./mtrtool                  # TUI (requires a real TTY and TERM != dumb); `--lang en|zh` overrides language
./mtrtool daemon --config ~/.config/mtrtool/config.ini   # persistent daemon; `watch` is an alias
./mtrtool test-feishu --config ~/.config/mtrtool/config.ini
./mtrtool report --config ~/.config/mtrtool/config.ini           # print the past-24h report
./mtrtool report --config ~/.config/mtrtool/config.ini --send    # archive + send via Feishu
./mtrtool export --range 1h --type host --out host.csv           # export raw history CSV
```

Notes: `make test` runs from the repo root (fixtures `tests/fixtures/`, temp `build/test_tmp/`) and also builds `mtrtool`; `--help`/`--version`
(`mtrtool 0.4.0`) need no TTY. Default `storage.dir=/var/lib/mtrtool` needs write access (use a temp `[storage] dir` or `enabled=false` for one-off runs). Exit
codes and `report.err.cancel_state`: see [docs/implementation.md](docs/implementation.md).

TUI keys (v0.2/v0.3; v0.4b will update): pages `1` Overview, `2` Services, `3` Disk Details; `1/2/3` switch page; `←/→` time window (60s / 5min / 15min, clamped
to `history_seconds`); `↑/↓` scroll/select; `l` toggle zh/en; `p` pause/resume; `r` clear history and rebuild baselines; `c/m/i` sort services; `?` help
overlay; `q` quit.

## Configuration
- User path: `~/.config/mtrtool/config.ini` (or `--config <path>`); the systemd service uses `/etc/mtrtool/config.ini`. Precedence: CLI > environment > config
  file > defaults. Missing default config falls back to defaults; an explicit missing/invalid `--config` errors non-zero. Full example:
  [`config.example.ini`](config.example.ini).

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

- Sections/defaults: `[general] language=zh` (`zh`/`en`); `[sampling] interval_seconds=1`, `history_seconds=900`, `disk_usage_seconds=5`, `services_seconds=2`;
  `[network] public_interfaces=eth0`, `internal_interfaces=tailscale0` (comma-separated); `[storage] enabled=true`, `dir=/var/lib/mtrtool` (absolute;
  `MTRTOOL_STORAGE_DIR` overrides), `raw_interval_seconds=5`, `raw_retention_days=7`, `event_retention_days=30`, `report_retention_days=30`;
  `[report] enabled=true`, `daily_time=10:00` (local `HH:MM`); `[ui] default_range=1h` (1h/24h/7d; parsed/validated, unused by current TUI);
  `[alerts] enabled=false`; `[alerts.feishu]` `webhook`, `secret`, `timeout_seconds=5`; `[rules.*]` (`cpu`, `memory`, `swap`, `disk`, `io_busy`, `await`)
  `enabled/warn/crit/for_seconds/cooldown_seconds`.
- Environment: `MTRTOOL_FEISHU_WEBHOOK`, `MTRTOOL_FEISHU_SECRET`, `MTRTOOL_STORAGE_DIR` (non-empty values override config and apply when the default config is
  absent). Test-only variables include `MTRTOOL_CURL_PATH` and `MTRTOOL_TEST_NOW_EPOCH`; full lists in [docs/testing.md](docs/testing.md) and
  [docs/implementation.md](docs/implementation.md).
- Never commit real webhooks/secrets; a group/other-readable config with a webhook/secret prints a warning (permissions are not changed).

## Feishu alerts and daily report
Enable alerts: set `[alerts] enabled = true`, provide the webhook/secret (environment or a `0600` config), keep at least one `[rules.*] enabled = true`, test
with `./mtrtool test-feishu --config ~/.config/mtrtool/config.ini`, then run `mtrtool daemon --config ...`. Default rules (thresholds colour TUI values; the
daemon evaluates enabled rules):

| Rule | WARN | CRIT | `for_seconds` | `cooldown_seconds` |
|---|---|---|---|---|
| `cpu` | 85% | 95% | 60 | 900 |
| `memory` | 85% | 92% | 30 | 900 |
| `swap` | 80% | 90% | 60 | 900 |
| `disk` | 85% | 90% | 60 | 900 |
| `io_busy` | 85% | 95% | 60 | 900 |
| `await` | 100 ms | 500 ms | 60 | 900 |

Levels are OK / WARN / CRIT. A breach sustained for `for_seconds` enters FIRING (WARN/CRIT); CRIT escalation bypasses cooldown; recovery hysteresis is
`value <= warn` (CRIT→WARN at `<= crit`); same-level repeats obey `cooldown_seconds`; disabled rules and non-finite values never fire or recover.

Delivery uses one in-flight `fork`/`exec` of `/usr/bin/curl` (no libcurl). JSON `msg_type: "text"` payloads; optional signing is
`Base64(HMAC-SHA256(secret, timestamp + "\n" + secret))` with top-level `timestamp`/`sign`. Success = curl exit 0 plus a complete UTF-8 JSON object on stdout
with top-level numeric `code: 0` or `StatusCode: 0`; failures log short redacted reasons, never the full webhook/secret.

The daemon sends a daily 24 h text report at `daily_time` (10:00 local default, once per date, catch-up later same day), archived to
`reports/report-YYYYMMDD-HHMM.txt` before sending. `mtrtool report` prints it with no side effects; `report --send` archives and sends it. Delivery uses
per-date records in `report-state/YYYY-MM-DD`; see [docs/implementation.md](docs/implementation.md) for the state machine/recovery.

## History storage (v0.4a)
- Root defaults to `/var/lib/mtrtool` (absolute; `MTRTOOL_STORAGE_DIR` overrides; dirs `0700`, files `0600`); `[storage] enabled=false` disables storage while
  the daemon still collects/alerts. `daemon`/`watch` hold a single-instance lock; `report --send` uses `report.lock`.
- Persisted: 5 s raw samples in `history/*.bin` (7 days default), JSONL events in `events/events-YYYYMMDD.log` and report archives in
  `reports/report-YYYYMMDD-HHMM.txt` (30 days each). Cleanup runs at daemon startup + hourly (`(today - file_date) > retention_days` deletes).
- Only raw samples are written; aggregation (display 1h→10s, 24h→1m, 7d→5m) is **v0.4b** work and `[ui] default_range` is unused today. No backfill while
  stopped; per-date append-only files preserve gaps.
- Layout, formats, events, export/report and safety rules: [docs/implementation.md](docs/implementation.md); design:
  [docs/architecture-v0.4.md](docs/architecture-v0.4.md).

## systemd system service
[`systemd/mtrtool.service`](systemd/mtrtool.service) is an example system unit (not installed by the repo). It runs
`/usr/local/bin/mtrtool daemon --config /etc/mtrtool/config.ini` as `User=ubuntu`, with `StateDirectory=mtrtool` (creates `/var/lib/mtrtool`, owned
`ubuntu:ubuntu`), `Restart=always`, `KillMode=process`, `MemoryMax=64M`, `Nice=10`, and `EnvironmentFile=-/etc/mtrtool/feishu.env`. Maintainer steps:

1. Build and install: `make && sudo install -m 0755 mtrtool /usr/local/bin/mtrtool`.
2. Prepare config: `sudo install -d -o root -g ubuntu -m 0750 /etc/mtrtool` and
   `sudo install -o root -g ubuntu -m 0640 config.example.ini /etc/mtrtool/config.ini` (or `ubuntu:ubuntu 0600`); edit `language`, `[storage]`, `[report]`,
   `[alerts]`, thresholds.
3. Optional secrets: `/etc/mtrtool/feishu.env` (`root:root 0600`, `umask 077`) with `MTRTOOL_FEISHU_WEBHOOK=...` and optional `MTRTOOL_FEISHU_SECRET=...`;
   systemd reads it as root before dropping privileges.
4. Test delivery: `mtrtool test-feishu --config /etc/mtrtool/config.ini` (add `--lang en` or `zh` if needed).
5. Install/start: `sudo install -m 0644 systemd/mtrtool.service /etc/systemd/system/mtrtool.service`;
   `sudo systemctl daemon-reload && sudo systemctl enable --now mtrtool.service`.
6. Check: `sudo systemctl status mtrtool.service`; `journalctl -u mtrtool.service -f`. Startup logs `mtrtool daemon started: host=... rules=N storage=<dir>` and
   writes `daemon_start`; SIGINT/SIGTERM/SIGHUP stop with exit 0.

Report-state manual handling: verify Feishu first. If delivered, never delete `report-state/YYYY-MM-DD`; only with daemon stopped and no concurrent send may a
delivered watermark be persisted. If confirmed not delivered (and no concurrent send), remove that date record to allow retry. Legacy `report.pending`
(intermediate dev format, superseded before merge) means an unconfirmed send; reconcile manually. See [docs/implementation.md](docs/implementation.md).

## Known limitations
- Not yet validated by the maintainer: real systemd install/enable/stop/journalctl, a real 7-day retention run, real Feishu webhook delivery, and real host
  clock rollback/midnight rollover (tests use injected clocks, fixtures, fake curl).
- v0.4b TUI redesign and historical 1h/24h/7d views are not implemented; the current TUI is read-only and live-only, and `[ui] default_range` has no effect yet.
  No sampling backfill while the daemon is stopped (by design).
- Known review limitations accepted at v0.4a merge: final round 4 P1 + 6 P2 + 2 P3, plus 10 P2 + 3 P3 waived earlier (4 P1 + 16 P2 + 5 P3 total). Impact is
  limited to extreme daily-report state-machine/storage-boundary cases and test details; list and follow-up: [docs/known-issues.md](docs/known-issues.md).

## Roadmap and documentation
- **v0.4b (next):** 5-page TUI redesign on the v0.4a storage/history API: ANSI Shadow start page, black/white/green theme, fixed Y-axis bounds/units/ticks,
  1h/24h/7d ranges with 10s/1m/5m aggregation, live splice/gaps, Services PID/sort/detail, mount donut + `f` refresh, updated help/keys.
- **Later:** Docker container-name mapping, nftables/cloud-monitoring bandwidth definitions, multi-host support, Web UI (separate design). Past releases: v0.1
  skeleton, v0.2 collectors + 3-page TUI, v0.3 alerts/Feishu/watch, v0.4a foundation; see [CHANGELOG.md](CHANGELOG.md).

Docs: [architecture.md](docs/architecture.md) (v0.2/v0.3, unchanged), [architecture-v0.4.md](docs/architecture-v0.4.md) (approved v0.4 design, verbatim),
[implementation.md](docs/implementation.md) (storage, daemon, report state machine, export/report, env hooks), [testing.md](docs/testing.md) (tests,
integration/PTY, test-only env), [known-issues.md](docs/known-issues.md) (merge-time limitations), [CHANGELOG.md](CHANGELOG.md),
[`config.example.ini`](config.example.ini), [`systemd/mtrtool.service`](systemd/mtrtool.service).

## License
MIT License, see [`LICENSE`](LICENSE) (`Copyright (c) 2026 ottolsq`).
