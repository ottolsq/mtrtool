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
- Metric data structures and helpers (`src/metrics.h/.c`): snapshot with per-collector-group update bitmask and sample timestamps, per-disk IO records, disk usage with a full-length `mount_key` identity (the displayed label is truncated independently), service records, `metric_ring_*` fixed ring buffers, `metric_ring_window` / `metric_ring_window_timed`, `metrics_store_t` with fixed ring storage sized from the minimum positive collector period (`metrics_store_capacity_for_history`) so fast=10 s still retains full 15-minute GPU/disk-usage windows, appends each group only when that collector actually updated at its own timestamp, per-mount `updated` + capture timestamp fields (so interleaved mount completions only append the mounts that actually changed, at their own completion times), `counter_delta`, and service sorting (CPU / Memory / IO / name, tie-broken by cgroup identity).
- Collectors (`src/collectors.c/.h`, direct `/proc`, `/sys`, `statvfs`, cgroup v2 reads; no blocking subprocess on the 1 s hot path; async probe/GPU helper children are nonblocking):
  - CPU percent from `/proc/stat` (`busy = total - idle - iowait`).
  - Memory and Swap used MB / percent from `/proc/meminfo` (`MemTotal - MemAvailable`, `SwapTotal - SwapFree`).
  - Network TX Mbps from the complete `/proc/net/dev` scan for configured comma-separated public/internal interface lists (no fixed interface-count cap); `lo` is ignored, missing interfaces render `--`, and overview labels list the configured interfaces.
  - Disk usage from real mounts in `/proc/mounts`; records are read with `getline`, full unescaped paths are stored in `mount_key` (only display label truncated), and decoded paths overflowing `PATH_MAX` are skipped before probing. Local-fs allowlist: ext2/3/4, xfs, btrfs, vfat/fat/msdos, exfat, ntfs/ntfs3, f2fs, jfs, reiserfs/4, nilfs2, minix, ufs, hfs/hfsplus, iso9660, udf, squashfs, erofs, zfs. **Path probing runs in separate helper child processes (`fork`/`exec <exe> --mount-probe-helper <path> <fstype> <device>`)**, one per-mount slot (bounded table, at most one in-flight helper per mount), never as a same-process thread/blocking call. The helper opens the mount path once and obtains identity, capacity and filesystem type from the same open file description via `fstat`/`fstatvfs`/`fstatfs` (with `O_PATH` fallback; any failure is unavailable), then validates the resolved filesystem magic against the recorded fstype (so an overmounted NFS/FUSE behind a stale ext4 record is rejected and marked stale/unavailable). Replies are bounded and NUL-terminated by read length (a shorter subsequent reply cannot inherit stale tail bytes); `F_GETFL`/`F_SETFL` failure to make the pipe nonblocking aborts launch and publishes unavailable/stale rather than risking a blocking read. Parent reads pipes nonblocking with bounded per-poll work; timeout/cancel sends `SIGKILL` and reaps with `waitpid(WNOHANG)` without waiting/joining, so even a helper stuck in uninterruptible kernel wait cannot keep the TUI process or shell prompt alive (it is orphaned to init on exit). Healthy mounts publish independently; timed-out/failed/rejected mounts become visible stale entries (`-- [stale]`, numeric fields NAN); changing a mount record's device/fstype invalidates cached values to stale until a new verified probe completes. Bounded candidate/slot tables (128 each, at most one in-flight helper per mount) scan past the 16-mount display cap, deduplicate aliases by observed `st_dev` before applying that cap, and keep bounded helper concurrency; `/`/reset slots stay occupied until the child is reaped. Each mount observation carries its own completion/sample timestamp (captured before pause; published on resume without re-stamping), and the store appends only mounts with `updated=1` at that timestamp while disappeared mounts get explicit NAN gaps. Overrides: `MTRTOOL_PROC_MOUNTS`, `MTRTOOL_MOUNT_PROBE_HELPER`. Usage % uses df-compatible `used/(used+f_bavail)` (`collectors_disk_usage_math`).
  - Disk IO from `/proc/diskstats` for whole physical disks only: partitions skipped via `/sys/class/block/<dev>/partition` + name rules; virtual/stacked devices (`loop`, `ram`, `sr`, `zram`, `fd`, `dm-*`, `md*`, `nbd`, `rbd`, `drbd`, `bcache`, `mtdblock`, `zd*`) skipped, plus sysfs topology verification when the block entry exists (requires a `device` link and excludes paths resolving under `/virtual/`, catching ZFS zvols etc. even without `slaves/`), and non-empty sysfs `slaves/` skipped. Metrics: read/write KB/s, await ms, svctm ms, busy %; disk rate/busy baseline uses the real monotonic timestamp taken at the `/proc/diskstats` read (injectable clock in tests) and busy% is clamped to 0-100 (both overview and page 3). All physical disks (up to 256 tracked baselines) contribute to Overview aggregates while Disk Details lists up to 16; Overview IO Busy is the maximum per-disk busy% across all physical disks (0-100). Zero denominators render `--`; numeric parsing validates complete unsigned decimal tokens.
  - Service resources from cgroup v2 (`/sys/fs/cgroup`): active cgroups only (`pids.current > 0`), systemd system/user `.service` units, `.scope` units, and Docker scopes (`docker-<id>.scope` -> `docker:<12-char-id>`); `.slice`/`init.scope`/non-service/plain non-unit dirs excluded. Columns: Tasks, %CPU (`Δusage_usec`), Memory (`memory.current`), Input/s (`Δio.stat rbytes`), Output/s (`Δio.stat wbytes`). dirfd-based `openat`/`fdopendir` traversal, same-fd `fstat()` identity+reads, rolling full-path hash for deep/recreated cgroups. Baseline rows are indexed in a path-identity hash table (`path_hash` -> state slot) with a free list and dev/inode recreation validation, making refresh lookup/allocation O(1) amortized (periodic O(N) index rebuild) instead of scanning all baselines per service. Candidates are selected with **bounded streaming top-K min-heaps (K=512) per supported sort key CPU/Memory/IO** over all active candidates (O(n log K), fixed candidate memory), then unioned/deduplicated into a bounded snapshot array (`3*K=1536`) by cgroup identity (`path_hash`/`dev`/`ino`, not display name) and qsort-sorted; same-named services in different slices remain distinct, and beyond-512 high-memory or high-IO low-CPU services still enter and sort first for `m`/`i`. `io.stat` is streamed line-by-line with `getline` and bounded accumulators; missing/malformed resets baseline; empty readable `io.stat` is zero traffic after baseline.
  - GPU detection at startup: NVIDIA (`/dev/nvidia*` + executable `nvidia-smi`) or AMD sysfs (`gpu_busy_percent`/VRAM/hwmon temperature). NVIDIA queries are async across event-loop turns: nonblocking pipe setup failure aborts launch (no blocking read / no leftover child), pipe read with **bounded work per poll (max 8×1024 bytes then yield)**, `waitpid(WNOHANG)`, 500 ms timeout, `SIGKILL` + deferred nonblocking reap, 50 ms poll wake. First CSV line retained in bounded buffer; subsequent multi-GPU lines drained via bounded scratch; per-field parsing (`[N/A]` blanks only that field); used/total sides formatted independently. While paused, UI polls/reaps/times out NVIDIA (and mount helper slots) without sampling/publishing; a result captured during pause keeps its **completion monotonic timestamp** (`pending_gpu_timestamp`) when published on resume, preserving the actual sample time/gap instead of stamping old readings at resume time. No GPU => zero subprocesses and localized notice.
  - All rates use the real monotonic `Δt`; first samples and counter rollbacks discard the sample and rebuild the baseline; unreadable/missing/malformed data degrades to `--` without crashing.
