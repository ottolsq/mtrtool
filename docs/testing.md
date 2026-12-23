# mtrtool testing and verification

This document summarizes how tests are built/run, what the automated suite covers, how integration and PTY
verification are performed, and which test-only environment variables exist. Implementation details and the full
environment list are in [`implementation.md`](implementation.md); known unfixed review items and their test gaps are in
[`known-issues.md`](known-issues.md).

## 1. Running the build and tests

Run from the repository root:

```sh
make clean && make
make test
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 make test
```

- `make` compiles with `gcc -std=c11 -Os -Wall -Wextra -Werror` (production build is linked with `-Wl,-s` and
  size-optimized) and links only `-lncursesw -lcrypto -lm`. It should build with zero warnings and no new runtime
  dependencies.
- `make test` builds `build/test_unit` and also builds `mtrtool`, because the suite runs subprocess integration tests
  for `daemon`/`watch`, `export`, `report`, and `test-feishu` against the built binary.
- The Makefile probes whether the toolchain supports `-fsanitize=address,undefined`; when supported, the test binary
  is built with ASan + UBSan and the full suite should pass with no sanitizer reports. When unsupported, it falls back
  to a plain build.
- Test fixtures come from `tests/fixtures/`; temporary test data lives under `build/test_tmp/mtrtool_XXXXXX` inside the
  workspace. The suite prints a summary (`Total: N tests, N checks, N failures` / `RESULT: PASS|FAIL`) and exits
  non-zero on any failure.
- The suite uses only workspace temporary directories, fake curl scripts (`MTRTOOL_CURL_PATH`), injected clocks
  (`MTRTOOL_TEST_NOW_EPOCH`), and fixture files. It never writes `/var/lib` or `/etc`, never installs services, and
  never contacts real Feishu or network endpoints. Legacy v0.3 `watch` tests were updated for the v0.4a daemon
  behavior and disable storage in their generated configs.

## 2. Test-only environment

Never set these in production. The full list with implementation notes is in
[`implementation.md`](implementation.md) §2.

- `MTRTOOL_CURL_PATH` — override `/usr/bin/curl` with a fake script (tests/compatibility).
- `MTRTOOL_TEST_NOW_EPOCH` — deterministic wall-clock base (advancing with the monotonic clock) for daily report,
  export, and report timing; `MTRTOOL_TEST_REPORT_PREP_DELAY_MS` — delay async report preparation.
- Scheduling/barrier hooks: `MTRTOOL_TEST_STATE_LOAD_DELAY_MS`, `MTRTOOL_TEST_STATE_LOAD_BARRIER`,
  `MTRTOOL_TEST_RECEIPT_DELAY_MS`, `MTRTOOL_TEST_RECEIPT_BARRIER`, `MTRTOOL_TEST_FINALIZE_BARRIER`,
  `MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT`, `MTRTOOL_TEST_PREP_INTENT_BARRIER`.
- Fault hooks: `MTRTOOL_TEST_EVENT_FLOCK_FAIL`, `MTRTOOL_TEST_CLEANUP_META_BARRIER`, `MTRTOOL_TEST_APPEND_DIR_BARRIER`,
  `MTRTOOL_TEST_ATOMIC_TEMP_FORCE_NAME`, `MTRTOOL_TEST_DAEMON_CACHE_STATS`, `MTRTOOL_TEST_DAEMON_CACHE_LOOKUP`,
  `MTRTOOL_TEST_EXPORT_PARENT_BARRIER`, `MTRTOOL_TEST_EXPORT_BEFORE_ALIAS_BARRIER`,
  `MTRTOOL_TEST_RECORD_DIR_FSYNC_ERRNO`.
- Collector path/helper overrides (unset/empty keeps host defaults): `MTRTOOL_DEV_ROOT`, `MTRTOOL_SYS_DRM_ROOT`,
  `MTRTOOL_NVIDIA_SMI_PATH`, `MTRTOOL_PROC_MOUNTS`, `MTRTOOL_CGROUP_ROOT`, `MTRTOOL_MOUNT_PROBE_HELPER`,
  `MTRTOOL_PROC_DISKSTATS`, `MTRTOOL_SYS_BLOCK_ROOT`, `MTRTOOL_PROC_LOADAVG`.

