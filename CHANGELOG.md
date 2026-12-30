# Changelog

Release history for `mtrtool` (only merged milestones are listed; future work is tracked in the roadmap).
Entries summarize merged facts; review limitations accepted at merge are recorded in
[docs/known-issues.md](docs/known-issues.md).

## v0.5.11 — 2026-12-30

Tenth batch: maintainer option ② design for the report async state machine (parent-owned `report.lock` + pinned
storage root for the whole attempt, removal of the SCM_RIGHTS lock/root fd handoff, bounded attempt/prep/finalize
terminals, bounded async diagnostic-event queue, bounded record read-error semantics) plus the 0.5.10 final-report
findings (decoupled HTTP status/body on separate curl fds, pinned-root failure-branch compat state, exact failure
classification docs/tests); no GPT/codex review in this batch. 中文简述：按方案 ② 将日报异步状态机改为父进程全程持有
`report.lock` 与 pinned root（删除 SCM_RIGHTS 交接与相关 hook）、补齐 prep/finalize/关停/诊断事件队列有界终态、
把 `fstat`/read 等系统调用错误按可重试 `REPORT_REC_IO` 分类、用 curl 独立 fd 解耦 HTTP 状态与响应体、失败分支
兼容 `state` 走 `storage_state_save_at()` 并统一分类文档/测试；版本 0.5.11，`docs/architecture*.md` 未改。

- **Parent-owned lock + pinned root (A):** `report_async_begin()` acquires `report.lock` itself before forking prep
  (bounded non-blocking try for the daemon; manual `report --send` waits up to 5 s) and holds the lock fd plus its
  validated pinned root dirfd until the date record reaches a definite terminal state, releasing on every failure/
  timeout/cancel/shutdown path; parent death closes the lock fd and the kernel releases the lock. All SCM_RIGHTS
  lock/root fd handoff code, receiver/adopt path, prep control pipe/lock-holder and the old
  `MTRTOOL_TEST_LOCK_FD_TRUNCATE`/`PREP_SKIP_LOCK_FD`/`PREP_LOCK_FD_DELAY_MS` hooks were removed. Prep/finalize
  children inherit only a dup of the pinned root dirfd (fd 4), close every other inherited fd, and use `*_at()`
  record/state/archive/receipt/event-scan operations (`storage_state_load_at`, `storage_state_save_at`,
  `storage_read_event_lines_at`, `report_archive_write_at`, `report_reconcile_locked_at`,
  `report_record_decide_at`, `report_legacy_backfill_proofs_at`); the failure finalize branch now saves compat
  `state` via `storage_state_save_at()`. Prep writes its bounded result pipe and exits (no control wait); manual
  `report --send` also uses the pinned root dirfd.
- **Bounded terminals (B):** prep has a 5 s runtime budget (test override `MTRTOOL_TEST_PREP_BUDGET_MS`): timeout
  SIGKILLs/reaps the worker and launches the bounded finalizer with `REPORT_FINALIZE_PREP_CANCELLED`, which restores
  the matching-token intent in the child (no parent sync record I/O); finalizer record retries (~2 s), launch (~3 s),
  relaunch (max 8/~3 s), full finalize (~5 s) and shutdown (~3 s, stage-4 ~1 s tail grace) remain bounded and
  persistent failures enter `durable_failure` preserving intent/evidence without false delivered/success.
- **Bounded async diagnostic event queue (`report_async.c`, `report.h`, `report_internal.h`, `storage_events.c`):**
  8-slot queue checked before fork; a full queue drops the new diagnostic event, increments `ctx->event_dropped` and
  emits the localized degradation warning (never silent). Helpers share the 250 ms runtime deadline (CLI reap grace
  200 ms, shutdown grace 100 ms); overdue/cancelled helpers are SIGKILLed, warned once and their PIDs retained until
  `waitpid` actually reaps them; non-zero exits are counted/reported. New hooks `MTRTOOL_TEST_EVENT_APPEND_FAIL`,
  `report_test_event_submit/reap` and test `report_event_queue_0511` cover full-load rejection, slow fsync kill/reap/
  PID retention, failure exit, cancel grace and fd/LSan cleanliness.
- **Record read error semantics (`report_state.c`, `report_async.c`, `report.c`):** `fstat`/`read`/`close` system-call
  failures are retryable `REPORT_REC_IO`; only type/nlink/owner/mode/size/format/decode failures are
  `REPORT_REC_CORRUPT` (non-directory/no-follow `report-state` entry is deterministic CORRUPT). `report_record_scan_at`
  separates `io_error`/`corrupt`; prep/CLI decide retry IO for ~2 s then conservatively fail without sending or
  migrating intent; finalize retries IO within ~2 s and never confirms stage-4 on exhaustion/corrupt. New
  `MTRTOOL_TEST_RECORD_FSTAT_FAIL_COUNT/ERRNO` and `report_fstat_io_0511` cover transient/permanent fstat EIO on prep
  and finalize paths; existing read-error tests still pass.
- **HTTP status/body decoupling (`feishu.c`, `feishu.h`):** curl now writes the response body to a dedicated
  inherited fd/pipe (`-o /dev/fd/4`) and the HTTP status alone to stdout (`-w %{http_code}`); body/status/stderr are
  drained across polls to EOF (4095-byte body capture cap, excess discarded safely, 2 s bounded post-exit drain)
  before classification, and status stdout must be a complete 3-digit 1xx–5xx code. With curl exit 0: missing/
  incomplete/malformed status → `unknown`; complete valid HTTP 4xx except 408 → definite `failed` regardless of body
  NUL/oversized/backlog/pseudo-`\n400`/format; 1xx/3xx/408/5xx → `unknown`; 2xx requires no NUL/overflow/truncation
  and a complete valid bounded JSON body with numeric zero `code`/`StatusCode` (success) or numeric non-zero
  rejection (`failed`); empty 200 body → `unknown`; pre-connection exits 6/7/60 etc remain `failed`, exit 56/80/
  timeout remain `unknown`. Fake-curl scripts were updated to the fd-4 body/stdout-status protocol; new
  `feishu_http_priority_0511` (>64 KiB ASCII/NUL backlog, pseudo tails, truncated status, 400/500/200 combinations) and
  added classification cases cover the contract; curl argv/env/fd hygiene preserved.
