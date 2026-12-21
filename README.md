# mtrtool

[简体中文](README.zh-CN.md)

Lightweight single-host terminal ops tool for Ubuntu (C11 + ncursesw, bilingual zh/en, Braille line charts, Feishu webhook alerts).

- Architecture: [`docs/architecture.md`](docs/architecture.md)
- License: MIT (see [`LICENSE`](LICENSE))

## Overview and current status

`mtrtool` targets a single Ubuntu 24.04 host (2 vCPU / 3.6 GiB RAM) and provides a low-overhead terminal dashboard for CPU, memory/Swap, GPU (if present), public/internal outbound bandwidth, disk usage and IO, and a service resource table, with threshold alerts sent to Feishu.

**Current stage: v0.2 — real collectors, in-memory history ring buffers, a three-page ncursesw TUI with Braille charts, and live zh/en switching.** `watch`, `test-feishu`, and Feishu alert delivery remain stubs planned for v0.3.

What works today:

- `Makefile`: `make` builds `mtrtool` at the repository root from `build/obj/*.o` with `-std=c11 -O2 -Wall -Wextra -Werror` and zero warnings; `make test` builds and runs unit tests with ASan + UBSan when the toolchain supports them; `make clean`.
- CLI parsing: `--help`/`-h`, `--version` (prints `mtrtool 0.2.0`), `--lang zh|en`, `--config <path>`, and subcommands `tui` (default) / `watch` / `test-feishu`. Help and version need no TTY, exit 0, and errors are localized.
- INI config parser (`src/config.c`): `[section]`, `key = value`, whole-line and safe trailing `#`/`;` comments, whitespace trimming, matching single/double quotes, line-numbered errors, unknown-key/unknown-section warnings, defaults, range validation, `MTRTOOL_FEISHU_WEBHOOK`/`MTRTOOL_FEISHU_SECRET` overrides, and a permission warning when a config file holding a webhook/secret is readable by group/others (warning only, never modifies permissions).
- Bilingual string table (`src/i18n.c`): `i18n_set_lang` / `i18n_get`, zh by default, unknown keys return the key itself; all CLI, TUI labels, help, placeholders, status and error strings are bilingual.
- Utilities: UTF-8 display width and width-bounded truncation (`wcwidth`, CJK = 2, safe on invalid bytes) and `format_bytes` / `format_rate` / `format_ms`.
- Braille charts (`src/charts.c`): 2×4 dot Braille canvas and `braille_chart_render` with auto-scaling and safe handling of empty, single-point, flat, and NaN series.
- Metric data structures and helpers (`src/metrics.h/.c`): snapshot with per-collector-group update bitmask and sample timestamps, per-disk IO records, disk usage with a full-length `mount_key` identity (the displayed label is truncated independently), service records, `metric_ring_*` fixed ring buffers, `metric_ring_window` / `metric_ring_window_timed`, `metrics_store_t` with fixed ring storage sized from the minimum positive collector period (`metrics_store_capacity_for_history`) so fast=10 s still retains full 15-minute GPU/disk-usage windows, appends each group only when that collector actually updated at its own timestamp, `counter_delta`, and service sorting (CPU / Memory / IO / name).
- Collectors (`src/collectors.c/.h`, direct `/proc`, `/sys`, `statvfs`, cgroup v2 reads; no subprocess on the 1 s hot path):
  - CPU percent from `/proc/stat` (`busy = total - idle - iowait`).
  - Memory and Swap used MB / percent from `/proc/meminfo` (`MemTotal - MemAvailable`, `SwapTotal - SwapFree`).
  - Network TX Mbps from the complete `/proc/net/dev` scan for configured comma-separated public/internal interface lists (no fixed interface-count cap); `lo` is ignored, missing interfaces render `--`, and overview labels list the configured interfaces.
  - Disk usage from `stat`/`statvfs` on real mounts from `/proc/mounts`; records are read with `getline`, full unescaped mount paths are stored in `mount_key` (only the display label is truncated), and decoded paths that overflow `PATH_MAX` are skipped before probing (never probe a truncated prefix). Filesystems are restricted to a local-fs allowlist (ext2/3/4, xfs, btrfs, vfat/fat/msdos, exfat, ntfs/ntfs3, f2fs, jfs, reiserfs/4, nilfs2, minix, ufs, hfs/hfsplus, iso9660, udf, squashfs, erofs, zfs); remote/network/FUSE types and pseudo filesystems are skipped. **All mount path probing (`stat`/`statvfs`) runs in a detached background worker thread** (injectable via `collectors_ctx_set_mount_probe()`); the collector/UI loop only polls a mutex-protected completion flag, never waits, and retains the last published result (or `--` if none) while a probe is in flight, so an overmounted hard NFS/FUSE path can no longer block sampling, keys or signal exit. Destroy/reset/path changes cancel/release the detached worker without joining; `SIGINT`/`SIGTERM` stay on the main thread. Dedup uses observed filesystem identity (`st_dev`); usage % uses the df-compatible denominator `used / (used + f_bavail)` (also exposed as `collectors_disk_usage_math`).
  - Disk IO from `/proc/diskstats` for whole physical disks only: partitions skipped via `/sys/class/block/<dev>/partition` + name rules; virtual/stacked devices (`loop`, `ram`, `sr`, `zram`, `fd`, `dm-*`, `md*`, `nbd`, `rbd`, `drbd`, `bcache`, `mtdblock`, `zd*`) skipped, plus sysfs topology verification when the block entry exists (requires a `device` link and excludes paths resolving under `/virtual/`, catching ZFS zvols etc. even without `slaves/`), and non-empty sysfs `slaves/` skipped. Metrics: read/write KB/s, await ms, svctm ms, busy %; disk rate/busy baseline uses the real monotonic timestamp taken at the `/proc/diskstats` read (injectable clock in tests) and busy% is clamped to 0-100 (both overview and page 3). All physical disks (up to 256 tracked baselines) contribute to Overview aggregates while Disk Details lists up to 16; Overview IO Busy is the maximum per-disk busy% across all physical disks (0-100). Zero denominators render `--`; numeric parsing validates complete unsigned decimal tokens.
  - Service resources from cgroup v2 (`/sys/fs/cgroup`): active cgroups only (`pids.current > 0`), systemd system/user `.service` units, `.scope` units, and Docker scopes (`docker-<id>.scope` displayed as `docker:<12-char-id>`); `.slice` intermediate nodes, `init.scope`, non-service unit types and plain non-unit directories are excluded. Columns: Tasks, %CPU (`Δusage_usec`), Memory (`memory.current`), Input/s (`Δio.stat rbytes`), Output/s (`Δio.stat wbytes`). Traversal is dirfd-based (`openat`/`fdopendir`) with no truncating path joins; each cgroup is opened once and `fstat()` identity plus reads use the same dirfd; a rolling full-relative-path hash keeps deep paths stable and resets baselines on recreate. The baseline state table and candidate buffer grow dynamically; all active candidates are read/computed/sorted by CPU desc **before** the snapshot display cap of 512 is applied (so a busy service beyond 512 candidates still enters the snapshot and sorts first). `io.stat` is streamed line-by-line with `getline` and bounded accumulators (records beyond 8191 bytes are never mistaken for a complete prefix); missing/unreadable/malformed files render `--` and reset that baseline; readable empty `io.stat` is zero traffic after baseline; disappeared cgroups are pruned and new ones build a baseline.
  - GPU detection at startup: NVIDIA (`/dev/nvidia*` plus executable `nvidia-smi`) or AMD sysfs (`gpu_busy_percent` / VRAM / hwmon temperature). NVIDIA queries run asynchronously across event-loop turns: nonblocking pipe read + `waitpid(WNOHANG)`, a 500 ms timeout and signal cancellation via `SIGKILL` with deferred nonblocking reap, and the scheduler polls every 50 ms while a query is in flight (no single collect call waits for nvidia-smi). The first CSV line is kept in a bounded buffer while subsequent multi-GPU lines are drained through a bounded scratch buffer before `waitpid` (long multi-GPU output no longer discards a complete first GPU line). CSV fields are parsed independently (`[N/A]` only blanks that field), and the UI formats GPU memory used/total sides independently (`1.0 GB/--`, `--/4.0 GB`). While paused, the UI keeps polling/reaping/timing out an in-flight NVIDIA child without sampling or publishing rings, publishing the captured result on resume. With no GPU, zero subprocesses are spawned and the UI shows a localized "No GPU detected" message.
  - All rates use the real monotonic `Δt`; first samples and counter rollbacks discard the sample and rebuild the baseline; unreadable/missing/malformed data degrades to `--` without crashing.
