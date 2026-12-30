# mtrtool testing and verification

This document summarizes how tests are built/run, what the automated suite covers, how integration and PTY
verification are performed, and which test-only environment variables exist. Implementation details and the full
environment list are in [`implementation.md`](implementation.md); known unfixed review items and their test gaps are in
[`known-issues.md`](known-issues.md).

## 1. Running the build and tests

Run from the repository root:

```sh
make clean && make
make check-docs
make test
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 make test
```

- `make` compiles with `gcc -std=c11 -Os -Wall -Wextra -Werror` plus explicit hardening flags
  (`-fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3 -fPIE -pie -Wl,-z,relro,-z,now,-z,noexecstack`),
  `-Wl,-z,pack-relative-relocs` (DT_RELR; runtime glibc >= 2.36; `NO_DT_RELR=1` opt-out) and production stripping
  (`-Wl,-s`), plus release-only `-flto=auto` (test objects stay non-LTO), and links only `-lncursesw -lcrypto -lm`. It
  should build with zero warnings and no new runtime
  dependencies. Release binary target is < 350,000 B (0.5.5: 334,240 B; 0.5.6: 346,528 B; 0.5.7/0.5.8 keep 346,528 B; 0.5.9: 330,144 B; 0.5.10: 334,240 B; 0.5.11: 334,240 B; see
  the v0.5.6 batch below for local performance benchmarks).
- `make check-docs` runs `scripts/check_docs.py`: README.md <=150 lines/<=12,000 B, README.zh-CN.md <=152
  lines/<=12,100 B, max 160 characters per line, plus local Markdown link targets in README/docs/CHANGELOG. It also
  runs as a dependency of `make test` and returns non-zero on failure. `.github/workflows/ci.yml` runs the same
  sequence (`make clean && make`, `make check-docs`, sanitizer `make test SANITIZE=1`) on ubuntu-24.04; first remote
  run `52213302720` exposed a runner-only report child fd 0 bug (fixed in 0.5.5, see below) and the re-run passed.
- `make` alone builds only the production `./mtrtool` from `build/obj` (no test hooks). `make test` builds
  `build/test_unit` (ASan+UBSan instrumented test runner), `build/mtrtool_test` (the subprocess/PTY test binary,
  compiled with `-DMTRTOOL_TEST_HOOKS`) and the production `./mtrtool` (needed only by the hook-gating regression test
  that asserts production ignores test env overrides). The suite runs subprocess integration tests for
  `daemon`/`watch`, `export`, `report`, and `test-feishu` against `MTRTOOL_TEST_BIN` (`build/mtrtool_test`), never
  against a hook-enabled binary named `mtrtool`.
- The Makefile probes whether the toolchain supports
  `-fsanitize=address,undefined,float-cast-overflow`; since 0.5.10 the probe is lazy (evaluated only for test
  targets) so `make check-docs`/release builds/`make clean` never invoke the compiler; when supported, test objects and `build/mtrtool_test` are built
  with those sanitizers (`-fno-omit-frame-pointer -g`) and the full suite should pass with no sanitizer reports.
  When unsupported, it falls back to a plain build.
- Both object trees use `-MMD -MP` and include generated `.d` files, including `build/test_obj/main.d` for the test
  CLI; changing a header is verified with `make -n SANITIZE=0 -W src/metrics.h all` and (0.5.8/0.5.9)
  `make -n -W src/common.h build/mtrtool_test` (affected objects including `build/test_obj/main.o` recompile instead
  of reporting nothing to be done).
- Test fixtures come from `tests/fixtures/`; temporary test data lives under `build/test_tmp/mtrtool_XXXXXX` inside the
  workspace. The suite prints a summary (`Total: N tests, N checks, N failures` / `RESULT: PASS|FAIL`) and exits
  non-zero on any failure.
- v0.4b adds pure UI/logo/axis/donut/history tests and an automated PTY integration suite (`ui_pty`) that drives
  `build/mtrtool_test` through a real PTY with a small terminal emulator and fixture cgroup/mount/disk/history data.
- The suite uses only workspace temporary directories, fake curl scripts (`MTRTOOL_CURL_PATH`), injected clocks
  (`MTRTOOL_TEST_NOW_EPOCH`), and fixture files. It never writes `/var/lib` or `/etc`, never installs services, and
  never contacts real Feishu or network endpoints. Legacy v0.3 `watch` tests were updated for the v0.4a daemon
  behavior and disable storage in their generated configs.

## 2. Test-only environment

Never set these in production. They are compiled out of the production binary: only test objects/
`build/mtrtool_test` are built with `-DMTRTOOL_TEST_HOOKS`, and `util_test_env()` returns NULL in production builds
(verified by the `production_hooks_ignored` test). The full list with implementation notes is in
[`implementation.md`](implementation.md) §2.

- `MTRTOOL_CURL_PATH` — override `/usr/bin/curl` with a fake script (tests/compatibility); while set, the curl child
  also receives `FAKE_CURL_*` / `FAKE_OUT_FILE` / `FAKE_ERR_FILE` behavior switches.
- `MTRTOOL_TEST_NOW_EPOCH` — deterministic wall-clock base (advancing with the monotonic clock) for daily report,
  export, and report timing; `MTRTOOL_TEST_REPORT_PREP_DELAY_MS` — delay async report preparation.
