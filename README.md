# mtrtool

[简体中文](README.zh-CN.md)

Lightweight single-host terminal ops tool for Ubuntu (C11 + ncursesw, bilingual zh/en, Braille line charts, Feishu webhook alerts).

- Architecture: [`docs/architecture.md`](docs/architecture.md)
- License: MIT (see [`LICENSE`](LICENSE))

## Overview and current status

`mtrtool` targets a single Ubuntu 24.04 host (2 vCPU / 3.6 GiB RAM) and aims to provide a low-overhead terminal dashboard for CPU, memory/Swap, GPU (if present), public/internal outbound bandwidth, disk usage and IO, and a service resource table, with threshold alerts sent to Feishu.

**Current stage: v0.1 architecture + repository skeleton only.** Collectors, TUI, alerts, and Feishu delivery are not implemented yet and never fabricate data.

What works today:

- `Makefile`: `make` builds `mtrtool` at the repository root from `build/obj/*.o` with `-std=c11 -O2 -Wall -Wextra -Werror` and zero warnings; `make test` builds and runs unit tests with ASan + UBSan when the toolchain supports them; `make clean`.
- CLI parsing: `--help`/`-h`, `--version`, `--lang zh|en`, `--config <path>`, and subcommands `tui` (default) / `watch` / `test-feishu`. Help and version need no TTY, exit 0, and errors are localized.
- INI config parser (`src/config.c`): `[section]`, `key = value`, whole-line and safe trailing `#`/`;` comments, whitespace trimming, matching single/double quotes, line-numbered errors, unknown-key/unknown-section warnings, defaults, range validation, `MTRTOOL_FEISHU_WEBHOOK`/`MTRTOOL_FEISHU_SECRET` overrides, and a permission warning when a config file holding a webhook/secret is readable by group/others (warning only, never modifies permissions).
- Bilingual string table (`src/i18n.c`): `i18n_set_lang` / `i18n_get`, zh by default, unknown keys return the key itself.
- Utilities: UTF-8 display width (via `wcwidth`, CJK = 2, safe on invalid bytes) and `format_bytes` / `format_rate` / `format_ms`.
- Braille charts (`src/charts.c`): 2×4 dot Braille canvas and `braille_chart_render` with auto-scaling and safe handling of empty, single-point, flat, and NaN series.
- Metric data structures and helpers (`src/metrics.h/.c`): snapshot, disk usage, service records, `metric_ring_*` fixed ring buffer, and `counter_delta` (discards rollback samples and rebuilds the baseline).
- Unit tests (`tests/test_unit.c`): config parsing/defaults/env overrides/line-numbered errors, i18n switching, UTF-8 width, formatting, Braille canvas and charts, ring buffer and delta math, and stub modules returning not-implemented.
- Repository assets: `config.example.ini`, `systemd/mtrtool.service`, `LICENSE`, and `docs/architecture.md` (verbatim copy of the architecture document).

Still stubs (call returns `MTRTOOL_ERR_NOT_IMPLEMENTED`; CLI subcommands print a localized "not implemented in the v0.1 skeleton" message to stderr and exit non-zero, code 2):

- `src/collectors.c`: CPU/memory/network/disk/disk-usage/services/GPU collectors.
- `src/ui.c`: ncursesw TUI pages and key handling.
- `src/alerts.c`: alert state machine and `watch` daemon loop.
- `src/feishu.c`: Feishu JSON payload, HMAC signing, `curl` delivery, `test-feishu`.

## Requirements

- Build tools: `gcc` (13.3 on this host), `make`.
- Headers/libraries: `libncurses-dev` (official Ubuntu package providing `/usr/include/ncurses.h` and `-lncursesw`), libcrypto (`libssl-dev` already present, linked with `-lcrypto`).
- Runtime: uses the system's existing `libncursesw6`, `libcrypto3`, and `/usr/bin/curl` (for Feishu webhook delivery); **no new runtime dependencies**. This stage does not install packages or modify system files.

## Build, test, and run

```sh
make
make test
./mtrtool --help
./mtrtool --version
./mtrtool --lang en --help
```

Notes: run `make test` from the repository root (fixtures are read from `tests/fixtures/`). The default subcommand is `tui`; in this skeleton it prints the not-implemented message to stderr and exits with code 2.

## Configuration

- Default path: `~/.config/mtrtool/config.ini`, overridable with `--config <path>`; see [`config.example.ini`](config.example.ini).
- Precedence: command line > environment > config file > built-in defaults.
- Environment overrides: `MTRTOOL_FEISHU_WEBHOOK` and `MTRTOOL_FEISHU_SECRET` (non-empty values override `webhook` / `secret` from the config file).
- **Never commit a real webhook or secret to the repository.** Prefer environment variables or a `0600` config file; if a config file containing a non-empty webhook/secret is readable by group/others, the program prints a warning and does not change permissions automatically.
- A missing default config file falls back to built-in defaults; an explicit `--config` file that is missing or invalid reports an error and exits non-zero.
- Keys: `[general] language`; `[sampling]` four sampling intervals; `[network]` comma-separated public/internal interface lists (defaults `eth0` / `tailscale0`); `[alerts] enabled`; `[alerts.feishu] webhook/secret/timeout_seconds`; six rules (`[rules.cpu]`, `[rules.memory]`, `[rules.swap]`, `[rules.disk]`, `[rules.io_busy]`, `[rules.await]`) with `enabled/warn/crit/for_seconds/cooldown_seconds`.