- TUI (`src/ui.c/.h`, ncursesw):
  - Three pages: **1 Overview** (CPU, Memory used/%, Swap used/%, GPU with independent per-field display or localized notice, Public/Internal TX with configured interface names, Disk Usage, Disk Read/Write, await, svctm, max-disk IO Busy — every metric has a time-positioned Braille chart with current value/Y-axis min/max; per-series gap intervals; enabled rules draw dashed threshold lines and color historical breach cells yellow/red, splitting segments at threshold crossings so only the actually exceeded portion is colored), **2 Services** (live sortable table, selection/scrolling, localized empty placeholder), **3 Disk Details** (larger per-disk charts and mount usage bars, vertical scrolling; mount-row threshold coloring also respects `[rules.disk] enabled`; aggregate overview covers all physical disks).
  - Keys: `1/2/3` pages; `←/→` time window 60s / 5min / 15min (clamped to `history_seconds`); `l` live zh/en toggle; `p` pause/resume sampling and refresh (paused marker shown, no fake Δt spikes; paused loop still polls async GPU work); `r` clear history and rebuild baselines; `↑/↓` scroll/select; `c/m/i` service sort; `?` scrollable help overlay (`↑/↓`, `PgUp/PgDn`, `j/k` scroll; any other key closes; a pinned hint row stays visible and wrapped bilingual notes include full effective public/internal interface lists); `q` quit.
  - The scheduler wakes at the earliest due collector (and at 50 ms poll intervals for async GPU work), while mount probing completes off-thread and is published on later collector wakes. Ring capacities derive from the minimum positive collector period so `history_seconds` coverage holds for fast, disk-usage and GPU groups. Ring groups append only when actually updated, at their own timestamps. Top bar/status/footer show host/time/page, language, window, run/paused, sort mode and key hints; colors initialize after `start_color()` and degrade to monochrome. Collector path overrides `MTRTOOL_DEV_ROOT`, `MTRTOOL_SYS_DRM_ROOT`, and `MTRTOOL_NVIDIA_SMI_PATH` let tests inject fake GPU devices/scripts.
  - Checks/falls back to a UTF-8 locale (`C.UTF-8`/`C.utf8`/`en_US.UTF-8`) before curses and rejects non-UTF-8 with a localized error; uses `newterm()` to fail cleanly on missing terminfo. Enters the alternate screen, handles `KEY_RESIZE`, restores the terminal/cursor on `q`, `SIGINT`, and `SIGTERM`, and fails with a localized error and non-zero exit for non-TTY stdin/stdout or `TERM=dumb`.