- Scheduling/barrier hooks: `MTRTOOL_TEST_STATE_LOAD_DELAY_MS`, `MTRTOOL_TEST_STATE_LOAD_BARRIER`,
  `MTRTOOL_TEST_RECEIPT_DELAY_MS`, `MTRTOOL_TEST_RECEIPT_BARRIER`, `MTRTOOL_TEST_FINALIZE_BARRIER`,
  `MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT`, `MTRTOOL_TEST_FINALIZE_CHILD_EXIT` (0.5.9: finalizer child exits 1
  before writing anything to exercise bounded relaunch/durable-failure), `MTRTOOL_TEST_PREP_INTENT_BARRIER`,
  `MTRTOOL_TEST_PREP_GENERATE_BARRIER` (0.5.11: pauses prep after report generation before pinned-root archive/intent
  writes), `MTRTOOL_TEST_PREP_EXIT_BEFORE_HEADER` (0.5.8; 0.5.11: exits before any header/intent/state while the
  parent still holds `report.lock`; a non-`1` value is treated as a marker path), `MTRTOOL_TEST_PREP_BUDGET_MS`
  (0.5.11: prep runtime budget override), `MTRTOOL_TEST_RECORD_DIR_FSYNC_DELAY_MS`,
  `MTRTOOL_TEST_RECORD_READ_FAIL_COUNT` (`>0`/`<0`, 0.5.10), `MTRTOOL_TEST_RECORD_READ_ERRNO`,
  `MTRTOOL_TEST_RECORD_FSTAT_FAIL_COUNT` (`>0`/`<0`, 0.5.11 fstat EIO injection),
  `MTRTOOL_TEST_RECORD_FSTAT_ERRNO`. Old 0.5.8–0.5.10 lock-fd handoff hooks (`MTRTOOL_TEST_LOCK_FD_TRUNCATE`,
  `MTRTOOL_TEST_PREP_SKIP_LOCK_FD`, `MTRTOOL_TEST_PREP_LOCK_FD_DELAY_MS`) were removed with the SCM_RIGHTS handoff.
- Fault hooks: `MTRTOOL_TEST_EVENT_FLOCK_FAIL`, `MTRTOOL_TEST_CLEANUP_META_BARRIER`, `MTRTOOL_TEST_APPEND_DIR_BARRIER`,
  `MTRTOOL_TEST_ATOMIC_TEMP_FORCE_NAME`, `MTRTOOL_TEST_DAEMON_CACHE_STATS`, `MTRTOOL_TEST_DAEMON_CACHE_LOOKUP`,
  `MTRTOOL_TEST_DAEMON_META_STATS` (bounded service-meta batch stats),
  `MTRTOOL_TEST_EXPORT_PARENT_BARRIER`, `MTRTOOL_TEST_EXPORT_BEFORE_ALIAS_BARRIER`,
  `MTRTOOL_TEST_RECORD_DIR_FSYNC_ERRNO`, `MTRTOOL_TEST_HEADER_SHORT_WRITE`,
  `MTRTOOL_TEST_META_INDEX_MAX_ROWS` / `MTRTOOL_TEST_META_INDEX_MAX_BYTES` (0.5.8 index fallback limits),
  `MTRTOOL_TEST_EVENT_FSYNC_DELAY_MS` / `MTRTOOL_TEST_EVENT_FSYNC_DELAY_FILE` (0.5.10 slow event-fsync hooks),
  `MTRTOOL_TEST_EVENT_APPEND_FAIL` (0.5.11 helper event-append failure injection).
- Collector path/helper overrides (unset/empty keeps host defaults): `MTRTOOL_DEV_ROOT`, `MTRTOOL_SYS_DRM_ROOT`,
  `MTRTOOL_NVIDIA_SMI_PATH`, `MTRTOOL_PROC_MOUNTS`, `MTRTOOL_CGROUP_ROOT`, `MTRTOOL_MOUNT_PROBE_HELPER`,
  `MTRTOOL_PROC_DISKSTATS`, `MTRTOOL_SYS_BLOCK_ROOT`, `MTRTOOL_PROC_LOADAVG`.
- Test runner only (not compiled into `mtrtool` or `build/mtrtool_test`): `MTRTOOL_TEST_ONLY` — substring filter
  selecting `run_test` groups for faster local iteration; unset runs the full suite.

## 3. Coverage summary

The single test binary (`tests/test_unit.c`) contains the following groups; the list summarizes existing coverage and
does not replace the individual assertions.

### v0.1/v0.2 foundations and collectors

- Configuration: defaults, full file, comments/quotes, errors, unknown keys/sections, environment overrides,
  `config.example.ini` matching defaults, localized validation details with `path:line`, and permission-warning
  attribution (env-only credentials vs loose file credentials via `fstat`).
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
- Feishu: `feishu_sign` Feishu custom-bot known vector (`fiWS2+...` for `1700000000`/`secret`, key = timestamp+"\n"+secret,
  empty message) and argument/buffer errors; payload JSON escaping and UTF-8; per-`cfg->language`
  zh/en text independent of global i18n; signed vs unsigned top-level `timestamp`/`sign`; webhook URL host/port/scheme
  validation and rejection cases; redaction never logging the full webhook/secret.
- Fake curl (`MTRTOOL_CURL_PATH`): verifies `-q` first, `--globoff`, `--proto =https`, `--proto-redir =https`,
  `--max-redirs 0`, payload `@/dev/fd/3`, URL only in curl config on stdin (never argv) and a minimal child env
  (PATH/proxy/CA; no credentials/HOME); HTTPS-only validation/rejection; HTTP 2xx required (HTTP 500/302 with a
  success-shaped body and missing status fail) across alert/test-feishu/daily-report entry points; success requires
  numeric top-level `code: 0` or `StatusCode: 0`; rejects nonzero exit, non-JSON, empty response, string/nested values, malformed JSON/trailing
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
  decode), first-header short-write rollback (`MTRTOOL_TEST_HEADER_SHORT_WRITE`) with retry and pre-existing
  short-header CORRUPT rejection, meta TSV escaping/dedup, event JSONL, state validation, lock behavior, out-of-order forensic appends,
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
  prior failed metadata; bounded async shutdown finalization writes `failed`/`unknown` (no parent sync fallback since
  0.5.8); strict parser rejects duplicate date/status,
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
  4095-byte service path contract; 85 v0.4a test groups (89 total including the v0.4b groups below) all passing under
  ASan+UBSan when the toolchain supports it.