- **Regression/lock-ownership tests:** `report_prep_handoff_lock_race` rewritten so a concurrent manual
  `report --send` waits behind the parent-owned async lock and then refuses duplicate send (curl once);
  `report_pinned_root_and_http400_0511` covers root rename/symlink replacement after prep generation (success) and
  after prep intent (HTTP 400 failed record + pinned compat state); `report_lock_ownership_low_fd_0511` covers
  RLIMIT_NOFILE=5 clean failure/no lock leak and normal success; the old missing-lockfd hook block was replaced by a
  bounded prep-timeout test (`PREP_BUDGET_MS=250` + 3 s delay) asserting no curl/record, restored intent, released
  lock and successful retry.
- **Docs/version/validation:** version 0.5.11 (`common.h`/`i18n.c`/README/help/tests); updated README/README.zh-CN,
  `CHANGELOG.md`, `docs/implementation.md`, `docs/testing.md`, `docs/known-issues.md` (new §15 incl. superseded
  0.5.8–0.5.10 internal descriptions and honest residual risks); `docs/architecture*.md` unchanged. `make clean &&
  make` zero warnings, release binary **334,240 B** (≤350,000 B); sanitizer `make test`: 133 tests,
  387,238 checks, 0 failures, no sanitizer/LSan reports; `make check-docs` and `git diff --check` pass;
  GitHub Actions `build-test` SUCCESS (run id/URL recorded in PR #16).

## v0.5.10 — 2026-12-30

Ninth batch: fixes for the 0.5.9 read-only re-review findings (P1 partial `SCM_RIGHTS` receive fd leak, P2
diagnostic-event disk I/O off the daemon main loop, P2 date-record read errors not acknowledged as persisted, P3
HTTP 4xx vs response-body priority) plus a lazy Makefile sanitizer probe so `make check-docs` never invokes the
compiler; no GPT/codex review in this batch. 中文简述：修复 0.5.9 终审确认的 `SCM_RIGHTS` 部分接收泄漏
`report.lock`、终态诊断同步事件 I/O 卡主循环、日期记录 `REPORT_REC_IO` 被当作持久化完成、HTTP 4xx 与响应体
校验优先级，并使 `make check-docs` 不依赖编译器探测；版本 0.5.10，二进制 334,240 B，`docs/architecture*.md` 未改。

- **P1 partial `SCM_RIGHTS` receive leak (`report_async.c`, `report.h`):** the lock-fd receiver now collects every
  installed `SCM_RIGHTS` descriptor before validating the message and closes all received fds (including the first
  lock fd installed before kernel `MSG_CTRUNC`, extra fds, and invalid/missing cmsg layouts) on every refusal path;
  active-root adoption happens only after the complete two-fd message validates, leaving no fd/registration leak
  and keeping `report.lock` re-acquirable. Added a real-kernel regression (`report_lockfd_partial_receive_0510`)
  using a helper process with `RLIMIT_NOFILE=5` (one free slot) plus a three-fd extra-descriptor case.
- **P2 diagnostic-event I/O off the main loop (`report_state.c`, `report_async.c`, `report_internal.h`,
  `storage_events.c`):** report diagnostic/report events are appended by short-lived helper children that reset
  signals, redirect stdio to `/dev/null` and close all inherited fds (including `report.lock`). Synchronous/CLI paths
  wait at most 250 ms and otherwise kill/reap with a localized degradation warning
  (`report.warn.event_dropped`) while preserving durable report state; the daemon durable-failure terminal spawns
  the helper detached and reaps it non-blockingly/boundedly on shutdown. Added event-fsync delay test hooks and
  `report_event_offload_0510` (5 s in-process/CLI delay and 30 s daemon delay: main loop/sampling/SIGTERM stay
  bounded, intent preserved, no fd leaks).
- **P2 date-record read errors (`report_state.c`, `report_async.c`):** record transitions distinguish `OK`,
  deterministic `CORRUPT` (preserved, `STORAGE_ERR_CORRUPT` conservative terminal), retryable `IO`
  (`STORAGE_ERR_IO`) and stronger existing records (delivered/unknown/protected intent/newer attempt). Finalizer
  retries IO within the ~2 s record budget, sends stage-4 only after the transition persists, and otherwise sends
  `durable_failure`; shutdown returns `STORAGE_ERR_IO` instead of success. Added
  `MTRTOOL_TEST_RECORD_READ_FAIL_COUNT` and `report_record_read_io_0510` (transient recovery, permanent normal-poll
  terminal preserving intent, shutdown permanent/transient cases; existing corrupt/stronger semantics unchanged).
- **P3 HTTP 4xx status/body precedence (`feishu.c`, `feishu.h`):** stdout keeps a rolling 16-byte tail so the
  complete `\n%{http_code}` suffix is parsed even when the body exceeds the 4095-byte capture cap or contains NUL.
  With curl exit 0, missing/truncated status stays `unknown`, complete valid HTTP 4xx (except 408) is definite
  retryable `failed` regardless of NUL/oversized/unparseable body, 408/1xx/3xx/5xx stay `unknown`, and 2xx success
  still requires a complete valid JSON body with numeric zero `code`/`StatusCode`. Added
  `feishu_http4xx_priority_0510` cases and documentation updates; curl args/env/fd hygiene unchanged.
- **Lazy sanitizer probe (`Makefile`):** `SANITIZE` auto-detection now runs only for test targets, so
  `make check-docs`/release builds/`make clean` never invoke `$(CC)` for probing; `make test` still auto-detects
  sanitizers. Local default `make check-docs` passed and an aborting `CC` wrapper confirmed no compiler invocation
  (the reported core dump was not reproducible in the clean local environment; recorded in known-issues §14).
- **Docs/version/validation:** version 0.5.10 (`common.h`/`i18n.c`/README/help/tests); updated README/README.zh-CN,
  `CHANGELOG.md`, `docs/implementation.md`, `docs/testing.md`, `docs/known-issues.md` (new §14 with residual
  risks/unverified items and corrected earlier absolute wording); `docs/architecture*.md` unchanged. `make clean &&
  make` zero warnings, release binary **334,240 B** (≤350,000 B); sanitizer `make test`: all 129 tests, 382,045 checks pass with 0 failures and no sanitizer/LSan reports;
  `make check-docs` and `git diff --check` pass; GitHub Actions `build-test` result recorded in PR #16.

## v0.5.9 — 2026-12-29

Eighth batch: fixes for the 0.5.8 read-only re-review findings (P1 active-root lock handoff, P2 bounded normal
finalizer terminal state, P3 stage-4 shutdown wait, failure-classification contract/docs consistency); no
GPT/codex review in this batch. 中文简述：修复 0.5.8 只读复审确认的 active-root 身份随 lock fd 交接、正常 finalizer
持久化/启动/子进程死亡有界终态、stage-4 后关停及时退出，并统一失败分类契约与残余风险文档；版本 0.5.9，release-only
LTO 将二进制降到 330,144 B，`docs/architecture*.md` 未改。

- **P1 active-root identity follows lock fd handoff (`storage.c/.h`, `report_state.c`, `report_async.c`,
  `storage_events.c`):** prep child sends the locked `report.lock` fd and its pinned validated storage root dirfd
  together over `SCM_RIGHTS`; the parent adopts/refcounts that active-root identity (sharing a daemon `<dir>/lock`
  registration when present) and `report_release_lock()` releases exactly its reference. The prep child keeps its
  active-root registration after handoff until exit. The finalizer gets a dup of the pinned root dirfd (kept as fd 4)
  and uses `report_record_*_at()`, `storage_state_save_at()` and pinned receipt writes for date-record/receipt/state
  load/write/fsync/rename so replacing the storage path via rename/symlink cannot redirect writes to a new tree.
  Added root-replacement (dir and symlink) barrier test plus daemon long-registration regression test.
- **P2 bounded normal finalizer terminal state (`report_async.c`):** normal-path finalizer record persistence retries
  are bounded (~2 s, 50 ms spacing); parent normal polling bounds launch retries (~3 s), child-death relaunches
  (max 8 / ~3 s), and the whole finalize phase (~5 s). On exhaustion an explicit `durable_failure` terminal preserves
  on-disk intent/evidence, records a best-effort diagnostic event, releases `report.lock`, clears in-flight/phase,
  suppresses automatic retry of that date in the context, and returns conservative error flags; shutdown keeps its
  bounded ~3 s behaviour and exit 1 semantics. Added permanent fsync failure, read-only report-state, persistent
  launch failure and repeated child-exit normal-poll tests (with next-day/manual send checks and fd/leak checks).
- **P3 stage-4 shutdown exit (`report_async.c`):** `record_ready` (stage-4 durable confirmation) is now part of the
  cancel wait condition; after stage 4, shutdown grants only a short ~1 s bounded grace period to non-critical
  receipt/state/event tail output, then safely aborts/reaps/frees the finalizer. Added a 6 s slow-receipt stage-4
  shutdown test; existing 0.5.8 shutdown tests still pass.
- **P3 unified failure classification contract (`feishu.c/.h`, `report*.c`, tests, docs):** pre-request definite
  failures (validation/launch, URL/proxy/DNS/connect/TLS setup; e.g. curl exit 4/6/7/35/43/48/60/126/127 and the
  existing SSL setup codes) and explicit rejections (HTTP 4xx except 408; complete JSON numeric non-zero
  `code`/`StatusCode` such as 11232/19006) are retryable `failed`; post-send/timeout/empty/truncated/malformed
  response, TLS shutdown (curl exit 80) and HTTP 1xx/3xx/5xx are `unknown`. Code comments, CHANGELOG, known-issues,
  implementation and tests use this exact wording; removed the misleading “only 4xx/business” absolute claim.
  Added fake-curl cases for HTTP 400 (failed), 408/302 (unknown), curl exit 6/60 (failed), exit 56 (unknown) and
  business code 19006 (failed).
- **Docs/build/validation:** version 0.5.9; updated README/README.zh-CN, `CHANGELOG.md`, `docs/implementation.md`,
  `docs/testing.md`, `docs/known-issues.md` (new §13 with honest residual risks/unverified items);
  `docs/architecture*.md` unchanged; release-only LTO (`-flto=auto`) keeps the stripped binary at **330,144 B**
  (≤350,000 B) while test objects keep their non-LTO sanitizer build. `make clean && make` zero warnings;
  sanitizer `make test` passes all 125 tests (377,763 checks, 0 failures, no sanitizer/LSan reports);
  `make check-docs` and `git diff --check` pass; GitHub Actions `build-test` result recorded in PR #16.

## v0.5.8 — 2026-12-29

Seventh batch: fixes for the 0.5.7 read-only re-review findings (2 P1 + 3 P2 + 3 P3); no GPT/codex review in
this batch. 中文简述：修复 0.5.7 复审确认的 2 个 P1 + 3 个 P2 + 3 个 P3（不确定投递、prep 无锁写入、关停持久化/
预算/finalize 泄漏、恒定 GPU 曲线、关闭 stdio 的 curl 通道、有界流式行长与导出索引上限/回退、自定义 storage
dir 的 systemd drop-in 文档、Makefile 测试 main.d），版本 0.5.8，二进制保持 346,528 B，文档同步。

- **P1 uncertain delivery:** HTTP 5xx/3xx/1xx, curl exit 80 (TLS shutdown) and other post-send transport errors are
  `unknown`, never retryable `failed`; pre-request definite failures (validation/launch, URL/proxy/DNS/connect/TLS
  setup; e.g. curl exit 6/7/35/60), explicit HTTP 4xx (except 408) and business JSON non-zero rejections
  (11232/19006) are definite retryable `failed` (wording unified in 0.5.9). Manual, daemon poll and shutdown cancel
  share the classification; fake-curl regressions cover 502/504,
  exit 80, timeout/empty/partial responses, 11232 retry success, same-day suppression and CLI/daemon behavior; the
  old HTTP 500 expectation was updated to `unknown`.
- **P1 prep lock handoff:** `MTRTOOL_TEST_PREP_EXIT_BEFORE_HEADER` now exits before lock-fd handoff (test build
  only); the parent re-acquires `report.lock` non-blockingly before any `PREP_FAILED` finalizer and otherwise only
  records a diagnostic without touching the date record. Added a concurrent manual `report --send` race test.
- **P2 shutdown durability/budget/leaks:** finalizer sends a stage-4 ack only after the date record's directory
  `fsync`; cancel accepts only that ack/proof/done (never a visible renamed record). Removed the synchronous parent
  fallback: finalizer launch failure retries ~100 ms, returns `STORAGE_ERR_IO` (daemon exit 1) and keeps the durable
  intent/evidence; total wait is bounded (~3 s); all failure exits free the finalizer allocation/fds (LSan clean).
- **P2 constant GPU curves:** every completed GPU observation advances timestamp/`METRICS_UPDATE_GPU`; TUI still skips
  redraws for identical visible values; real probe failures clear fields and insert NAN gaps. Updated/added tests.
- **P2 closed stdio curl channels:** source fds are moved to `F_DUPFD_CLOEXEC` fds >=8 before installing targets
  0–3, clearing `FD_CLOEXEC`, so `curl -K -` and `/dev/fd/3` work when stdin/stdout/stderr start closed; added tests
  closing fd 0/1/2 independently.
- **P3 bounded reads and export index:** new bounded streaming line readers drain overlong config/JSONL/state/TSV
  lines without retaining them; batch export metadata index is capped (4096 rows / 2 MiB, fallback to per-key
  lookup); single-series export uses on-demand metadata lookup. Added 2 MiB line and index-limit/CSV-byte equality
  tests.
- **P3 docs/build:** systemd unit comments, README and docs document the custom storage dir `ReadWritePaths` drop-in
  while keeping the default hardened unit; Makefile includes `build/test_obj/main.d`; version bumped to 0.5.8;
  `docs/implementation.md`, `docs/testing.md`, `docs/known-issues.md` updated; `docs/architecture*.md` unchanged.
  Binary **346,528 B** (≤350,000 B); sanitizer `make test` passes (0 failures, no sanitizer/LSan reports);
  `make check-docs` passes; CI `build-test` result recorded in the PR.

## v0.5.7 — 2026-12-29

Sixth batch: pure structural refactor splitting the five largest modules by responsibility with no behavior, CLI,
configuration, storage/event format, log/i18n string, TUI output, state-machine or performance changes.
中文简述：纯结构重构，按职责拆分 report/storage/collectors/daemon/ui 五个大文件，仅搬迁代码与最小内部头文件/符号可见性
调整，外部行为/格式/文案/TUI/状态机/性能不变；版本号 0.5.7，文档与已知问题同步，未做 GPT/codex 审查。

- Module splits (public headers `report.h`/`storage.h`/`collectors.h`/`daemon.h`/`ui.h` unchanged; shared internal
  declarations moved to new private `*_internal.h` headers; internal cross-file helpers keep module prefixes):
  - `report.c` 6,390 → `report.c` 623 (CLI/attempt/startup reconcile/public API), `report_generate.c` 1,027,
    `report_state.c` 2,076, `report_async.c` 2,695, plus `report_internal.h` 144.
  - `storage.c` 4,463 → `storage.c` 1,822 (root/locks/cleanup/atomic writes/public entry), `storage_codec.c` 340,
    `storage_history.c` 834, `storage_meta.c` 835, `storage_events.c` 693, plus `storage_internal.h` 80.
  - `collectors.c` 3,605 → `collectors.c` 1,264 (context/scheduling/publication/host+GPU), `collectors_cgroup.c` 888,
    `collectors_disk.c` 1,257, plus `collectors_internal.h` 296.
  - `daemon.c` 1,846 → `daemon.c` 790 (main loop/lock/scheduling/alerts/shutdown), `daemon_history.c` 998
    (event queue/history writing/cleanup/service-meta batches), plus `daemon_internal.h` 135.
  - `ui.c` 2,379 → `ui.c` 1,018 (main loop/input/header/status/help/splash), `ui_draw.c` 1,300 (draw primitives,
    chart grid/panels/pages), plus `ui_internal.h` 119.
- Not split: `feishu.c` (1,985), `history.c` (1,298), `ui_data.c` (1,086) and smaller modules remain as-is.
- Makefile `src/*.c` wildcard, `LIB_SRCS`, `TEST_OBJS` and `.d` dependency rules include the new files automatically;
  still links only `-lncursesw -lcrypto -lm`. Version bumped to 0.5.7 (common.h/README/help/CHANGELOG/tests);
  `docs/implementation.md`, `docs/testing.md` and `docs/known-issues.md` updated; `docs/architecture*.md` unchanged.
  Release binary **346,528 B** (≤350,000 B, unchanged from 0.5.6); sanitizer `make test` passes all 117 tests and
  `make check-docs` passes. Not GPT/codex reviewed.

## v0.5.6 — 2026-12-28

Fifth batch: safe performance optimizations with before/after benchmarks and 2026-12-28 real validation doc updates.
中文简述：实施磁盘拓扑缓存、cgroup 扫描缓冲复用、TUI 无变化不复制/不重绘、mount/GPU 结果按变化发布、7d 历史增量缓存与
导出元数据索引；按 2026-12-28 只读核对更新真实告警/12-28 日报失败重试等验证记录，版本 0.5.6。

- Performance (no report/CSV/storage format changes, no structural file split):
  - Disk topology cache in `collectors.c`: verdict keyed by name+major/minor, sysfs entry dev/ino/mtime/ctime rechecked each
    sample, full revalidation every 5 s, O(1) slot hint and baseline reset on same-name major/minor change. Local benchmark:
    256 disks + 1024 invalid lines 5.892 → 1.198 ms/sample (16 disks 0.295 → 0.147 ms, 128 disks 1.830 → 0.610 ms);
    added `collectors_disk_topology_cache` (recreate/hotplug/major-minor/TTL).
  - cgroup scan scratch reuse: per-depth path buffers, reusable `io.stat` line buffer with raw-read line parser, reused
    service index table. Local benchmark: 100/1,000/4,096 services 2.418→1.636, 27.584→18.094, 106.870→72.836 ms/sample
    with 0 per-sample repo allocations (was 102/1002/4098); added `collectors_services_scratch_reuse`.
  - TUI no-change fast path: `collectors_ctx_collect_at_changed()` skips the ~358 KiB snapshot copy on idle poll ticks;
    UI collects directly into `st->snap` (single copy, no local snapshot) and only redraws on updates or second-level
    clock/state changes. 20 s idle PTY with slow mount helper: CPU 60–70 → 40–50 ms, PTY bytes 2.6–2.9 → 2.2–2.9 KB.
  - Async publishing: `mount_probe_publish()` skips rebuilding the 16-mount output when nothing is pending (2000 steady
    calls 0.041→0.010 ms/call); GPU publishes `METRICS_UPDATE_GPU` only when GPU presence/values actually change (first
    result, timeout clearing and value changes still publish); added `collectors_gpu_publish_change`. Mount candidate
    dedup/probe reduction evaluated but not implemented (bind/subvolume/remount semantics risk).
  - 7d history incremental cache: storage host-file info/incremental APIs (`storage_host_file_info_at`,
    `storage_read_host_from_at`) plus UI cache keyed by root/history/file dev/ino/size/mtime and parsed offset; only
    appended records and boundary buckets refresh, with safe full fallback for root/inode replacement, tail repair,
    cross-day, clock rollback, future records and layout changes. Local benchmark (120,961 records, 5 s sliding window):
    static warm 1h/24h/7d 0.375→0.242, 3.592→0.546, 22.149→0.360 ms/load; with one appended record per load
    0.407→0.278, 3.647→0.442, 23.648→0.347 ms/load; added `ui_history_cache_refresh` (~303k assertions comparing every
    step against full `history_aggregate_host`) and single-disk/real-time merge coverage.
  - Export metadata index: single-load `storage_meta_index_t` reused across export series (first-valid-row-wins and
    pinned storage rootfd preserved); 2000 services/500 mounts export 196.969→23.814 ms (service) and 95.903→8.796 ms
    (mount), mount export allocation calls 4.5M→9,105; added `storage_meta_index_behavior`.
- Documentation from real 2026-12-28 read-only verification: `docs/known-issues.md` sections 2/3 now record the
  2026-12-27 19:10:43 CPU CRIT alert and 19:10:53 RECOVERED delivery (journalctl), the 12-28 10:00 `code=19006 internal
  error` report failure with 10:05 retry archived as `reports/report-20261228-1005.txt` (plus 12-26 `code=11232`
  rate-limit retry), and the still-deployed 0.4.0 binary/old unit (`KillMode=process`, `ProtectSystem=no`,
  `UMask=0022`). Unverified items remain listed (real GPU/history, real TTY/SSH, 7-day retention due around 12-30,
  7d long-run history, Ubuntu 26, other FS/containers, clock rollback, new sandboxed unit). README/README.zh-CN and
  docs/testing/implementation updated; version bumped to 0.5.6; binary 346,528 B (≤350,000 B).
  Not GPT/codex reviewed.

## v0.5.5 — 2026-12-28

Fourth review-fix batch: remaining four old P2s, binary size below 350 KB, documentation guard and minimal CI.
中文简述：修复剩余 4 个旧 P2（导出根身份竞态、事件 JSON 完整校验、无新样本采样 gap、服务 meta 批量内存），
DT_RELR 将二进制降至 334,240 B，显式 hardening flags，新增 `make check-docs` 与 GitHub Actions CI，版本 0.5.5。

- Fixed P2 #3 export storage-root identity race: `history_export_run()` pins the validated storage root dirfd
  (`storage_open_root()`) before opening/checking the output parent, uses that same rootfd for the alias check,
  series/meta lookups and history reads (`storage_*_at()` APIs), and rechecks `storage_root_identity_matches()`
  before temp creation and commit; a replaced root fails safely (alias-style refusal) without reading the new tree
  or overwriting original storage files. Added `export_root_identity_race` regressions for swaps before alias check
  and after alias check.
- Fixed P2 #4 event JSON validation: `storage_read_event_lines()` now validates each complete line as exactly one
  strict JSON object (nested values, escapes/surrogate pairs, strict UTF-8, trailing whitespace allowed, any other
  trailing byte rejected, bounded nesting depth) before invoking callbacks; malformed/NUL/overlong lines are skipped
  and counted in `storage_read_stats_t.lines_rejected`, so report alert/`sampling_gap` counts cannot be polluted by
  a valid object plus a non-NUL garbage suffix. Added `event_json_validation` coverage (valid/trailing whitespace/
  nested/escaped, garbage suffix, two objects, invalid UTF-8, truncated, lone surrogate, deep nesting, trailing
  control, embedded NUL, overlong, report sampling_gap count).
- Fixed P2 #6 daemon sampling gap: healthy history ticks with no new sample due now run the same gap check and
  baseline advance (`daemon_gap_tick_advance()`) as host-write ticks, so `interval_seconds=30`/`raw_interval_seconds=5`
  stalls ending before the next collection are reported once by `sampling_gap`. Added injected-clock helper tests and
  a SIGSTOP daemon integration regression.
- Fixed P2 #7 service meta batch memory: the daemon no longer stages an array of `storage_service_meta_t` (4 KiB path
  per identity); it accumulates compact hash + heap strings and flushes bounded batches (max 256 items / 256 KiB) via
  new `storage_meta_upsert_services_view()` (same dedupe/atomic rewrite semantics, reclaim buffer reuse, failure
  retry through the existing meta cache). Added `service_meta_bounded_batch` (4096-view upsert RSS bound, dedupe/
  invalid-hash checks, daemon batch stats hook for 300 services).