- Unit tests (`tests/test_unit.c` + fixtures in `tests/fixtures/`): config parsing/defaults/env overrides/line-numbered errors, i18n switching and extra TUI keys, UTF-8 width/truncation and locale fallback/rejection helpers, formatting, GPU memory formatting, Braille canvas/charts (empty, single-point, flat, NaN gaps, scaling, timestamp positioning/gap breaking, threshold lines/historical flags, threshold-crossing segment split 10→100 at crit=95), ring capacity coverage (`interval_seconds=10`, `history_seconds=900`), ring buffer/delta math, metric store window/timed extraction/reset/slot recycling/full mount_key identity collision/per-group update masks, service sorting, collector formula tests using injected fixture paths and workspace temporary directories (`build/test_tmp`): CPU, memory/Swap, network Mbps (>64 interfaces), disk IO await/svctm/busy/read-clock timestamp/0-100 clamp/multi-disk aggregation/all-20-disk aggregate beyond 16 details, malformed token/rollback/missing data, stacked/virtual topology filtering, remote mount allowlist filtering, disk usage df math/long escaped >4096-byte mounts/fs-identity dedup, async mount probe (delayed hook, never-returning hook retain/result/destroy nonblocking, decoded-path overflow skipped before hook), cgroup v2 openat parsing/filtering/deltas/new-cgroup baseline/rollback/recreated identity/>2047-byte path/empty-malformed-streaming >8191-byte `io.stat`/>520 active services (busiest last enters top snapshot), NVIDIA async query success/multi-GPU long output/per-field `[N/A]`/timeout/signal+destroy cancellation/paused-loop timeout+reap without publish, GPU-absent behavior, scheduler next-due cadence with no duplicate stray ring pushes, and remaining alert/Feishu stubs.
- Repository assets: `config.example.ini`, `systemd/mtrtool.service`, `LICENSE`, and `docs/architecture.md` (verbatim copy of the architecture document).

Still stubs (call returns `MTRTOOL_ERR_NOT_IMPLEMENTED`; `watch` and `test-feishu` print a localized "not implemented yet (planned for v0.3)" message to stderr and exit with code 2):

- `src/alerts.c`: alert state machine and `watch` daemon loop.
- `src/feishu.c`: Feishu JSON payload, HMAC signing, `curl` delivery, `test-feishu`.

## Requirements

