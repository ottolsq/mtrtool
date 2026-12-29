# mtrtool

[简体中文](README.zh-CN.md)

Lightweight single-host terminal ops tool for Ubuntu 24.04 (C11 + ncursesw): bilingual zh/en five-page dashboard with ANSI Shadow logo,
Braille charts, daemon, fixed-size history, JSONL events, daily report, Feishu alerts; read-only /proc,/sys,cgroup v2 sampling; never kills/changes services.

## Current status
- **Version 0.5.8:** five-page TUI (ANSI Shadow splash/logo, fixed black/white/green theme, axes/ticks/thresholds, 1h/24h/7d history + live
  merge, mount donuts, sortable Services), `daemon`, fixed-size history storage, `export`/`report`, daily Feishu report and webhook alerts;
  performance optimizations, 0.5.7 module split and 0.5.8 re-review fixes, 338 KB binary, `make check-docs` + CI.
- **Validated vs pending:** tests use fake curl/clocks/fixtures; systemd, Feishu reports (12-26/12-28 retries)
  and real alerts (12-27 CRIT+recovery) verified; pending: 7-day retention, GPU/TTY, 7d history, new unit. See [docs/known-issues.md](docs/known-issues.md).

## Requirements and quick start
- Ubuntu 24.04; build with `gcc` (13.3 tested) + `make`; headers `libncurses-dev` and `libssl-dev`.
- Runtime: `libncursesw6`, `libcrypto3`, glibc >= 2.36 (DT_RELR), `/usr/bin/curl` (only alerts/reports/test-feishu); links only
  `-lncursesw -lcrypto -lm`; no third-party runtime libraries.

```sh
make                       # build ./mtrtool (stripped -Os PIE, DT_RELR, hardening; ~338 KB)
make test                  # check-docs + tests (ASan+UBSan+float-cast-overflow when available)
./mtrtool                  # TUI (requires a real TTY and TERM != dumb); `--lang en|zh` overrides language
./mtrtool daemon --config ~/.config/mtrtool/config.ini   # persistent daemon; `watch` is an alias
./mtrtool test-feishu --config ~/.config/mtrtool/config.ini
./mtrtool report --config ~/.config/mtrtool/config.ini           # print the past-24h report
./mtrtool report --config ~/.config/mtrtool/config.ini --send    # archive + send via Feishu
./mtrtool export --range 1h --type host --out host.csv           # export raw history CSV
```

Notes: `make test` runs from repo root (fixtures `tests/fixtures/`, temp `build/test_tmp/`) and builds `build/mtrtool_test`
(`-DMTRTOOL_TEST_HOOKS`) plus production `./mtrtool`; `--help`/`--version` (`mtrtool 0.5.8`) need no TTY. Default `storage.dir` needs
write access (temp `[storage] dir` or `enabled=false`); exit codes: [docs/implementation.md](docs/implementation.md).

TUI keys: `1`–`5` pages (System / Network & GPU / Disks / Disk IO / Services), `←/→` range 1h/24h/7d, `↑/↓` select/scroll, `l` language,
`p` pause, `r` reset live rings, `f` refresh mounts, `d` Disk IO aggregate/disk, `?` help, `q` quit; Services sort keys `t/c/m/i/o/n/P`
(Tasks/%CPU/Memory/Input/Output/Name/PID, same key toggles asc/desc; `p` pause). Splash: ANSI Shadow logo+version only, any key or ~2 s.

## Configuration
- User path: `~/.config/mtrtool/config.ini` (or `--config <path>`); the systemd service uses `/etc/mtrtool/config.ini`. Precedence: CLI >
  environment > config file > defaults. Missing default config falls back to defaults; an explicit missing/invalid `--config` errors non-zero.
  Full example: [`config.example.ini`](config.example.ini).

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