- Binary size and hardening: Makefile now enables `-Wl,-z,pack-relative-relocs` (DT_RELR; runtime glibc >= 2.36,
  Ubuntu 24.04 glibc 2.39; `NO_DT_RELR=1` opt-out for older targets), reducing the release binary from 354,648 B
  (0.5.4) to **334,240 B** (under the 350,000 B target; new code included). A/B: new code without DT_RELR 362,840 B;
  DT_RELR 334,240 B; DT_RELR+LTO 313,760 B (LTO measured but not enabled: DT_RELR alone meets budget and keeps build
  simple). Explicit hardening flags pinned in Makefile after inspecting the current Ubuntu 24.04 ELF:
  `-fstack-protector-strong`, `-D_FORTIFY_SOURCE=3`, `-fPIE`, `-pie -Wl,-z,relro,-z,now,-z,noexecstack` (PIE,
  GNU_RELRO, BIND_NOW, non-exec stack, stack_chk/fortified imports verified with `readelf`). 0.5.4's 354,648 B
  over-budget fact is recorded in known-issues.
- Docs guard and CI: added `scripts/check_docs.py` (`make check-docs`, also a dependency of `make test`) enforcing
  README line/byte/character-width budgets (README.md <=150 lines/12,000 B, README.zh-CN.md <=152 lines/12,100 B,
  max 160 chars/line) and local Markdown link targets for README/docs/CHANGELOG; added minimal GitHub Actions
  workflow `.github/workflows/ci.yml` (ubuntu-24.04: install libncurses-dev/libssl-dev, `make clean && make`,
  `make check-docs`, `make test SANITIZE=1`). First remote run `52213302720` exposed a runner-only report child fd 0
  bug (below); fixed and re-run green on GitHub Actions.

  Fixed CI-only report failures: report prep/finalize children closed inherited stdio fds 0/1/2; on the runner
  workspace path depth made `storage_open_root()` return fd 1 and the `report-state` directory become fd 0, which
  `report_record_read_at()` rejected as invalid (`!dirfd`), turning valid date records into `state_corrupt` and
  making failed/unknown finalize transitions retry forever (also leaking the finalizer object on timeout). The check
  is now `dirfd < 0`, report children attach `/dev/null` to 0/1/2 so those numbers are never recycled as storage
  descriptors, and `report_child_fd0_record_read` reproduces odd-depth storage paths on any host.
  Bumped version to 0.5.5; updated READMEs, implementation/testing/known-issues docs. Not GPT/codex reviewed.