- TUI (`src/ui.c/.h`, ncursesw):
  - Three pages: **1 Overview** (CPU, Memory used/%, Swap used/%, GPU with independent per-field display or localized notice, Public/Internal TX with configured interface names, Disk Usage showing `-- [stale]` for stale primary mount, Disk Read/Write, await, svctm, max-disk IO Busy — every metric has a time-positioned Braille chart with current value/Y-axis min/max; per-series gap intervals; enabled rules draw dashed neutral/dim reference lines and color only actual breach data cells yellow/red, splitting segments at threshold crossings; a reference line sharing a cell with normal data never colors that cell as an alert), **2 Services** (live sortable table over CPU/Memory/IO top-K union, selection/scrolling, localized empty placeholder), **3 Disk Details** (larger per-disk charts, mount usage bars with `[stale]` entries, vertical scrolling; mount-row threshold coloring respects `[rules.disk] enabled`; aggregate overview covers all physical disks).
  - Keys: `1/2/3` pages; `←/→` time window 60s / 5min / 15min (clamped to `history_seconds`); `l` live zh/en toggle; `p` pause/resume sampling and refresh (paused marker shown, no fake Δt spikes; paused loop still polls async GPU work); `r` clear history and rebuild baselines; `↑/↓` scroll/select; `c/m/i` service sort; `?` scrollable help overlay (`↑/↓`, `PgUp/PgDn`, `j/k` scroll; any other key closes; a pinned hint row stays visible and wrapped bilingual notes include full effective public/internal interface lists); `q` quit.
  - The scheduler wakes at the earliest due collector (and at 50 ms poll intervals for async GPU work / short reap window of a killed mount helper). Mount helpers run as child processes and publish independently; reset sends SIGTERM without waiting, timeout/exit sends SIGKILL + `waitpid(WNOHANG)`. Ring capacities derive from the minimum positive collector period so `history_seconds` coverage holds for all groups; ring groups append only at their own timestamps, and paused mount/GPU completions retain their captured completion timestamp (old sample time, preserving gaps) instead of being stamped at resume. Collector path/test overrides: `MTRTOOL_DEV_ROOT`, `MTRTOOL_SYS_DRM_ROOT`, `MTRTOOL_NVIDIA_SMI_PATH`, `MTRTOOL_PROC_MOUNTS`, `MTRTOOL_CGROUP_ROOT`, `MTRTOOL_MOUNT_PROBE_HELPER` (unset keeps host defaults).
  - Checks/falls back to a UTF-8 locale (`C.UTF-8`/`C.utf8`/`en_US.UTF-8`) before curses and rejects non-UTF-8 with a localized error; uses `newterm()` to fail cleanly on missing terminfo. Enters the alternate screen, handles `KEY_RESIZE`, restores the terminal/cursor on `q`, `SIGINT`, and `SIGTERM`, and fails with a localized error and non-zero exit for non-TTY stdin/stdout or `TERM=dumb`.