### Second security/hardening batch (v0.5.3)

- Display/input safety: `util_sanitize_display` C0/C1/ESC/CR/LF/tab/bidi/invalid-UTF8 and idempotence/truncation cases;
  hostile service/mount names with ESC/tab/newline/CR/U+202E in report text, Feishu payloads, event JSONL and CSV
  exports stay safe while meta raw identity is preserved; PTY hostile-name test (`ui_hostile_names_pty`) asserts raw
  terminal output never contains injected OSC ESC sequences or U+202E bytes while the sanitized names render.
- CSV formula injection: leading `=`, `+`, `-`, `@` and leading-space formula fields are prefixed with `'` for mount
  keys/labels and service paths/names; normal comma/quote escaping and numeric columns stay unchanged.
- Input limits: overlong/NUL config lines rejected; duplicate sections/keys last-wins; over-CONFIG_STR_MAX values
  rejected; overlong/NUL event/meta/state lines skipped without crashing while valid rows still load; overlong
  `/proc/mounts`, `/proc/diskstats`, `/proc/net/dev`, cgroup `io.stat` lines and invalid/long device/interface names
  rejected; cgroup `io.stat` truncation yields unavailable rates.
- File safety/locks: hard-linked or group/other-writable history, events, meta, state and report-state files are
  rejected without modifying existing data; bounded history/event flock skips the write (`STORAGE_ERR_LOCKED`) within
  the wait budget; SIGALRM EINTR returns immediately; daemon integration holds the host history lock and verifies
  sampling continues (storage_error event), host file is untouched, and SIGTERM exits within budget.
- Subprocess lifecycle: mount-probe, NVIDIA and curl helpers exit when their parent is SIGKILLed (parent-death signal);
  non-CLOEXEC parent sentinel fds do not reach curl/mount helpers, curl still receives fd 3 payload, and repeated sends
  leave the parent fd count unchanged.
- Feishu diagnostics: truncated URL token prefix, percent-encoded/mixed-encoded token, standalone secret fragment and
  body-echoed token fragments are redacted to `[redacted]`; fake curl logs/argv/env checks remain unchanged.
- Production gating: `production_hooks_ignored` asserts `./mtrtool` ignores `MTRTOOL_TEST_NOW_EPOCH` (report uses real
  clock, test binary uses injected clock), ignores `MTRTOOL_CURL_PATH` (fake marker absent) and ignores collector
  path/helper overrides in a production TUI PTY run (fixture service/mount/disk names absent).

### Third review-fix batch (v0.5.4)

- Failure classification: sync/manual and async/daemon report paths tested with fake curl timeout, empty body, partial
  JSON, explicit success, explicit rate-limit rejection (`code=11232`) and curl exit 7; uncertain outcomes record
  `unknown` and block retries, definite failures record retryable `failed` with 300 s backoff/cap.
- Prep/shutdown races: injected prep early exit before header with pre-existing delivered/unknown/intent/newer-failed
  records asserts no downgrade/state pollution; intent-barrier and delayed-prep shutdown tests assert reap-wait,
  intent rollback/restore, lock release and subsequent successful retry. **0.5.11:** the old missing/`MSG_CTRUNC`
  lock-fd hook cases were replaced by parent-owned-lock ownership, low-RLIMIT, prep-timeout and concurrent-manual-send
  serialization regressions (see the 0.5.11 batch below).
- Legacy migration/backfill: old `report.pending` `attempt`/`failed`/`delivered`/malformed/future-date cases; legacy
  state/receipt/event proof combinations 0/N including prior-date backfill.
- Per-date/corrupt/durability: unknown-record suppression under clock rollback and next-day sends; future unknown does
  not block today; multi-date and invalid-name corrupt entries report actual names; `MTRTOOL_TEST_ROOT_FSYNC_ERRNO`
  root fsync failure aborts without curl; canonical decimal parsing rejects leading-zero fields (`version=01` etc.)
  while accepting single `0`.
- Decoupling/shutdown budget: event-log locks held for two days while reports still complete/release `report.lock`;
  captured failure timestamp preserved across shutdown fallback; slow receipt beyond the 3 s shutdown budget yields
  bounded exit 1 with durable delivered record and restart backfill/no resend; manual slow failure backoff timestamp
  uses completion time (real clock).
- Test reliability fixes: startup-event failure asserts full localized diagnostic lines; slow-state due preparation
  uses prep-only marker/delay (`MTRTOOL_TEST_PREP_STATE_LOAD_*`); all millisecond-as-seconds wait loops bounded to
  2–5 seconds; PTY/UI version assertions follow the current version (0.5.4 at that batch; now `mtrtool 0.5.11`).

### Fourth review-fix batch (v0.5.5): remaining P2s, size and docs guard

- Export root identity (`export_root_identity_race`): pins the storage root before alias checking; root replacement at
  the before-alias barrier with an output path inside the original tree is rejected against the held root (original
  state file and new root state untouched); replacement at the parent barrier (after alias check) fails safely without
  reading the new root or replacing an existing target. Direct `storage_root_identity_matches()` true/false check.