## Metrics summary (planned for v0.2)

All rates use the real monotonic interval `Δt`; counter rollback (`Δ < 0`) discards the sample and rebuilds the baseline.

| Metric | Source | Formula / definition |
|---|---|---|
| CPU utilization % | first `cpu` line of `/proc/stat` | `busy = total - idle - iowait`; `% = Δbusy / Δtotal × 100` |
| Memory / Swap | `/proc/meminfo` | memory `used = MemTotal - MemAvailable` (MB and %); Swap separately uses `SwapTotal - SwapFree` |
| GPU | `/dev/nvidia*` + `nvidia-smi` or AMD sysfs | collected only when a GPU exists; this host has no GPU so no subprocess is spawned |
| Public/internal outbound Mbps | `/proc/net/dev` | configured interfaces: `Δtx_bytes × 8 / 1_000_000 / Δt`; defaults public=`eth0`, internal=`tailscale0` (single-NIC caveat is documented in the architecture) |
| Disk usage | `statvfs` | real mounted filesystems: used/total/percent, skipping pseudo filesystems |
| Disk read/write KB/s | `/proc/diskstats` | whole disks: `Δsectors × 512 / 1024 / Δt` |
| IO await ms | `/proc/diskstats` | `(Δms_reading + Δms_writing) / Δ(reads + writes)` |
| IO svctm ms | `/proc/diskstats` | `Δms_doing_IO / Δ(reads + writes)` (approximation) |
| IO busy % | `/proc/diskstats` | `Δms_doing_IO / Δwall_ms × 100` |
| Services table | cgroup v2 | Service / Tasks (`pids.current`) / %CPU (`Δusage_usec`) / Memory (`memory.current`) / Input/s (`Δrbytes`) / Output/s (`Δwbytes`); covers active systemd system/user services and Docker cgroup scopes |

## Planned TUI key map

Pages: `1` Overview, `2` Services, `3` Disk Details. Each metric shows the current value plus a Braille line chart with min/max; unavailable data renders `--`.

Keys: `1/2/3` switch page; `←/→` time window (60s / 5min / 15min); `l` toggle zh/en; `p` pause sampling/display; `r` clear current window; `?` help; `q` quit.

## Feishu alerts and `watch` overview

- Rules: `enabled`, `warn`, `crit`, `for_seconds` (sustained breach before firing), `cooldown_seconds` (same-level cooldown), hysteresis recovery (`value <= warn` recovers; CRIT drops to WARN using `value <= crit`), level escalation, and recovery notifications.
- The `mtrtool watch` daemon performs sampling, rule evaluation, and delivery; the TUI is read-only and never sends duplicate alerts.
- Feishu custom bot webhook: JSON `msg_type: "text"` containing hostname, rule name (localized), level, current value, threshold, duration, and timestamp. Optional signature is Base64(HMAC-SHA256(`timestamp + "\n" + secret`)) with `timestamp`/`sign` in the JSON. Sent via `fork` + `exec /usr/bin/curl` (no libcurl link). `mtrtool test-feishu` sends a test message and prints the result (planned for v0.3).

Steps for `mtrtool watch` with `systemd/mtrtool.service` (available from v0.3):

1. Build and install the binary: `make && install -m 0755 mtrtool ~/.local/bin/mtrtool`.
2. Prepare config: `mkdir -p ~/.config/mtrtool && cp config.example.ini ~/.config/mtrtool/config.ini`, then edit `language`, thresholds, and optionally `alerts.enabled = true`.
3. Inject secrets (recommended): create a `0600` file `~/.config/mtrtool/feishu.env` with `MTRTOOL_FEISHU_WEBHOOK=...` and optional `MTRTOOL_FEISHU_SECRET=...`; never commit it.
4. Install the user unit: `mkdir -p ~/.config/systemd/user && cp systemd/mtrtool.service ~/.config/systemd/user/mtrtool.service`; when using `feishu.env`, uncomment `EnvironmentFile=%h/.config/mtrtool/feishu.env` in the unit.
5. Enable and start: `systemctl --user daemon-reload && systemctl --user enable --now mtrtool.service`.
6. Inspect status/logs: `systemctl --user status mtrtool.service`, `journalctl --user -u mtrtool.service -f`.

## Roadmap

- **v0.1 (current)**: architecture document + repository skeleton (Makefile, example config, systemd unit, README, LICENSE, CLI/i18n/config parser/Braille canvas/ring buffer and unit tests; collectors/TUI/alerts/Feishu are stubs).
- **v0.2**: all collectors + `metrics` ring buffer integration + three-page TUI with Braille charts + zh/en switching.
- **v0.3**: alert state machine + Feishu delivery/signing + `watch` + `test-feishu` + real systemd user-service run.
- **Later**: persistent event log, Docker container-name mapping, nftables/cloud-monitoring bandwidth definitions, multi-host support, Web UI (separate design).

## License

MIT License, see [`LICENSE`](LICENSE) (`Copyright (c) 2026 ottolsq`).