- Build tools: `gcc` (13.3 on this host), `make`.
- Headers/libraries: `libncurses-dev` (official Ubuntu package providing `/usr/include/ncurses.h` and `-lncursesw`), libcrypto (`libssl-dev` already present, linked with `-lcrypto`).
- Runtime: uses the system's existing `libncursesw6`, `libcrypto3`, and `/usr/bin/curl` (for future Feishu webhook delivery); **no new runtime dependencies**.

## Build, test, and run

```sh
make
make test
./mtrtool --help
./mtrtool --version
./mtrtool --lang en --help
./mtrtool                 # start the TUI (requires a real TTY with TERM != dumb)
./mtrtool tui --lang en   # English UI
```

Notes: run `make test` from the repository root (fixtures are read from `tests/fixtures/`). The default subcommand is `tui`; non-TTY input/output or `TERM=dumb` prints a localized error and exits non-zero. The `watch` and `test-feishu` subcommands are still v0.3 stubs and exit with code 2.

## Configuration

- Default path: `~/.config/mtrtool/config.ini`, overridable with `--config <path>`; see [`config.example.ini`](config.example.ini).
- Precedence: command line > environment > config file > built-in defaults.
- Environment overrides: `MTRTOOL_FEISHU_WEBHOOK` and `MTRTOOL_FEISHU_SECRET` (non-empty values override `webhook` / `secret` from the config file). Test/container path overrides: `MTRTOOL_DEV_ROOT`, `MTRTOOL_SYS_DRM_ROOT`, `MTRTOOL_NVIDIA_SMI_PATH` override GPU dev/DRM roots and nvidia-smi path (unset/empty keeps host defaults).
- **Never commit a real webhook or secret to the repository.** Prefer environment variables or a `0600` config file; if a config file containing a non-empty webhook/secret is readable by group/others, the program prints a warning and does not change permissions automatically.
- A missing default config file falls back to built-in defaults; an explicit `--config` file that is missing or invalid reports an error and exits non-zero.
- Keys: `[general] language`; `[sampling]` `interval_seconds`, `history_seconds` (history points per series and maximum chart window), `disk_usage_seconds`, `services_seconds`; `[network]` comma-separated public/internal interface lists (defaults `eth0` / `tailscale0`); `[alerts] enabled`; `[alerts.feishu]` `webhook`/`secret`/`timeout_seconds`; six rules (`[rules.cpu]`, `[rules.memory]`, `[rules.swap]`, `[rules.disk]`, `[rules.io_busy]`, `[rules.await]`) with `enabled/warn/crit/for_seconds/cooldown_seconds` (thresholds also color TUI values; rule evaluation itself is v0.3).

## Metrics summary (implemented in v0.2)

All rates use the real monotonic interval `Δt`; counter rollback (`Δ < 0`) discards the sample and rebuilds the baseline. Unavailable values render `--`.

| Metric | Source | Formula / definition |
|---|---|---|
| CPU utilization % | first `cpu` line of `/proc/stat` | `busy = total - idle - iowait`; `% = Δbusy / Δtotal × 100` |
| Memory / Swap | `/proc/meminfo` | memory `used = MemTotal - MemAvailable` (MB and %); Swap separately uses `SwapTotal - SwapFree` |
| GPU | `/dev/nvidia*` + `nvidia-smi` or AMD sysfs | collected only when a GPU exists (2 s interval); async nonblocking NVIDIA query (500 ms timeout, signal-safe, 50 ms poll wake, paused-loop reaping), first CSV line retained while long multi-GPU output is drained, per-field parsing (`[N/A]` blanks only that field), used/total sides formatted independently; no GPU means no subprocess and a localized notice |
| Public/internal outbound Mbps | `/proc/net/dev` (full scan) | configured interfaces: `Δtx_bytes × 8 / 1_000_000 / Δt`; defaults public=`eth0`, internal=`tailscale0`; multiple comma-separated interfaces are summed; `lo` ignored; overview labels show the configured interfaces and the single-NIC caveat |
| Disk usage | detached probe thread (`stat`/`statvfs`) | local-fs allowlist; `stat`/`statvfs` run off the UI thread via injectable probe hook with last-result retention and nonblocking detached cancel; full `getline` records/`mount_key`, decoded overflow skipped; total = physical size, used = `(f_blocks - f_bfree) × frsize`, usage % = `used / (used + f_bavail × frsize) × 100`; dedup by `st_dev` (default 5 s) |
| Disk read/write KB/s | `/proc/diskstats` | whole physical disks only (partitions + `dm-*`/`md*`/`zd*`/virtual topology/`slaves` excluded; aggregate covers all physical disks while details list up to 16): `Δsectors × 512 / 1024 / Δt` using read-time timestamp |
| IO await ms | `/proc/diskstats` | `(Δms_reading + Δms_writing) / Δ(reads + writes)` (`--` when denominator is 0) |
| IO svctm ms | `/proc/diskstats` | `Δms_doing_IO / Δ(reads + writes)` (approximation; `--` when denominator is 0) |
| IO busy % | `/proc/diskstats` | per physical disk: `Δms_doing_IO / Δwall_ms × 100`; overview reports the maximum per-disk busy% (0-100) and page 3 shows each disk |
| Services table | cgroup v2 | Service / Tasks / %CPU (`Δusage_usec`, may exceed 100) / Memory / Input/s / Output/s; active systemd system/user services, `.scope`, Docker scopes; `.slice`/non-service excluded; dirfd-based `openat` traversal/read, identity = same-fd inode/device + rolling full-path hash; dynamic state/candidate tables compute+sort all active candidates before 512-slot display cap; `io.stat` streamed line-by-line (no prefix truncation); empty readable `io.stat` = zero traffic after baseline; missing/malformed = `--`; sample interval 2 s |