- Event JSON validation (`event_json_validation`): accepts generated valid line, trailing-space/tab line and nested/
  escaped/UTF-8 line; rejects non-NUL garbage suffix, two JSON objects, invalid UTF-8, truncated object, lone surrogate,
  deep nesting, trailing control byte, embedded-NUL line and 40 KiB line; asserts `records_read == 3` and
  `lines_rejected == 9`; report generation counts only the one valid `sampling_gap` when garbage-suffix lines are present.
- Sampling gap (`sampling_gap_no_new_sample`): injected-clock helper asserts normal 5 s tick sequences for
  `interval_seconds=30`/`raw_interval_seconds=5` do not report gaps, a 20 s stall reports exactly one gap and advances
  once, and failed writes keep the baseline. Real daemon test SIGSTOPs for 13 s before the 30 s sample is due, then
  verifies exactly one `sampling_gap` event with `gap_seconds` in (12.5, 25) and no extra host record.
- Service meta memory (`service_meta_bounded_batch`): 4096 compact-view upsert (`storage_meta_upsert_services_view()`)
  verifies all rows, loose RSS delta (<8 MiB, passes under ASan), duplicate-hash last-wins and invalid-hash rejection;
  daemon with 300 services uses `MTRTOOL_TEST_DAEMON_META_STATS` to assert batches <=256 items/<=256 KiB, at least two
  batches, pending drained, and all service rows present.
- Docs/build guards: `make check-docs` (README budget + local links), `make clean && make` zero warnings, `readelf`
  ELF checks (PIE/GNU_RELRO/BIND_NOW/noexec stack/DT_RELR/stack_chk/fortified imports), release `./mtrtool` size
  <350,000 B, PTY/CLI smoke, and `git diff --check`; `docs/architecture*.md` unchanged. CI workflow is syntax-checked
  locally and also executed on GitHub Actions remote.
- CI runner report fd 0 regression (`report_child_fd0_record_read`): creates a storage path with an odd component
  count so a report prep child (stdio 0/1/2 closed) maps `report-state` to fd 0; asserts an existing `unknown` date
  record is read as unconfirmed (`pending_unconfirmed=1`, `state_corrupt=0`, no curl). Report children also attach
  `/dev/null` to fds 0/1/2 after closing inherited stdio so storage descriptors are never recycled as fd 0.

### Fifth performance batch (v0.5.6): caches, incremental history and async publishing

- Disk topology cache (`collectors_disk_topology_cache`): verifies steady name+major/minor cache reuse, baseline reset
  when major/minor changes, immediate partition rejection after same-name sysfs recreation, in-place `slaves` addition
  detected at the 5 s revalidation TTL, and hotplug remove/re-add baseline reset.
- cgroup scratch reuse (`collectors_services_scratch_reuse`): 180 services with per-service delta, shrink to 5 verifies
  stale slots/paths/top-K entries are removed and iterator matches, then regrow to 186 nested services including a path
  >2047 bytes and verify the full path API.
- UI history incremental cache (`ui_history_cache_refresh`): after every load, compares host buckets/stats/records
  against a fresh `history_aggregate_host()` run; covers identical-window pointer reuse, window slide with first-bucket
  trim and appended record, trailing partial bytes (tail repair) and completed append, date-file inode replacement, storage
  root directory replacement, clock rollback, already-stored future record discovered on end extension, single-disk
  history load/clearing, and cross-day date-list change (~303k checks).
- Export metadata index (`storage_meta_index_behavior`): malformed/duplicate TSV rows keep first-valid-row-wins,
  service/mount index lookups match old lookup semantics, wrong-kind/invalid-hash rejection, and empty-meta index returns
  found=0 without error.
- Async publishing (`collectors_gpu_publish_change`): first GPU result publishes; a changed value publishes again at
  the next GPU deadline; 0.5.8 updates the old identical-result suppression expectation: every completed observation
  advances the GPU timestamp/update mask so constant values keep fresh ring samples, while redraw remains throttled;
  real probe failure clears fields and inserts a NAN gap.
- Local benchmarks (temporary harness, fixtures/fake helper/injected clocks; not committed): 256 disks+1024 invalid lines
  5.892→1.198 ms/sample; 100/1,000/4,096 services 2.418/27.584/106.870→1.636/18.094/72.836 ms/sample with per-sample
  allocations 102/1002/4098→0; mount steady publish 0.041→0.010 ms/call; 7d 120,961-record UI host load 22.15→0.36 ms
  warm static (0.35 ms with one appended record/load); 2000-service export 196.97→23.81 ms and 500-mount export
  95.90→8.80 ms; idle 20 s slow-helper PTY CPU 60–70→40–50 ms. These are local sandbox numbers, not maintainer host
  measurements (host still runs 0.4.0).

### Module structure refactor batch (v0.5.7)

- `report.c`, `storage.c`, `collectors.c`, `daemon.c` and `ui.c` were split by responsibility into the new module files
  listed in [`implementation.md`](implementation.md) §1 (`report_generate/state/async`, `storage_codec/history/meta/events`,
  `collectors_cgroup/disk`, `daemon_history`, `ui_draw` plus private `*_internal.h` headers). No test cases were removed
  or relaxed; only the current-version assertions were bumped to `mtrtool 0.5.7`. Makefile `src/*.c` wildcard, `LIB_SRCS`,
  `TEST_OBJS` and `.d` rules include the new translation units automatically.
- Verification: `make clean && make` zero warnings and binary 346,528 B (<350,000 B unchanged from 0.5.6);
  `ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 make test` passes all 117 tests with 0 failures and no
  sanitizer reports; `make check-docs` passes; `git diff --check` and clean tree; `docs/architecture*.md` unchanged.