## v0.5.4 — 2026-12-28

Third review-fix batch: daily report state-machine hardening, report-boundary fixes and test reliability.
中文简述：日报失败分类（unknown vs failed）、prep 失败保守合并、关停锁 fd/intent 竞态、旧 `report.pending` 迁移、
旧证明回填、按日期抑制/损坏条目、storage 根 fsync、规范十进制、事件锁解耦、锁 fd 截断保护与关停预算/时间戳修复。

- Classified Feishu send failures via `feishu_last_failure_definite()`: only definite non-delivery (validation/launch,
  connection/URL/TLS setup, explicit HTTP 4xx except 408 [corrected in 0.5.8; 5xx/3xx and curl exit 80 are unknown],
  or complete JSON with numeric non-zero `code`/`StatusCode`) records
  retryable `failed`; timeouts, cancels, interrupted/empty/truncated/malformed/unparseable responses record `unknown`
  and are never auto-retried across daemon normal/shutdown polling and manual `report --send`.
- Prep-child early exit/`PREP_FAILED` conservatively merges date records (never downgrades `delivered`/`unknown`/
  `intent` or a newer attempt); shutdown prep cancellation reaps until termination, drains late lock fds and rolls back
  this attempt's matching intent under `report.lock`; missing/`MSG_CTRUNC` lock-fd transfer fails safe without curl.