## TUI key map (implemented in v0.2)

Pages: `1` Overview, `2` Services, `3` Disk Details. Each charted metric shows the current value plus a Braille line chart with min/max axis labels; unavailable data renders `--`; empty windows render blank charts.

Keys: `1/2/3` switch page; `←/→` time window (60s / 5min / 15min, clamped to `history_seconds`); `↑/↓` scroll or select the services row; `l` toggle zh/en; `p` pause/resume sampling and display refresh; `r` clear history and rebuild baselines; `c/m/i` sort services by %CPU / Memory / IO; `?` scrollable help overlay (`↑/↓`/`PgUp`/`PgDn`/`j/k` scroll, any other key closes, pinned hint row); `q` quit.

## Feishu alerts and `watch` overview (planned for v0.3)

- Rules: `enabled`, `warn`, `crit`, `for_seconds` (sustained breach before firing), `cooldown_seconds` (same-level cooldown), hysteresis recovery (`value <= warn` recovers; CRIT drops to WARN using `value <= crit`), level escalation, and recovery notifications.
- The `mtrtool watch` daemon will perform sampling, rule evaluation, and delivery; the TUI is read-only and never sends duplicate alerts.
- Feishu custom bot webhook: JSON `msg_type: "text"` containing hostname, rule name (localized), level, current value, threshold, duration, and timestamp. Optional signature is Base64(HMAC-SHA256(`timestamp + "\n" + secret`)) with `timestamp`/`sign` in the JSON. Sent via `fork` + `exec /usr/bin/curl` (no libcurl link). `mtrtool test-feishu` sends a test message and prints the result (planned for v0.3).

Steps for `mtrtool watch` with `systemd/mtrtool.service` (available from v0.3):

1. Build and install the binary: `make && install -m 0755 mtrtool ~/.local/bin/mtrtool`.
2. Prepare config: `mkdir -p ~/.config/mtrtool && cp config.example.ini ~/.config/mtrtool/config.ini`, then edit `language`, thresholds, and optionally `alerts.enabled = true`.
3. Inject secrets (recommended): create a `0600` file `~/.config/mtrtool/feishu.env` with `MTRTOOL_FEISHU_WEBHOOK=...` and optional `MTRTOOL_FEISHU_SECRET=...`; never commit it.
4. Install the user unit: `mkdir -p ~/.config/systemd/user && cp systemd/mtrtool.service ~/.config/systemd/user/mtrtool.service`; when using `feishu.env`, uncomment `EnvironmentFile=%h/.config/mtrtool/feishu.env` in the unit.
5. Enable and start: `systemctl --user daemon-reload && systemctl --user enable --now mtrtool.service`.
6. Inspect status/logs: `systemctl --user status mtrtool.service`, `journalctl --user -u mtrtool.service -f`.

## Roadmap

- **v0.1**: architecture document + repository skeleton (Makefile, example config, systemd unit, README, LICENSE, CLI/i18n/config parser/Braille canvas/ring buffer and unit tests).
- **v0.2 (current)**: all collectors + `metrics` ring buffer integration + three-page TUI with Braille charts + live zh/en switching + expanded fixture/unit tests and PTY verification.
- **v0.3**: alert state machine + Feishu delivery/signing + `watch` + `test-feishu` + real systemd user-service run.
- **Later**: persistent event log, Docker container-name mapping, nftables/cloud-monitoring bandwidth definitions, multi-host support, Web UI (separate design).

## License

MIT License, see [`LICENSE`](LICENSE) (`Copyright (c) 2026 ottolsq`).