### v0.4b TUI, history views, logo and services PID

- Logo/UI model (`logo_and_ui_model`): ANSI Shadow 6×69 display width/masks, main/shadow/space cell counts, plain renderer and
  truncation failure, `help.about` is exactly `mtrtool 0.5.11` in zh/en (no tagline or v0.4b slogan), `splash.hint` key removed,
  `page_uses_history_notice` page mapping (1/2/4 true, 3/5 false);
  five page titles in both languages; config range mapping/cycling/seconds/buckets;
  nice step/ceil; axis fixed bounds 0–100% with 0/25/50/75/100 ticks, fixed memory 0–total with G/M labels, auto bandwidth with
  headroom, auto await including thresholds, empty-data axis; unit formatting (%/MB/Mbps/KB/s/ms/°C); local HH:MM and 7d MM-DD
  time labels and evenly spaced ticks; extreme finite axis/time-tick inputs (no UB or runaway tick counts); help text
  references `disk_usage_seconds`/`raw_interval_seconds` instead of 5 s literals; UTF-8/CJK-safe ellipsis truncation; donut classes (>90% red, >85% yellow, stale,
  unknown); Braille donut 0/50/100/NaN distinctness and density; scaled chart renderer explicit Y range, breach flags, threshold
  lines with no data, invalid Y range; Services sort key mapping/toggles; new i18n keys in zh/en.
- Collector PID/refresh (`collectors_service_pid_and_refresh`): cgroup.procs first/min PID selection, malformed/zero/negative
  ignored, missing/empty files -> 0 (`--`), snapshot and `for_each_service` PID propagation; manual mount refresh request updates
  the async probe result before the 5 s schedule.
- History/UI data (`ui_history_data`): seeded storage fixture verifies 1h/24h/7d bucket counts (361/1441/2017) and widths (10/60/
  300 s), record counts, avg/min/max per bucket, empty buckets as NaN gaps; OK/insufficient/stale/disabled/none/missing-dir
  states and localized notice keys; history+live merge with explicit NaN gap markers, non-decreasing timestamps, in-window
  min/max/avg; live-only gap insertion; per-disk history load (single selected disk), missing-disk no fabrication,
  readable Host + unreadable selected disk -> disk notice, clear on switch/aggregate and recovery on retry;
  `default_range` mapping.
- Services column sorting unit coverage (extended `metrics_sort_services`): all seven columns (`PID`, `Name`, `Tasks`,
  `%CPU`, `Memory`, `Input`, `Output`) ascending and descending, missing `PID == 0` / non-finite values last in both
  directions, deterministic name + cgroup-identity tie-break, invalid-column fallback, and a 2,000-row monotonicity
  sanity run.
- PTY integration (`ui_pty`): spawns `build/mtrtool_test` via `posix_openpt`/PTY at 80×24 and 120×30 with fixture env overrides and
  injected clock. Verifies splash logo/version/no tagline/no zh/en dismiss hint/any-key dismiss/zh auto-dismiss; help overlay shows
  `mtrtool 0.5.11` without v0.4b slogan/tagline and still shows history notice;
  header/footer; pages 1–5 titles and labels; page 1 fixed axes,
  summaries and no-history notice; page 2 network + no-GPU notice and history notice; page 3 Braille donut/legend 50% then `f` manual refresh
  updating to 94.7% with a red SGR highlight (raw-stream check), plus a failing mount probe showing `-- [stale]`; page 4
  disk IO labels/info panel (no redundant color legend line) and `d` aggregate/disk cycling; page 5 headers, empty
  state, all sort keys `t/c/m/i/o/n/P` with asc/desc arrows, PID rows, long name `…` truncation and full selected name/cgroup
  path detail, up/down selection; non-default `disk_usage_seconds=10` shows `Refresh: 10s` (and no `Refresh: 5s`),
  Disk IO selected-disk history read failure shows the disk notice and clears on aggregate/retry; range `←/→` 1h/24h/7d and 7d default_range + 7d date X labels; live `l` zh/en switching;
  help overlay logo/scroll/`l` language toggle/close; paused help boundary keys (top ↑/k, bottom ↓/j/PgDn) produce no PTY output
  while middle scroll/PgDn, `l`, and `?` close still work; history notice placement (none/insufficient/stale) appears on pages 1/2/4
  and is suppressed on pages 3/5 so mounts hint and `t 任务 c CPU ...` sort keys stay visible; pause freezes display clock and resume advances it; `r` message and
  history storage file unchanged; `f` while paused message; `q`/SIGINT/SIGTERM exit 0 and terminal/cursor restore sequences;
  `TERM=dumb`, missing terminfo and non-TTY localized errors. Layout checks confirm no line exceeds 80 columns and UTF-8 stays
  valid.

## 4. PTY and integration verification

- **Automated integration:** `make test` runs the built `build/mtrtool_test` (`MTRTOOL_TEST_BIN`) as a subprocess for CLI help/version, `test-feishu`,
  `daemon`/`watch`, `export`, and `report`, using fake curl, fixture cgroup/mount/disk trees, injected clocks, and
  barrier/fault hooks. Tests assert exit codes, localized stdout/stderr, event JSONL contents, record files/meta, lock
  behavior, no residual curl children, and no secret leakage. They do not write `/etc` or `/var/lib` and do not contact
  the network.