- Sections/defaults: `[general] language=zh` (`zh`/`en`); `[sampling] interval_seconds=1`, `history_seconds=900`, `disk_usage_seconds=5`,
  `services_seconds=2`; `[network] public_interfaces=eth0`, `internal_interfaces=tailscale0` (comma-separated); `[storage] enabled=true`,
  `dir=/var/lib/mtrtool` (absolute; `MTRTOOL_STORAGE_DIR` overrides), `raw_interval_seconds=5`, `raw_retention_days=7`,
  `event_retention_days=30`, `report_retention_days=30`; `[report] enabled=true`, `daily_time=10:00` (local `HH:MM`); `[ui] default_range=1h`
  (`1h`/`24h`/`7d`; selects the TUI's initial history window); `[alerts] enabled=false`; `[alerts.feishu]` `webhook`, `secret`,
  `timeout_seconds=5`; `[rules.*]` (`cpu`, `memory`, `swap`, `disk`, `io_busy`, `await`) `enabled/warn/crit/for_seconds/cooldown_seconds`.
- Environment: `MTRTOOL_FEISHU_WEBHOOK`, `MTRTOOL_FEISHU_SECRET`, `MTRTOOL_STORAGE_DIR` (non-empty override config/default fallback); test hooks
  (`MTRTOOL_CURL_PATH`, `MTRTOOL_TEST_*`, collector path overrides) compile only into `build/mtrtool_test` and are ignored in production.
- Never commit real webhooks/secrets; a group/other-readable config with a webhook/secret warns (permissions unchanged). External names are
  display-sanitized (controls/ESC/bidi) in TUI/report/Feishu/events/CSV; CSV formula-leading text gets `'`; inputs have line limits; duplicate keys last-wins.

## Feishu alerts and daily report
Enable alerts: set `[alerts] enabled = true`, provide the webhook/secret (environment or a `0600` config), keep at least one `[rules.*] enabled = true`, test
with `./mtrtool test-feishu --config ~/.config/mtrtool/config.ini`, then run `mtrtool daemon --config ...`. Default rules (thresholds colour TUI values and
lines; the daemon evaluates enabled rules):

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

Delivery requires `https://` and uses one in-flight `fork`/`execve` of `/usr/bin/curl` (no libcurl) with `-q` first, `--proto =https`,
`--proto-redir =https`, `--max-redirs 0`; the URL is passed via curl config on stdin (`-K -`), payload via an inherited fd, and curl gets a
minimal env (PATH/proxy/CA only). JSON `msg_type: "text"` payloads; optional signing is
`Base64(HMAC-SHA256(key=timestamp + "\n" + secret, msg=""))` with top-level `timestamp`/`sign`. Success = curl exit 0, HTTP 2xx and a complete
UTF-8 JSON object on stdout with top-level numeric `code: 0` or `StatusCode: 0`; failures log short redacted reasons, never the full webhook/secret.

The daemon sends a daily 24 h text report at `daily_time` (10:00 local default, once per date, catch-up later same day), archived to
`reports/report-YYYYMMDD-HHMM.txt` before sending. `mtrtool report` prints it with no side effects; `report --send` archives and sends it. Delivery uses
per-date records in `report-state/YYYY-MM-DD`; see [docs/implementation.md](docs/implementation.md) for the state machine/recovery.

## History storage and TUI history views
- Root defaults to `/var/lib/mtrtool` (absolute; `MTRTOOL_STORAGE_DIR` overrides; dirs `0700`, files `0600`); `[storage] enabled=false` skips storage
  while collection/alerts continue. Single-instance `lock`; `report.lock`; history/event `flock` waits bounded 200 ms (skip write on timeout/interrupt);
  data files must be regular, single-link, owner-owned and non-group/other-writable.
- Persisted: 5 s raw samples in `history/*.bin` (7 days default), JSONL events in `events/events-YYYYMMDD.log` and report archives in
  `reports/report-YYYYMMDD-HHMM.txt` (30 days each). Cleanup runs at daemon startup + hourly (`(today - file_date) > retention_days` deletes).
- Only raw samples are written; the TUI aggregates on read (1h→10 s, 24h→60 s, 7d→300 s buckets, avg/min/max; empty buckets stay gaps), refreshes
  the selected window every 5 s while a chart page is visible and merges the live 1 s ring; `[ui] default_range` selects the initial window.
- History-backed pages (1 System, 2 Network & GPU, 4 Disk IO) show a localized notice when the daemon is not running, storage is disabled/unavailable or
  history is shorter than the window, and keep rendering live charts (no fabricated data). GPU history is not persisted, so GPU charts are live-only.
- Layout, formats, events, export/report and safety rules: [docs/implementation.md](docs/implementation.md); design:
  [docs/architecture-v0.4.md](docs/architecture-v0.4.md).

## systemd system service
[`systemd/mtrtool.service`](systemd/mtrtool.service) is an example unit (not installed): `User=ubuntu` runs
`/usr/local/bin/mtrtool daemon --config /etc/mtrtool/config.ini`; `StateDirectory=mtrtool` (`/var/lib/mtrtool`), `Restart=always`,
`KillMode=mixed` (SIGTERM main, cgroup cleanup on force), `MemoryMax=64M`, `Nice=10`, `EnvironmentFile=-/etc/mtrtool/feishu.env`, and sandboxing
(`NoNewPrivileges`, empty caps, `ProtectSystem=strict` + `ReadWritePaths=/var/lib/mtrtool`, `ProtectHome`, `PrivateTmp`, `UMask=0077`, kernel/cgroup/
address-family/W^X/native-arch; no `PrivateDevices`); a custom `[storage] dir`/`MTRTOOL_STORAGE_DIR` outside `/var/lib/mtrtool` needs a
`ReadWritePaths=<dir>` drop-in (or matching `StateDirectory=`), not a weakened unit. Steps:

1. Build and install: `make && sudo install -m 0755 mtrtool /usr/local/bin/mtrtool`.
2. Prepare config: `sudo install -d -o root -g ubuntu -m 0750 /etc/mtrtool` and
   `sudo install -o root -g ubuntu -m 0640 config.example.ini /etc/mtrtool/config.ini` (or `ubuntu:ubuntu 0600`); edit `language`, `[storage]`, `[report]`,
   `[alerts]`, thresholds.
3. Optional secrets: `/etc/mtrtool/feishu.env` (`root:root 0600`, `umask 077`) with `MTRTOOL_FEISHU_WEBHOOK=...` and optional `MTRTOOL_FEISHU_SECRET=...`;
   systemd reads it as root before dropping privileges.
4. Test delivery: `mtrtool test-feishu --config /etc/mtrtool/config.ini` (add `--lang en` or `zh` if needed).
5. Install/start: `sudo install -m 0644 systemd/mtrtool.service /etc/systemd/system/mtrtool.service`;
   `sudo systemctl daemon-reload && sudo systemctl enable --now mtrtool.service` (reinstall unit + `daemon-reload` after updates).
6. Check: `sudo systemctl status mtrtool.service`; `journalctl -u mtrtool.service -f`. Startup logs `mtrtool daemon started: host=... rules=N storage=<dir>` and
   writes `daemon_start`; SIGINT/SIGTERM/SIGHUP stop with exit 0.

Report-state manual handling: verify Feishu first. If delivered, never delete `report-state/YYYY-MM-DD`; only with daemon stopped and no concurrent send may a
delivered watermark be persisted. If confirmed not delivered (and no concurrent send), remove that date record to allow retry. Legacy `report.pending`
(a5e9326 intermediate format) is migrated automatically into date records; handle per-date as above. See [docs/implementation.md](docs/implementation.md).

## Known limitations
- Verified since 2026-12-23: systemd service, daily Feishu delivery (12-26/12-28 retries) and real alerts (12-27 CPU CRIT+recovery);
  pending: 7-day retention, GPU, real TTY, 7d history, clock rollback/midnight and new systemd sandbox. GPU history is live-only; no backfill;
  known issues/tech debt (0.5.8 residual risks + runtime/backlog; 0.5.2–0.5.8): [docs/known-issues.md](docs/known-issues.md).

## Roadmap and documentation
- **Next:** event-log enhancements, Docker name mapping, nftables/cloud bandwidth, multi-host, Web UI (separate design). Past: v0.1 skeleton,
  v0.2 collectors+3-page TUI, v0.3 alerts/Feishu/watch, v0.4a foundation, v0.4b TUI (0.5.0–0.5.8); see [CHANGELOG.md](CHANGELOG.md).

Docs: [architecture.md](docs/architecture.md) (v0.2/v0.3, unchanged), [architecture-v0.4.md](docs/architecture-v0.4.md) (v0.4 design),
[implementation.md](docs/implementation.md) (storage/daemon/report/export/TUI/env), [testing.md](docs/testing.md) (tests/PTY/env),
[known-issues.md](docs/known-issues.md), [CHANGELOG.md](CHANGELOG.md), [`config.example.ini`](config.example.ini), [systemd](systemd/mtrtool.service).

## License
MIT License, see [`LICENSE`](LICENSE) (`Copyright (c) 2026 ottolsq`).