- Migrates legacy `<dir>/report.pending` (a5e9326 `attempt`/`failed`/`delivered`) into date-keyed records before
  decisions, backfills delivered records from legacy state/receipt/`report_sent` proof (all proven dates, fixing
  `REPORT_REC_NONE`), keeps `unknown`/`intent` suppression per report date with monotonic pacing, and reports actual
  corrupt entry names (multi-entry/invalid-name aware).
- Manual `report --send` failure backoff uses failure completion time; shutdown fallback preserves the captured failure
  timestamp; `storage_ensure_dirs()` re-fsyncs the storage root on persistence/retry paths (and parent dirs on creation);
  report-state fields require canonical decimal (leading zeros rejected).
- Decoupled diagnostic event appends from `report.lock` release (durable result published first, finalizer child
  detached/reaped off-path); live finalizers are only polled during the bounded 3 s shutdown budget (no concurrent
  second parent write; timeout exits 1 with the last durable record intact).
- Fixed test reliability gaps: full localized startup-event diagnostic assertion, preparation-specific slow-state
  marker/delay, all millisecond-vs-second wait deadlines bounded to seconds, plus new round-11 regression tests for
  failure classification, prep/shutdown races, legacy pending/backfill, per-date suppression, corrupt entries,
  root-fsync error injection, canonical parsing, event-lock decoupling, lock-fd truncation/missing, timestamps and
  shutdown budget. Bumped version to 0.5.4; updated READMEs, implementation/testing/known-issues docs.