- **TUI PTY automated:** `test_ui_pty` now drives the curses TUI through a PTY at 80×24 and 120×30 (fixtures for cgroup/
  mounts/diskstats/history, `MTRTOOL_TEST_NOW_EPOCH`, temp storage dirs), asserting splash logo/version without tagline or dismiss
  hint (en/zh, any-key and auto-dismiss), 5 pages, ranges,
  services sorting/truncation/detail, donut + `f` refresh, GPU notice, axis/summary text, history notice placement and default_range,
  pause freeze, `r`, help scrolling/language and no-repaint boundaries, `q`/SIGINT/SIGTERM restore, and `TERM=dumb`/missing
  terminfo/non-TTY errors.
- **Real terminal checks still useful:** a real interactive terminal (not PTY emulator) for visual polish, installing and
  stopping the new 0.5.3+ hardened systemd unit, real 7d data volume and real GPU hardware; host daily report delivery
  (including 12-26/12-28 retries) and 12-27 real CPU CRIT/recovery alert delivery are verified per
  [`known-issues.md`](known-issues.md) §3.1.

## 5. Not verified / follow-up

- Real systemd service operation (`enable/start/stop`, journal) was verified on the maintainer host since 2026-12-23 per
  [`known-issues.md`](known-issues.md) §3.1; the new 0.5.3 sandbox/hardening unit (`KillMode=mixed`, `ProtectSystem=strict`,
  `ProtectHome`, `PrivateTmp`, `ProtectControlGroups`, `MemoryDenyWriteExecute`, etc.) is only offline
  `systemd-analyze verify`-checked here; the host still runs the 0.4.0 old unit (`KillMode=process`, `ProtectSystem=no`,
  `UMask=0022`) and needs maintainer reinstall/validation.
- Daily Feishu report delivery was verified on the maintainer host since 2026-12-23 (12-26 rate-limit retry; 12-28
  `code=19006 internal error` failure and 10:05 retry success archived `report-20261228-1005.txt`); real WARN/CRIT alert
  delivery was verified on 2026-12-27 (CPU CRIT 19:10:43 and RECOVERED 19:10:53); PTY/fixture tests still use
  `https://example.invalid/...` and fake curl.
- A real 7-day raw retention run is still pending (first boundary around 2026-12-30); real long 7d data volume on the
  deployment host has not been re-measured (host still on 0.4.0).
- Real GPU hardware charts (tests exercise the absent-GPU notice and unit-level GPU collectors; GPU history is not persisted
  by the v0.4a record format, so GPU charts are live-only).
- Real long-running 7d history volume in a physical terminal (history tests use seeded storage fixtures; PTY performance uses
  workspace temporary directories and injected clocks).
- Real host clock jump/date rollback and midnight rollover (exercised with pure helpers and injected timestamps, not by
  changing the host clock).
- The manual operator flow for real `report-state/YYYY-MM-DD` delivered/not-delivered repair is described and tested via
  conservative refusal/hints, but has not been executed against a real Feishu delivery; kernel-level slow filesystem/
  fsync fault injection was not performed (tests use injected hooks/barriers and path conflicts).
- Known review findings that remain unfixed at merge and their test-detail gaps (including long wait loops, missing
  complete-line assertions, and extreme report/storage boundary cases) are itemized in
  [`known-issues.md`](known-issues.md).
- 0.5.5 fixes and guards are verified locally (`make check-docs`, the 4 new P2 regression tests plus the report child
  fd 0 regression, DT_RELR/hardening ELF inspection, PTY/CLI smoke and sanitizer `make test`) and on GitHub Actions
  ubuntu-24.04 (CI run `52213302720` exposed the report child fd 0 bug; the fixed branch re-run passed
  `build-test`); glibc 2.36 runtime compatibility for DT_RELR was not verified on an older host.
- 0.5.6 performance changes are verified locally (new regression tests, sanitizer `make test`, `make check-docs`,
  local temporary-harness benchmarks listed in the v0.5.6 section); remote GitHub Actions `build-test` result is
  recorded in the PR. Real host 7d history latency, disk hotplug/recreate and long-run cache stability remain
  maintainer-host follow-ups.

### 0.5.7 re-review fix batch (v0.5.8)

- **Uncertain delivery (`report_round11_failure_classification`, `report_attempt_and_cli`):** fake-curl cases for
  HTTP 502/504, curl exit 80 (TLS shutdown), timeout, empty/partial response and explicit business rejection
  (`code=11232`) assert `status=unknown` vs retryable `failed`, error wording, same-day suppression, daemon async
  refusal without another curl call, CLI exit 1/unconfirmed stderr, and shutdown-cancel classification; the old HTTP
  500 expectation was updated from `failed`/fail-count to `unknown`/no fail count.
- **Prep handoff lock race (`report_prep_handoff_lock_race`):** `MTRTOOL_TEST_PREP_EXIT_BEFORE_HEADER` terminates the
  prep worker before lock-fd handoff while a concurrent manual `report --send` holds `report.lock` and commits
  intent/delivered; asserts the parent records only a diagnostic (no un-locked date-record write/finalizer), keeps
  evidence delivered, releases its state, and a restart same day does not resend. New lifecycle/leak checks assert
  `ctx.finalize == NULL`/`in_flight == 0` on failure exits (LSan clean).
- **Shutdown durability/budget (`report_shutdown_durability_058`, `report_round11_timestamps_and_shutdown_budget`):**
  directory-`fsync` failure after `renameat` and stuck `fsync` delay beyond the budget return `STORAGE_ERR_IO` within
  the bounded wait even when the renamed record is visible; finalizer launch failure with a slow-`fsync` hook does not
  run slow parent persistence, keeps the `intent` record, exits 1 within budget; normal slow receipt within budget
  still succeeds and recovery backfills state.
- **GPU live series (`collectors_gpu_publish_change`):** updated timestamp/update assertions plus constant fake GPU
  over >20 s window retaining finite `ui_series_build_live` samples and a failing probe producing a NAN ring gap.