## 3. Coverage summary

The single test binary (`tests/test_unit.c`) contains the following groups; the list summarizes existing coverage and
does not replace the individual assertions.

### v0.1/v0.2 foundations and collectors

- Configuration: defaults, full file, comments/quotes, errors, unknown keys/sections, environment overrides,
  `config.example.ini` matching defaults, localized validation details with `path:line`.
- i18n zh/en keys, runtime `--lang` override, UTF-8 display width/truncation, formatting helpers, GPU memory
  formatting, locale helpers, Braille canvas/charts (empty, single-point, flat, NaN, timed axes, gaps, threshold splits,
  same-cell reference-line classification).
- Metrics: snapshot structures, ring buffers, counter deltas, window/reset/recycling, group masks, mount-key identity,
  history capacity sizing (`interval_seconds=10`, `history_seconds=900`), service sorting.
- Collectors: CPU/memory/network parsing, malformed/rollback/overflow inputs, disk IO await/svctm/busy/read-clock/
  clamp/aggregation/>16 disks/unsigned delta overflow, virtual/stacked topology tests, remote mount allowlist, disk df
  math/long paths/identity dedup, scheduler masks, GPU absent/fake NVIDIA/async/flood/timeout/pause timestamps.
- Mount helper-process tests use deterministic fixture helpers (no dependency on the host root filesystem type) and
  cover open/argument failure, delayed success, shorter subsequent response freshness, device/fstype identity change
  invalidation, 20 bind aliases deduped by `st_dev`, per-mount store timestamps and paused completions, hang/timeout to
  stale, path overflow skipped before helper spawn, healthy mounts publishing while another hangs, reset/stuck-slot
  handling, and real-helper magic rejection of `/proc` advertised as ext4.
- cgroup v2: `openat`/deep paths/streamed >8191-byte `io.stat`, same display name in different slices retained,
  700-service repeat refresh, services beyond position 512 selected in actual readdir order, CPU/Memory/IO top-K union
  beyond 512, 4096-service report generation with bounded top-5 memory/time, 12000-file series enumeration timing.
- TUI-adjacent helpers: status strings, chart cell classification, service sorting, locale fallback helpers. The
  curses UI itself needs a real terminal (see §4).

### v0.3 alerts and Feishu

- Alert state machine: disabled rules, NaN/Inf no-op, OK→PENDING at `>= warn`, PENDING cancellation at `< warn`,
  exact `for_seconds` boundary, WARN/CRIT firing, hysteresis recovery (`<= warn`), escalation bypassing cooldown,
  same-level cooldown and re-notification, CRIT→WARN downgrade, CRIT recovery, duration/threshold/rule_index fields,
  zero-timestamp boundary, and input validation.
- Feishu: `feishu_sign` known vectors and argument/buffer errors; payload JSON escaping and UTF-8; per-`cfg->language`
  zh/en text independent of global i18n; signed vs unsigned top-level `timestamp`/`sign`; webhook URL host/port/scheme
  validation and rejection cases; redaction never logging the full webhook/secret.
- Fake curl (`MTRTOOL_CURL_PATH`): verifies args/headers/URL/stdin JSON; success requires numeric top-level `code: 0`
  or `StatusCode: 0`; rejects nonzero exit, non-JSON, empty response, string/nested values, malformed JSON/trailing
  garbage/invalid UTF-8, stderr-only JSON, output exceeding the 4095-byte capture cap, and embedded NUL; checks
  separate stdout/stderr bounded draining without deadlock; async busy/cancel/SIGKILL timeout and pid liveness; redacted
  failure snippets.
- CLI and `watch`/`test-feishu` subprocess integration: localized stdout/stderr, startup/setup failure exit 1, SIGINT/
  SIGTERM/SIGHUP graceful exit 0, alert trigger/send, fake-curl failure keeps daemon running, alert JSON validity,
  logs without full webhook/secret, no residual curl child, default-config environment fallback, and runtime `--lang`
  override behavior.

### v0.4a storage, export, report, and daemon