## v0.5.3 — 2026-12-27

Second review-fix batch: output/input safety, filesystem/lock hardening, subprocess lifecycle, systemd sandboxing and
compile-time test-hook gating. 中文简述：外部名称清洗与 CSV 公式中和、输入上限、诊断脱敏扩展、历史/事件文件与有界锁、
子进程 parent-death/FD 卫生、systemd 加固、测试覆盖项编译期隔离。

- Added shared `util_sanitize_display()` (C0/C1 controls, ESC, CR/LF/tab, Unicode bidi controls, invalid UTF-8
  replaced visibly; printable UTF-8 preserved) and applied it to TUI drawing, collector display copies, report text,
  Feishu hostnames, event JSONL and CSV text fields while keeping raw storage/hash/path identities unchanged.
- CSV export neutralizes spreadsheet formulas (`= + - @` after optional leading whitespace) with a leading `'`,
  preserves RFC4180 comma/quote quoting and leaves numeric columns unchanged.
- Added explicit input limits: config lines 16 KiB + embedded NUL rejection (last-value-wins duplicates documented),
  meta/event lines 32 KiB, state lines 16 KiB, `/proc/mounts` 32 KiB, diskstats/net-dev/io.stat 16 KiB, device and
  interface name allowlist/no silent truncation, and a 64 KiB bounded `cgroup.procs` prefix with approximate minimum
  PID semantics.