- **Closed stdio curl channels (`feishu_closed_stdio_channels`):** forked children close fd 0/1/2 before
  `feishu_send_test`; fake curl logs config (`-K -`) and `/dev/fd/3` payload and the send succeeds each time.
- **Bounded reads/index fallback (`storage_bounded_meta_index_058`):** 2 MiB overlong lines in config/events/state/
  metadata TSV are rejected or skipped while later valid entries load; single vs multi-series mount/service export
  CSV is byte-identical with index row/byte limits and fallback; index load limit errors/empty output and lookups
  verified.
- **Verification:** `make clean && make` zero warnings and binary 346,528 B; sanitizer `make test` passes all 121 tests
  (~37.2 万 / 372k checks) with 0 failures and no sanitizer/LSan reports; `make check-docs` and `git diff --check` pass;
  `make -n -W src/common.h build/mtrtool_test` recompiles `build/test_obj/main.o`. GitHub Actions `build-test`
  result is recorded in the PR.

### 0.5.8 re-review fix batch (v0.5.9)

- **Active-root lock handoff (`report_active_root_handoff_059`):** after prep intent handoff, replaces the storage
  root (via `MTRTOOL_TEST_PREP_INTENT_BARRIER`) with either rename+new-directory or rename+symlink; asserts the
  delivered date record/receipt are written in the original renamed root (pinned root dirfd), the new tree has no
  report-state/receipt pollution, `report.lock` and active-root registration are released (`storage_active_root_dup_fd`
  fails, old lock file re-lockable), and a daemon-style long-lived `<dir>/lock` registration survives the report
  adopt/release cycle (refcount/pinned fd).
- **Bounded normal finalizer terminal (`report_bounded_finalize_failure_059`):** (1) permanent date-record directory
  `fsync` failure injected after intent barrier (normal polling) ends in a bounded `durable_failure` result/released
  lock with evidence kept, fd count not leaking, and a later manual next-day send succeeds; (2) read-only
  `report-state` directory after prep intent preserves `status=intent` untouched, releases lock within budget and
  clears finalizer state; (3) persistent finalizer launch failure (`MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT=100`,
  normal polling) ends in bounded durable failure, keeps intent, releases lock and lets the next-day async report
  send; (4) finalizer child repeatedly exiting (`MTRTOOL_TEST_FINALIZE_CHILD_EXIT`) is relaunch-bounded, ends in
  durable failure with intent kept, lock released and next-day async send working.
- **Stage-4 shutdown fast exit (`report_stage4_shutdown_fast_059`):** `MTRTOOL_TEST_RECEIPT_DELAY_MS=6000` after
  stage 4; cancel returns success in bounded time (<2 s) after only the short non-critical tail grace period, kills/
  reaps/frees the finalizer, keeps the delivered date record, releases `report.lock` and leaks no parent fds;
  existing `report_round11_timestamps_and_shutdown_budget` (slow 800 ms receipt and budget/exit-1 cases) still pass.
- **Failure classification contract (`feishu_classification_contract_059`):** fake curl covers HTTP 400 (retryable
  `failed`), HTTP 408/302 (`unknown`), curl exit 6/60 (`failed`), exit 56 (`unknown`) and business code 19006
  (`failed`), alongside the existing exit 7/11232/502/504/exit 80/timeout/empty/partial cases.
- **Verification:** `make clean && make` zero warnings and release binary 330,144 B (release-only `-flto=auto`);
  sanitizer `make test` passes all 125 tests (377,763 checks) with 0 failures and no sanitizer/LSan reports;
  `make check-docs`, `git diff --check`, `docs/architecture*.md` unchanged, no real secrets; GitHub Actions
  `build-test` result is recorded in PR #16.

### 0.5.9 re-review fix batch (v0.5.10)

- **Partial `SCM_RIGHTS` receive (`report_lockfd_partial_receive_0510`):** *(historical 0.5.10 test; in 0.5.11
  replaced by `report_lock_ownership_low_fd_0511` after the SCM_RIGHTS handoff was removed)* forks a helper that sends the real
  `report.lock` + pinned root `SCM_RIGHTS` message from a sender child and receives it in a process where
  `RLIMIT_NOFILE=5` leaves exactly one free fd slot, so the kernel installs the first (lock) fd and sets
  `MSG_CTRUNC`; asserts the receiver refuses (`lock_fd_failed=1`, no lock/root held), the installed fd slot is
  closed (no `report.lock` leak), no active-root registration remains, the storage lock is re-acquirable and the
  parent fd count is unchanged. A second mode sends three fds (one extra) and asserts all installed fds are closed.
  `MTRTOOL_TEST_LOCK_FD_TRUNCATE`/`SKIP` hooks continue to cover full-receive refusal.
- **Diagnostic event offload (`report_event_offload_0510`):** (1) normal-poll durable failure with
  `MTRTOOL_TEST_EVENT_FSYNC_DELAY_MS=5000` completes within the existing launch budget (not +5 s), detaches the
  event helper and cancel reaps it within bounded grace (<1.5 s) with intent preserved and no parent fd leak;
  (2) CLI `report --send` with a 5 s event fsync delay exits 1 within 3 s, emits the localized degradation warning
  and records `status=failed`; (3) daemon with `MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT=100` and a runtime
  `MTRTOOL_TEST_EVENT_FSYNC_DELAY_FILE` changed to 30 s continues writing history samples after the delayed
  `storage_error` event helper starts, exits 0 on SIGTERM within 1.5 s, logs the degradation warning and releases
  `report.lock`.