- Unit tests (`tests/test_unit.c` + fixtures in `tests/fixtures/`): config/defaults/env/line errors, i18n, UTF-8/locale helpers, formatting, GPU memory formatting, Braille charts (empty/flat/NaN/time/gap/threshold split 10→100 crit=95, and 2-row `0→84 vs crit=95` same-cell reference-line classification via `ui_chart_cell_class`), ring capacity (`interval_seconds=10/history_seconds=900`), ring store/window/recycling/mount_key/group masks, service sorting, collector fixture tests in workspace `build/test_tmp`: CPU/memory/network/disk IO (await/svctm/busy/read-clock/clamp/aggregation/>16 disks and unsigned delta overflow sum), malformed/rollback/missing, virtual topology, remote mount allowlist, disk df math/long mounts/identity dedup, **helper-process mount probing** (deterministic fixture helper for arithmetic/scheduling so no test depends on the host root fs type, `/proc`-as-ext4 magic rejection as a separate real-helper check, helper open/arg failure, fake helper delayed success, shorter second response retained fresh, device/fstype identity change invalidates old cache, 20 bind aliases + new mount visible after `st_dev` dedup, per-mount store updates/timestamps and paused mount completion timestamp, hang retain/timeout stale, decoded-path overflow skipped before helper spawn, healthy mount publishing while another hangs, reset/stuck-slot no duplicate helpers and nonblocking destroy), cgroup v2 openat/deep path/streaming >8191-byte `io.stat`, **same display-name services in different slices retained**, 700-service repeated refresh timing, **>512 active cgroups picked by actual readdir order** and **top-K CPU/Memory/IO union beyond position 512**, NVIDIA async success/multi-GPU long output/per-field `[N/A]`/timeout/flood bounded reads/signal+destroy/pause timeout+reap and paused completion timestamp, GPU-absent, scheduler masks, stubs.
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
- Environment overrides: `MTRTOOL_FEISHU_WEBHOOK` and `MTRTOOL_FEISHU_SECRET` (non-empty values override `webhook` / `secret` from the config file). Test/container path overrides: `MTRTOOL_DEV_ROOT`, `MTRTOOL_SYS_DRM_ROOT`, `MTRTOOL_NVIDIA_SMI_PATH`, `MTRTOOL_PROC_MOUNTS`, `MTRTOOL_CGROUP_ROOT`, `MTRTOOL_MOUNT_PROBE_HELPER` (unset/empty keeps host defaults).
- **Never commit a real webhook or secret to the repository.** Prefer environment variables or a `0600` config file; if a config file containing a non-empty webhook/secret is readable by group/others, the program prints a warning and does not change permissions automatically.
- A missing default config file falls back to built-in defaults; an explicit `--config` file that is missing or invalid reports an error and exits non-zero.
- Keys: `[general] language`; `[sampling]` `interval_seconds`, `history_seconds` (history points per series and maximum chart window), `disk_usage_seconds`, `services_seconds`; `[network]` comma-separated public/internal interface lists (defaults `eth0` / `tailscale0`); `[alerts] enabled`; `[alerts.feishu]` `webhook`/`secret`/`timeout_seconds`; six rules (`[rules.cpu]`, `[rules.memory]`, `[rules.swap]`, `[rules.disk]`, `[rules.io_busy]`, `[rules.await]`) with `enabled/warn/crit/for_seconds/cooldown_seconds` (thresholds also color TUI values; rule evaluation itself is v0.3).