- Config: new v0.4a keys/defaults/boundaries/errors (`daily_time`, `default_range`, `MTRTOOL_STORAGE_DIR`, default-config
  fallback, localized zh/en validation details with `path:line`).
- Storage codec/files: record encode/decode sizes, little-endian layout, NaN, header magic/version/size; append/range
  reads, cross-date rollover, corrupt skip, truncated-tail ignore, interrupted-tail repair (truncate then append and
  decode), meta TSV escaping/dedup, event JSONL, state validation, lock behavior, out-of-order forensic appends,
  invalid-UTF-8 event sanitization and partial-tail repair.
- Safety and retention: symlink subdir rejection in ensure/read/list/cleanup with external files untouched and meta
  preserved on incomplete history scan; strict retention filename matching (old valid disk deleted, unrelated/invalid
  dated names kept), 7d/30d/30d boundaries and meta pruning; validated dirfd/ancestor root identity, symlink/FIFO/hard
  link rejection for state/history/events/meta/lock/archive; atomic temp collision retry.
- History aggregation: 10/60/300 s buckets, alignment, gaps/NAN, cross-day, no out-of-range files, and
  `start=0,end=INT64_MAX,bucket=1` overflow safety.
- Export: all types, CSV escaping, `--name`, no-data exit 1, unwritable/usage errors, alias rejection (direct/
  relative/symlink/hard link and history symlink entry/target), output parent dirfd swap protection, atomic temp+rename
  preserving existing output on failure, 0600 permissions under umask, comma-locale (`de_DE.UTF-8`) CSV/JSONL/config
  numeric stability.
- Report generation: zh/en content and numbers, 24 h window, partial windows, insufficient previous coverage/no
  comparison, mount peak/comparison, stale markers, service top 5, event stats, sampling integrity, empty storage.
- Report scheduling/CLI: `daily_time`, once per local date, catch-up, retries (max 3 at 300 s), non-decreasing
  watermark after clock rollback, no-data skip leaving state untouched, storage disabled; CLI print/`--send`/failure/
  no-data/later-data catch-up/state-save failure exit 1/report-lock waiting.
- Daemon integration (subprocesses with isolated cgroup/mount/disk fixtures, no host `/`/cgroup dependency): 5 s raw
  records, disk/mount/service files + meta, events JSONL, alert send + signature, alerts-disabled gating (no curl/alert
  events with enabled rules), no secret leakage, SIGTERM/SIGINT exit 0, slow in-flight report curl cancel/reap with no
  residual curl, async report not blocking history writes, restart append without overwrite, sampling gap via
  SIGSTOP/SIGCONT and recovery after failed history writes, single-instance conflict exit 1, unwritable/invalid
  storage exit 1, storage disabled still alerts + report warning, daily report catch-up/crossing/disabled/failure retry
  state, manual `report --send` suppressing same-day daemon resend, delivered-but-state-save-failure retries state
  without resending and no resend after restart, sample timestamp alignment with raw<sampling and cross-midnight
  rollover, no-data skip then restart catch-up, >512 services and >255-byte cgroup paths persisted and exported.

### Review hardening covered by tests

The v0.4a review rounds added regression coverage for the high-risk boundaries. Highlights (see the original review
notes/PR history for every individual case):

- Async report/finalization keeps sampling and history writing while the event-log flock is occupied; SIGTERM exits
  within the design budget (<1.5 s in tests) on success, failure, no-data skip, missing-webhook/curl-start failure, and
  finalizer launch failure; queued event drops are counted.
- Cross-midnight delivery uses explicit `report_date` with completion `ts`; reconciliation can repair state from
  receipt/events; truncated/malformed/field-incomplete `report_sent` lines never advance the watermark; unreadable old
  event files still allow newer proof and incomplete scans without proof conservatively withhold sending.
- Per-date state machine: `report-state/YYYY-MM-DD` creation/delivery/failure; D `unknown` survives D+1 failure and clock
  rollback; per-date attempts/backoff independent (D 3 attempts do not cap D+1; same-day rollback manual refusal); failure
  backoff uses slow-curl failure completion time; prep cancellation after intent removes matching intent or restores
  prior failed metadata; sync shutdown fallback writes `failed`/`unknown`; strict parser rejects duplicate date/status,
  truncation, trailing garbage and embedded NUL; strict directory-fsync error (`EINVAL` hook) and `report-state` path
  conflict refuse send before curl; shutdown budget exhaustion leaves durable intent and blocks resend after recovery.