- Extended Feishu diagnostic scrubbing to truncated URL token prefixes, percent-encoded/mixed tokens, path/secret
  fragments and body echoes (still `[redacted]`).
- Hardened storage file opens to require regular files with `st_nlink == 1`, owner == current euid and
  `mode & 0022 == 0` for history/events/meta/state/report-state; history/event `flock` waits are bounded at 200 ms
  with timeout/EINTR skip semantics (no modifying data, diagnostics recorded) so sampling and shutdown stay
  responsive.
- Armed mount-probe/NVIDIA/curl children with `PR_SET_PDEATHSIG` + parent-race check, `CLOEXEC` pipes and full fd
  cleanup (`close_range` or bounded fallback; curl keeps fd 3 payload and stdin config).
- Hardened `systemd/mtrtool.service`: `KillMode=mixed`, `NoNewPrivileges`, empty capability sets, `UMask=0077`,
  `StateDirectoryMode=0700`, `ProtectSystem=strict` + `ReadWritePaths=/var/lib/mtrtool`, `ProtectHome`, `PrivateTmp`,
  kernel/cgroup protections, address-family/real-time/personality/W^X/native-arch restrictions (no `PrivateDevices`).
- Test-only environment hooks and path overrides are compiled only with `-DMTRTOOL_TEST_HOOKS` into
  `build/mtrtool_test`; production `./mtrtool` ignores them (verified by a new `production_hooks_ignored` test).
  Added regression tests for display sanitization (unit/CSV/Feishu/events/PTY raw output), formula injection, input
  limits, hard-link/mode rejection, bounded locks + daemon sampling/shutdown, parent-death/FD hygiene, diagnostic
  fragment redaction, and `-fsanitize=float-cast-overflow`. Bumped version to 0.5.3; updated READMEs,
  implementation/testing/known-issues docs and `config.example.ini` where needed.

## v0.5.2 — 2026-12-27

Security hardening and review fixes for Feishu delivery, build dependencies, storage and TUI.
中文简述：飞书签名/投递加固、构建头文件依赖、历史文件短写回滚、Disk IO 单盘状态与 TUI 文案/边界修复、死代码清理。

- Fixed Feishu custom-bot signing to `Base64(HMAC-SHA256(key=timestamp + "\n" + secret, msg=""))` with an independent
  known vector (`1700000000`/`secret` -> `fiWS2+gh28DOydAv7hzONH/mDn9+b1Y4Y5ivXWXy8vA=`), and updated payload/fake-curl tests.
- Feishu now accepts only `https://` (localized reject for `http://`); curl runs with `-q` first, `--globoff`,
  `--proto =https`, `--proto-redir =https`, `--max-redirs 0`, `-K -` config on stdin (URL never in argv), payload on a
  dedicated fd, a minimal allow-listed environment, and delivery requires HTTP 2xx plus the existing business JSON
  success fields. Added fake-curl coverage for argv/env/config, HTTP 500/302/missing status, and all three send paths.
- Config permission warnings now use `fstat` of the opened file and only warn when the file's own fields carry
  credentials (env-only credentials + no-credential config no longer warn).
- Makefile compiles both object trees with `-MMD -MP` and includes `.d` files so header edits recompile affected objects.
- Storage rolls back a new history file's partial header write (short-write/ENOSPC injection) to 0 while locked so the
  same-day retry succeeds; pre-existing short non-empty files remain `STORAGE_ERR_CORRUPT`.
- Disk IO records selected-disk history read failures separately from Host state (localized notice, clears on
  switch/aggregate/retry); TUI mount refresh/help text follows `disk_usage_seconds`/`raw_interval_seconds`; UI tick
  calculations guard extreme finite inputs against float-to-int UB.
- Removed dead v0.1 collector wrappers, `report_async_retry_state`/redundant report fields, unused service/UI/storage
  fields and macros, and unused i18n entries; bumped version to 0.5.2 and updated READMEs, implementation/testing docs
  and tests.