## Metrics summary (implemented in v0.2)

All rates use the real monotonic interval `Δt`; counter rollback (`Δ < 0`) discards the sample and rebuilds the baseline. Unavailable values render `--`.

| Metric | Source | Formula / definition |
|---|---|---|
| CPU utilization % | first `cpu` line of `/proc/stat` | `busy = total - idle - iowait`; `% = Δbusy / Δtotal × 100` |
| Memory / Swap | `/proc/meminfo` | memory `used = MemTotal - MemAvailable` (MB and %); Swap separately uses `SwapTotal - SwapFree` |
| GPU | `/dev/nvidia*` + `nvidia-smi` or AMD sysfs | only when GPU exists (2 s); async nonblocking query with bounded reads per poll (500 ms timeout, signal-safe, 50 ms poll wake, paused-loop reaping), first CSV line retained/drained multi-GPU output, per-field `[N/A]` parsing, independent used/total formatting; paused completion keeps completion timestamp; no GPU => no subprocess + localized notice |
| Public/internal outbound Mbps | `/proc/net/dev` (full scan) | configured interfaces: `Δtx_bytes × 8 / 1_000_000 / Δt`; defaults public=`eth0`, internal=`tailscale0`; multiple comma-separated interfaces are summed; `lo` ignored; overview labels show the configured interfaces and the single-NIC caveat |
| Disk usage | per-mount helper child process (`stat`/`statvfs`/`statfs`) | local-fs allowlist; helper validates `statfs` magic vs recorded fstype (rejects overmount NFS/FUSE as stale); per-mount slot at most one in-flight helper; timeout/cancel SIGKILL+WNOHANG no wait, D-state child cannot block main exit; healthy mounts publish independently, failed/timed-out are `[stale]` NAN; full `getline`/`mount_key`, decoded overflow skipped; df-style used %; dedup by `st_dev` (default 5 s) |
| Disk read/write KB/s | `/proc/diskstats` | whole physical disks only (partitions + `dm-*`/`md*`/`zd*`/virtual topology/`slaves` excluded; aggregate covers all physical disks while details list up to 16): `Δsectors × 512 / 1024 / Δt` using read-time timestamp |
| IO await ms | `/proc/diskstats` | `(Δms_reading + Δms_writing) / Δ(reads + writes)` (`--` when denominator is 0) |
| IO svctm ms | `/proc/diskstats` | `Δms_doing_IO / Δ(reads + writes)` (approximation; `--` when denominator is 0) |
| IO busy % | `/proc/diskstats` | per physical disk: `Δms_doing_IO / Δwall_ms × 100`; overview reports the maximum per-disk busy% (0-100) and page 3 shows each disk |
| Services table | cgroup v2 | Service / Tasks / %CPU / Memory / Input/s / Output/s; active systemd system/user services, `.scope`, Docker scopes; `.slice`/non-service excluded; dirfd `openat` identity/read + rolling path hash; bounded streaming top-K heaps per CPU/Memory/IO key (K=512), deduplicated union snapshot up to 1536 and qsort; `io.stat` streamed line-by-line; empty readable `io.stat` = zero traffic after baseline; missing/malformed = `--`; sample interval 2 s |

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