- Storage/export safety: ancestor/path symlink swaps and real-directory replacement rejected with external trees
  untouched; export holds the output parent dirfd through `openat`/`renameat`/`unlinkat`; moving the held parent onto
  the storage path between open and alias check writes nothing; event lines with embedded NUL/binary data skipped;
  state/watermark strict validation; 4000-row service meta upsert and 4096-service report generation stay bounded;
  cleanup meta-dirfd swap barrier leaves external metadata untouched; state/metadata old predictable temp names and
  final symlinks cannot truncate external targets.
- Large/edge fixtures: >16 physical disks (20) persisted while snapshot caps at 16; mount coverage raw=300/disk=5;
  raw<sampling sample timestamp alignment; loadavg captured in fast snapshot and reused on retry/misaligned tick;
  4095-byte service path contract; 85 test groups all passing under ASan+UBSan when the toolchain supports it.

## 4. PTY and integration verification

- **Automated integration:** `make test` runs the built `mtrtool` as a subprocess for CLI help/version, `test-feishu`,
  `daemon`/`watch`, `export`, and `report`, using fake curl, fixture cgroup/mount/disk trees, injected clocks, and
  barrier/fault hooks. Tests assert exit codes, localized stdout/stderr, event JSONL contents, record files/meta, lock
  behavior, no residual curl children, and no secret leakage. They do not write `/etc` or `/var/lib` and do not contact
  the network.
- **TUI PTY / manual verification:** `tests/test_unit.c` does not drive the curses TUI through an automated PTY. Use a
  real TTY (for example a local terminal or `script`/tmux PTY) with `TERM != dumb` and verify:
  1. `./mtrtool` and `./mtrtool tui --lang en` enter the alternate screen and show pages `1` Overview, `2` Services,
     `3` Disk Details; `1/2/3` switch pages, `←/→` window changes, `↑/↓` scrolls/selects, `c/m/i` re-sorts services.
  2. Braille charts, current values, Y-axis min/max, `--` for unavailable data, threshold reference lines/colors,
     `[stale]` mount rows, and help overlay scrolling (`?`, `↑/↓`, `PgUp/PgDn`, `j/k`; any other key closes) render
     without corruption at 80×24 and 120×30, including after `KEY_RESIZE`.
  3. `l` toggles zh/en live; `p` pauses/resumes and shows the paused marker without Δt spikes; `r` clears history and
     rebuilds baselines; `q`, `SIGINT`, and `SIGTERM` restore terminal/cursor and exit cleanly.
  4. Non-TTY stdin/stdout or `TERM=dumb` prints a localized error and exits non-zero; a non-UTF-8 locale is rejected
     with a localized error (UTF-8 fallback `C.UTF-8`/`C.utf8`/`en_US.UTF-8` is attempted first).
  5. During v0.2/v0.4 development, PTY checks with fake mount helpers/fs-type hooks were used to inspect helper
     failures, stale-mount rendering, and page-3 updates; those are manual/development checks, not part of `make test`.

## 5. Not verified / follow-up

- Real systemd system service installation, enable/start/stop and `journalctl` inspection on the maintainer host.
- A real 7-day raw retention run and real Feishu webhook delivery of alerts/daily reports (tests use
  `https://example.invalid/...` and fake curl; no real request is made).
- Real host clock jump/date rollback and midnight rollover (exercised with pure helpers and injected timestamps, not by
  changing the host clock).
- The manual operator flow for real `report-state/YYYY-MM-DD` delivered/not-delivered repair is described and tested via
  conservative refusal/hints, but has not been executed against a real Feishu delivery; kernel-level slow filesystem/
  fsync fault injection was not performed (tests use injected hooks/barriers and path conflicts).
- Known review findings that remain unfixed at merge and their test-detail gaps (including long wait loops, missing
  complete-line assertions, and extreme report/storage boundary cases) are itemized in
  [`known-issues.md`](known-issues.md).