Documentation update (2026-12-27, no new version; merged via PR #10): expanded [docs/known-issues.md](docs/known-issues.md)
into a consolidated known-issues and technical-debt list for 0.5.1 (v0.4a review items, runtime observations, verification
status, backlog and process debt), synced the README descriptions; merged into the 0.5.2/0.5.3 branch with fixed-item status
for the PR #11 hardening batches.

## v0.5.1 — 2026-12-27

TUI polish for v0.4b (no daemon/storage/report/export behavior changes).
中文简述：TUI 小修——移除启动页/帮助标语、帮助滚动边界不重绘、历史状态提示只显示在依赖历史的页面。

- Removed the splash/help tagline (and `logo_tagline()`), including the `help.about` slogan; the ANSI Shadow logo and version remain
  on the splash, and no tagline text is rendered in either language.
- Help overlay scrolling now clamps against the actual `max_scroll` recorded by `draw_help`; pressing ↑/k/j/↓/PgUp/PgDn at the top or
  bottom boundary leaves scroll unchanged and no longer marks dirty or calls `clearok`, eliminating repaint/flicker while middle
  scrolling, PgUp/PgDn, `l` language switching and `?` close keep working.
- History status notices are shown in status line 1 only on history-backed pages (1 System, 2 Network & GPU, 4 Disk IO) via
  `page_uses_history_notice()`; pages 3 Disks and 5 Services keep their own hints (mounts status, `sort.keys`) even when history is
  unavailable/none/insufficient/stale, while transient status messages keep priority and the help overlay still shows the history note.
- Removed the redundant "green ok / yellow warn / red crit" (`diskio.legend_values`) line from the page 4 Disk IO info panel; the panel
  keeps the current selection, disk list and `d` switch hint, and the layout is unchanged.
- Updated unit/PTY tests (no-repaint boundary checks via PTY raw output, tagline absence, page notice placement in none/insufficient/stale
  states, 80×24 and 120×30), README/README.zh-CN, implementation/testing docs, `help.about` and version references to 0.5.1.
- Follow-up copy cleanup: removed the splash dismiss hint (`按任意键继续 · 即将进入仪表盘` / `Press any key to continue · entering
  dashboard`) and the `（v0.4b 五页 TUI 改版）` / ` (v0.4b five-page TUI)` suffix from `help.about`, so the splash shows only the
  ANSI Shadow logo and version line and help/about shows only `mtrtool 0.5.1`; any key or ~2 s still dismisses the splash.

## v0.5.0 (v0.4b) — 2026-12-27

Five-page TUI redesign with history views, ANSI Shadow logo, axes, mount donuts and Services PID/sorting.
中文简述：v0.4b 五页 TUI 改版——ANSI Shadow 启动页/logo、经典黑白绿固定主题、坐标轴与阈值线、1h/24h/7d 历史 + 实时拼接、
挂载 donut + `f` 刷新、Services PID/全列升降序/长名截断与详情、双语帮助/按键更新。

- Added ANSI Shadow style static `mtrtool` logo (green main mass + gray shadow edges) with splash screen (any key or ~2 s)
  and bilingual tagline; help/about shows the logo and system info; header keeps the compact `◇ mtrtool 0.5.0` mark.
- Reworked the TUI into five pages (`1` System, `2` Network & GPU, `3` Disks, `4` Disk IO, `5` Services) with a fixed
  classic black/white/green theme (semantic warn yellow / crit red / gray axes and threshold lines / cyan info; monochrome
  fallback; no theme switching), framed layout, two status rows and page key hints, usable at 80×24 and 120×30.
- Added chart X time ticks (1h/24h HH:MM, 7d MM-DD), nice Y ticks with units, fixed resource bounds (CPU/mem%/swap%/disk
  busy/IO busy 0–100%, memory/swap used 0–total, GPU memory 0–total), auto nice-scale with headroom/threshold inclusion for
  bandwidth/IO/await/temp, dashed neutral threshold lines with `W/C` annotations, current/min/max/avg summaries, and
  breach-only yellow/red coloring via new `braille_chart_render_scaled`.
- Added 1h (10 s) / 24h (1 m) / 7d (5 m) history views loaded from v0.4a storage through the existing history aggregation
  API, merged with the live ring (explicit NaN gaps, no fabricated data), refreshed every 5 s on chart pages, initial range
  from `[ui] default_range`, with localized notices for disabled/unavailable/no-history/insufficient/stale history.
- Added per-mount Braille donuts (`braille_donut_render`) with legend, >90% red / >85% yellow highlighting, stale
  `-- [陈旧]`, scrolling, 5 s auto refresh and manual `f` refresh through `collectors_ctx_request_disk_usage_refresh`
  (paused `f` shows a resume-first status message).
- Added Services PID from cgroup v2 `cgroup.procs` leader (bounded min positive PID; `--` when unavailable; on-disk record
  format unchanged), sortable columns Tasks/%CPU/Memory/Input/Output/Name/PID with asc/desc toggle (`t/c/m/i/o/n/P`, `p` stays
  pause; headers show `▼/▲`), `…` truncation and selected full name/cgroup path detail; Disk IO page `d` cycles aggregate/disk.
- Added scrollable help overlay (`?`) with logo, pages, keys, windows/history sources, legend and system info; `l` live zh/en
  switching (also inside help); `p` pause freezes display/sampling; `r` resets live baselines/rings while keeping history and
  storage files untouched; `q`/SIGINT/SIGTERM restore terminal/cursor.
- Added pure UI/logo/axis/donut/history tests, all-column service sort tests, collector PID/refresh tests and automated
  PTY integration tests at 80×24 and 120×30 (including stale mount and >90% red SGR checks); updated README.md/
  README.zh-CN.md, implementation/testing docs, `--help` TUI key summary and version to 0.5.0.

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