- **Date-record read errors (`report_record_read_io_0510`):** `MTRTOOL_TEST_RECORD_READ_FAIL_COUNT=1/3` after prep
  intent on an explicit HTTP 400 rejection retries and transitions `intent` → `failed` with state/backoff and lock
  release; `=-1` ends in bounded normal-poll `durable_failure` within ~2 s record budget while preserving
  `status=intent` (not delivered/failed), releasing lock and no fd leak; shutdown cancel with permanent read error
  returns `STORAGE_ERR_IO` and keeps intent, while transient read error recovers and writes `unknown`.
- **HTTP 4xx status/body priority (`feishu_http4xx_priority_0510`):** custom scripts assert HTTP 400 with NUL body
  and HTTP 400 with 5000-byte oversized body both record retryable `failed` (even though the body is unparseable /
  exceeds the capture cap); HTTP 400 with truncated status suffix records `unknown`; HTTP 500 with NUL body records
  `unknown`; HTTP 200 with oversized or NUL body records `unknown` (never false success/failed).
- **Lazy `check-docs` probe:** verified `make check-docs` with the default invocation and with a compiler wrapper
  that aborts (`CC=<aborting script>`) still passes without invoking the probe, and `make test` still detects
  sanitizers by default (see validation in known-issues §14).
- **Verification:** `make clean && make` zero warnings and release binary budget; sanitizer `make test` result,
  `make check-docs`, `git diff --check`, `docs/architecture*.md` unchanged and GitHub Actions `build-test` result
  are recorded in `docs/known-issues.md` §14 and PR #16.


### 0.5.10 final-review fixes + state-machine redesign (v0.5.11)

- **Parent-owned lock + pinned root (`report_prep_handoff_lock_race` rewritten,
  `report_pinned_root_and_http400_0511`):** `report_prep_handoff_lock_race` now pauses prep while the parent owns
  `report.lock`, verifies a direct lock probe gets `STORAGE_ERR_LOCKED`, spawns a concurrent manual `report --send`
  that must wait (no curl/marker yet) and then correctly exits 1 with the localized already-sent error after the
  async attempt commits `status=delivered`; curl is called exactly once. `report_pinned_root_and_http400_0511`
  replaces the storage root after the prep generate barrier (success path: archive/intent/delivered all in the
  original renamed root, replacement tree untouched) and after the prep intent barrier for HTTP 400 failure
  (dir and symlink replacements: `status=failed` record and pending-date compat `state` both written via
  `storage_state_save_at()` in the original root, `state_save_failed=0`, replacement tree untouched, lock/active
  root released).
- **Low fd / no lock leak (`report_lock_ownership_low_fd_0511`):** forks a helper with fds >=3 closed: enough fds
  (RLIMIT 32) completes one report and releases lock/active root; RLIMIT_NOFILE=5 leaves too few descriptors for
  parent-owned lock + pinned root + pipe, so `report_async_begin` fails cleanly with no curl, no date record, no
  active-root leak, and `report.lock` is re-acquirable; fd count unchanged.
- **Prep timeout bounded (`report_round11_fsync_canonical_and_finalize`):** with `MTRTOOL_TEST_PREP_BUDGET_MS=250`
  and a 3 s prep delay, the attempt terminates in <2.5 s with `report preparation timed out`, no curl, no record
  (matching-token intent restored by the bounded `PREP_CANCELLED` finalizer child), lock released, and a later
  attempt sends once.
- **Diagnostic event queue (`report_event_queue_0511`):** 8 slots filled with slow-fsync helpers on distinct event
  dates; a 9th submit is rejected before fork and increments `event_dropped` with the localized warning; nonblocking
  reap before deadline keeps PIDs; overdue helpers are SIGKILLed/warned and PIDs retained until `waitpid` reaps them
  (`REPORT_EVENT_QUEUE_MAX` -> 0); a helper exiting non-zero via `MTRTOOL_TEST_EVENT_APPEND_FAIL` is counted and
  reaped; shutdown-style reap with 100 ms grace kills/reaps remaining helpers within the shared budget; parent fd
  count does not increase.
- **Record read semantics (`report_fstat_io_0511`):** transient `fstat` EIO during prep date-record scan recovers
  within the decide retry loop and sends; transient fstat EIO during finalize failure transition recovers to
  `status=failed` + state; permanent fstat EIO in finalize enters bounded `durable_failure` preserving `intent`
  (no stage-4/delivered, lock released, no fd/LSan leaks); permanent fstat EIO in prep scan enters conservative
  durable-failure without sending or migrating existing evidence. Existing `report_record_read_io_0510` read-error
  coverage continues to pass.
- **HTTP status/body decoupling (`feishu_http_priority_0511`, `feishu_classification_contract_059`,
  `feishu_send_fake_curl`):** fake curl scripts now write body to `/dev/fd/4` and status to stdout per the new curl
  args (asserted `[-o] [/dev/fd/4]`, `[-w] [%{http_code}]`). >64 KiB ASCII/NUL body backlog with pseudo `\n400`
  tails: HTTP 400 still definite `failed`, HTTP 500/truncated status/200 NUL/200 oversized remain `unknown` within
  bounded time; classification table adds curl exit 7 (`failed`), exit 80 (`unknown`) and empty 200 body
  (`unknown`); all existing 0.5.9/0.5.10 classification cases pass with updated fake scripts.
- **Verification:** final candidate values recorded in `docs/known-issues.md` §15 / PR #16: clean release build zero
  warnings, binary size and `make check-docs`, sanitizer `make test` total/tests/checks/0 failures/no LSan, clean
  `git diff --check`, `docs/architecture*.md` unchanged, GitHub Actions `build-test` run id/URL.
