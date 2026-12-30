# mtrtool implementation notes

This document records implementation details that used to live in the READMEs, as merged in v0.4a
(`main` = `1a0beb4680c67398f755f38d03487c38f9381079`, PR #5), updated for v0.4b (version 0.5.0, five-page TUI redesign),
TUI polish and review fixes (0.5.3), daily report state-machine hardening (0.5.4), the remaining P2/size/docs/CI
batch (0.5.5), the performance optimization + real-validation documentation batch (0.5.6), the module structure
refactor batch (0.5.7), the 0.5.7 re-review fix batch (0.5.8), the 0.5.8 re-review fix batch (0.5.9), and
the 0.5.9 re-review fix batch (0.5.10), and the 0.5.11 simplified lock-ownership/bounded-terminal redesign + 0.5.10
final-review fixes batch (0.5.11).
Design documents remain
[`architecture.md`](architecture.md) (v0.2/v0.3) and [`architecture-v0.4.md`](architecture-v0.4.md) (v0.4a + v0.4b plan).
Known review limitations accepted at merge are listed in [`known-issues.md`](known-issues.md); test procedures and the
test-only environment are in [`testing.md`](testing.md).

## 1. Modules and CLI

Source modules (`src/`):

- `main.c` — CLI parsing and subcommand dispatch.
- `config.c/.h` — INI parser, defaults, validation, environment overrides.
- `i18n.c/.h` — zh/en string table (`i18n_set_lang`, `i18n_get`); unknown keys return the key.
- `util.c/.h` — UTF-8 display width/truncation (`wcwidth`, CJK = 2, safe on invalid bytes), byte/rate/ms formatting.
- `charts.c/.h` — 2×4-dot Braille canvas and line-chart renderer.
- `logo.c/.h` — static ANSI Shadow style `mtrtool` logo (main green mass + gray shadow edges), plain renderer.
- `ui_model.c/.h` — pure UI model: pages, ranges (1h/24h/7d), nice axes/ticks/units, time axis labels, donut classes,
  UTF-8/CJK-safe ellipsis truncation, Services sort key mapping.
- `ui_data.c/.h` — history loading through `history.c` (host + one selected disk), incremental host-window cache with
  full-reload fallback, and history+live series merging with explicit NaN gaps, state/notice classification.
- `metrics.h/.c` — snapshot structures, per-collector update masks, ring buffers/windows, history sizing.
- `collectors.c/.h`, `collectors_cgroup.c`, `collectors_disk.c`, `collectors_internal.h` — direct `/proc`, `/sys`,
  `statvfs`, cgroup v2 collectors, async GPU and mount helper children: `collectors.c` holds context lifecycle,
  scheduling/publication and CPU/memory/network/GPU/loadavg sampling; `collectors_cgroup.c` holds cgroup v2 service
  scan/metrics/top-K snapshot and service/disk iterators; `collectors_disk.c` holds diskstats/topology cache, disk
  usage and async mount probe helpers; `collectors_internal.h` keeps shared context/state types private.
- `alerts.c/.h` — pure alert state machine plus the `watch`/daemon alert loop.
- `feishu.c/.h` — payload construction, HMAC signing, webhook validation, `curl` execution and redaction.
- `storage.c/.h`, `storage_codec.c`, `storage_history.c`, `storage_meta.c`, `storage_events.c`,
  `storage_internal.h`, `history.c/.h` — fixed-size history storage: `storage.c` holds root identity/locks/cleanup,
  atomic writes and public entry points; `storage_codec.c` holds binary header/record codecs, hashing and date paths;
  `storage_history.c` holds history append/read/listing APIs; `storage_meta.c` holds mounts/services TSV upsert,
  lookup and export metadata index; `storage_events.c` holds event JSONL and state file persistence;
  `storage_internal.h` keeps shared storage helpers/types private; `history.c/.h` holds range aggregation and export.
- `daemon.c/.h`, `daemon_history.c`, `daemon_internal.h` — v0.4a daemon (`daemon`/`watch`): `daemon.c` holds the
  main loop, lock/scheduling, alert dispatch and shutdown; `daemon_history.c` holds the event queue, history
  writing/cleanup and service-meta batches; `daemon_internal.h` keeps shared history state types private.
- `report.c`, `report_generate.c`, `report_state.c`, `report_async.c`, `report_internal.h` — daily report:
  `report.c` holds CLI/attempt/startup reconciliation/scheduling and public API; `report_generate.c` holds report data
  aggregation and text rendering; `report_state.c` holds per-date records, legacy `report.pending`, receipts/backfill
  and state transitions; `report_async.c` holds the async prep/send/finalize lifecycle with parent-owned
  `report.lock`/pinned root and bounded result-pipe/event-helper protocols; `report_internal.h` keeps private
  report-state types/helpers.
- `ui.c/.h`, `ui_draw.c`, `ui_internal.h` — ncursesw five-page TUI (v0.4b): `ui.c` holds the main loop, input,
  header/status/footer, splash and help; `ui_draw.c` holds chart grid/page rendering and drawing primitives;
  `ui_internal.h` keeps shared TUI state/types private.

Build: `Makefile` compiles `src/*.c` into `build/obj` and `build/test_obj` with `-MMD -MP`; the
generated `.d` files are included (including `build/test_obj/main.d` for the test CLI) so changing a shared header
recompiles every affected object.
`make clean` removes `build/` and the `mtrtool` binary. The release build uses
`-Os -ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,-s` plus release-only `-flto=auto` (test objects keep
the plain sanitizer build) and explicitly pins hardening flags (Ubuntu 24.04 gcc 13.3 already
defaults to these; pinned so other toolchains cannot silently drop them): `-fstack-protector-strong`,
`-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3` (the toolchain's default fortify level; fortified imports verified),
`-fPIE`, `-pie -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack`. It also links with
`-Wl,-z,pack-relative-relocs` (DT_RELR), which saves ~28 KiB; the runtime loader must be glibc >= 2.36 (Ubuntu 24.04
ships 2.39) and the linker binutils >= 2.38; set `NO_DT_RELR=1` to build for older glibc targets. 0.5.4's release
binary was 354,648 B (over the 350,000 B target); 0.5.5 with the new code, hardening and DT_RELR is 334,240 B;
0.5.6 with the performance/docs batch is 346,528 B, 0.5.7 keeps 346,528 B after the pure module split and 0.5.8 also
keeps 346,528 B after the review fixes; 0.5.9 adds release-only LTO after the re-review durability fixes (binary
330,144 B, < 350,000 B); 0.5.10 adds the 0.5.9 re-review fixes and stays within budget at 334,240 B; 0.5.11 adds the parent-owned-lock/bounded-terminal redesign and 0.5.10 final-review fixes at 334,240 B.
`make check-docs` (`scripts/check_docs.py`, also a dependency of `make test`) checks the README
budgets (README.md <=150 lines/<=12,000 B, README.zh-CN.md <=152 lines/<=12,100 B, max 160 characters per line) and
local Markdown link targets in README/docs/CHANGELOG; a minimal GitHub Actions workflow lives in
`.github/workflows/ci.yml` (`make clean && make`, `make check-docs`, `make test SANITIZE=1` on ubuntu-24.04).
Since 0.5.10 the sanitizer capability probe is lazy: it is evaluated only when a test target (`test`,
`build/test_unit`, `build/mtrtool_test`) is requested, so `make check-docs`, release builds and `make clean` never
spawn the compiler for probing; `make test` still auto-detects sanitizers and falls back safely when unsupported.

CLI:

```text
mtrtool [--config <path>] [--lang zh|en] [--help|-h] [--version]
mtrtool tui (default)
mtrtool daemon [--config <path>] [--lang zh|en]        # watch is the compatibility alias
mtrtool export --range 1h|24h|7d [--from ...] [--to ...] --type host|disk|mount|service
               [--name <dev|mount_key|hash|cgroup_path>] --out <file.csv>
mtrtool report [--config <path>] [--lang zh|en] [--send]
mtrtool test-feishu [--config <path>] [--lang zh|en]
```

- `--version` prints `mtrtool 0.5.11`; help/version need no TTY and exit 0. `--help` lists the five-page TUI key summary.
- An explicit `--lang zh|en` overrides `cfg.language` at runtime for TUI, daemon/watch logs/events/payloads, report
  text, export errors, and `test-feishu` output.
- Exit codes: TUI non-TTY/`TERM=dumb` reports a localized error and exits non-zero; `test-feishu` exits 0 on confirmed
  success and 1 on failure; `daemon`/`watch` exit 1 on setup/storage/lock/collector-init failures, failure to write the
  startup event, or inability to persist durable report state during bounded shutdown retries (localized
  `report.err.cancel_state`), and 0 after a normal signal stop; `export` exits 0 success, 1 runtime error/no data, 2
  usage error; `report` exits 0 on success and 1 on error/no data.

## 2. Configuration and environment

- Default user path `~/.config/mtrtool/config.ini`, overridable with `--config <path>`; the systemd service uses
  `/etc/mtrtool/config.ini`. Precedence: command line > environment > config file > built-in defaults.
- A missing default config file falls back to built-in defaults (environment overrides still apply); an explicit
  `--config` path that is missing or invalid reports an error and exits non-zero.
- Parser: `[section]`, `key = value`, whole-line and safe trailing `#`/`;` comments, whitespace trimming, matching
  single/double quotes, line-numbered errors, warnings for unknown keys/sections and for a config file whose own fields
  contain a non-empty webhook/secret readable by group/others (checked via `fstat` of the opened file; permissions are
  never changed automatically; environment-only credentials are not blamed on the file).
- `MTRTOOL_FEISHU_WEBHOOK`, `MTRTOOL_FEISHU_SECRET`, and `MTRTOOL_STORAGE_DIR` (non-empty values) override config
  values with the same validation and apply even when the default config file is absent.

Defaults and validation:

| Section / key | Default | Validation / notes |
|---|---|---|
| `[general] language` | `zh` | `zh` or `en` |
| `[sampling] interval_seconds` | `1` | positive integer |
| `[sampling] history_seconds` | `900` | positive integer; points/series and max chart window |
| `[sampling] disk_usage_seconds` | `5` | positive integer |
| `[sampling] services_seconds` | `2` | positive integer |
| `[network] public_interfaces` | `eth0` | comma-separated interface names |
| `[network] internal_interfaces` | `tailscale0` | comma-separated interface names |
| `[storage] enabled` | `true` | boolean; `false` = collect+alert only, no dirs/locks/events/history/report |
| `[storage] dir` | `/var/lib/mtrtool` | non-empty absolute path; `MTRTOOL_STORAGE_DIR` overrides |
| `[storage] raw_interval_seconds` | `5` | integer 1–300 |
| `[storage] raw_retention_days` | `7` | integer 1–3650 |
| `[storage] event_retention_days` | `30` | integer 1–3650 |
| `[storage] report_retention_days` | `30` | integer 1–3650 |
| `[report] enabled` | `true` | boolean |
| `[report] daily_time` | `10:00` | strict local `HH:MM` 00:00–23:59 |
| `[ui] default_range` | `1h` | `1h`/`24h`/`7d`; selects the TUI's initial history window |
| `[alerts] enabled` | `false` | boolean |
| `[alerts.feishu] webhook` | empty | `https://` URL only; validated when used |
| `[alerts.feishu] secret` | empty | optional HMAC secret |
| `[alerts.feishu] timeout_seconds` | `5` | positive integer |

Rule defaults (`[rules.*]`; config order `cpu`, `memory`, `swap`, `disk`, `io_busy`, `await`; keys `enabled`,
`warn`, `crit`, `for_seconds`, `cooldown_seconds`; validation `warn >= 0`, `warn < crit`, `for_seconds > 0`,
`cooldown_seconds > 0`):

| Rule | enabled | warn | crit | for_seconds | cooldown_seconds |
|---|---|---|---|---|---|
| `cpu` | true | 85 | 95 | 60 | 900 |
| `memory` | true | 85 | 92 | 30 | 900 |
| `swap` | true | 80 | 90 | 60 | 900 |
| `disk` | true | 85 | 90 | 60 | 900 |
| `io_busy` | true | 85 | 95 | 60 | 900 |
| `await` | true | 100 | 500 | 60 | 900 |

New v0.4a validation details are localized for `--lang zh|en` with `path:line` context. Numeric parsing/formatting of
config and machine output (including `/proc/loadavg` and `/proc/uptime`) follows the C locale (`.` decimal separator),
so comma-decimal locales cannot break config loading, load averages, JSONL or CSV. Because `storage.enabled=true` and
`dir=/var/lib/mtrtool` are defaults, `daemon`/`watch` without a writable directory exits 1 with a localized error; tests
and one-off runs should set a temp `[storage] dir` or `enabled=false`.

### Environment variables and test hooks

Production overrides (non-empty values only):

- `MTRTOOL_FEISHU_WEBHOOK`, `MTRTOOL_FEISHU_SECRET` — override `[alerts.feishu] webhook`/`secret`.
- `MTRTOOL_STORAGE_DIR` — overrides `[storage] dir` with the same absolute-path validation.

Test/compatibility only — **compiled out of production binaries**. The Makefile builds the instrumented test
objects and `build/mtrtool_test` with `-DMTRTOOL_TEST_HOOKS`; `util_test_env()` returns `NULL` for every hook name in
the production `./mtrtool` (built without that macro), so setting any variable below is ignored by production. Never
rely on them in production:

- `MTRTOOL_CURL_PATH` — alternate curl executable (default `/usr/bin/curl`; tests point to a fake script). While set,
  the curl child also receives the test-only `FAKE_CURL_*` / `FAKE_OUT_FILE` / `FAKE_ERR_FILE` behavior switches; the
  production child environment is limited to `PATH`, proxy variables and CA bundle variables.
- Clock/scheduling injection: `MTRTOOL_TEST_NOW_EPOCH` (wall-clock base advancing with the monotonic clock for
  daemon/export/report), `MTRTOOL_TEST_REPORT_PREP_DELAY_MS` (slow async report preparation),
  `MTRTOOL_TEST_STATE_LOAD_DELAY_MS`, `MTRTOOL_TEST_STATE_LOAD_BARRIER`, `MTRTOOL_TEST_RECEIPT_DELAY_MS`,
  `MTRTOOL_TEST_RECEIPT_BARRIER`, `MTRTOOL_TEST_PREP_INTENT_BARRIER`,
  `MTRTOOL_TEST_PREP_STATE_LOAD_DELAY_MS`, `MTRTOOL_TEST_PREP_STATE_LOAD_BARRIER` (preparation-worker-only slow
  state load), `MTRTOOL_TEST_PREP_EXIT_BEFORE_HEADER` (prep worker exits before writing any header/intent/state
  while the parent still owns `report.lock`; a non-`1` value is also created as a marker file),
  `MTRTOOL_TEST_REPORT_PREP_DELAY_MS` (prep worker delay after state load),
  `MTRTOOL_TEST_PREP_GENERATE_BARRIER` (0.5.11: pauses prep after report generation before pinned-root
  archive/intent writes) and `MTRTOOL_TEST_PREP_BUDGET_MS` (0.5.11: override the bounded prep runtime budget for
  timeout tests).
- Fault/barrier hooks: `MTRTOOL_TEST_EVENT_FLOCK_FAIL`, `MTRTOOL_TEST_CLEANUP_META_BARRIER`,
  `MTRTOOL_TEST_APPEND_DIR_BARRIER`, `MTRTOOL_TEST_ATOMIC_TEMP_FORCE_NAME`, `MTRTOOL_TEST_DAEMON_CACHE_STATS`,
  `MTRTOOL_TEST_DAEMON_CACHE_LOOKUP`, `MTRTOOL_TEST_DAEMON_META_STATS` (bounded service-meta batch counters),
  `MTRTOOL_TEST_FINALIZE_BARRIER`, `MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT`,
  `MTRTOOL_TEST_EXPORT_PARENT_BARRIER`, `MTRTOOL_TEST_EXPORT_BEFORE_ALIAS_BARRIER`,
  `MTRTOOL_TEST_RECORD_DIR_FSYNC_ERRNO`, `MTRTOOL_TEST_RECORD_DIR_FSYNC_DELAY_MS`,
  `MTRTOOL_TEST_ROOT_FSYNC_ERRNO`, `MTRTOOL_TEST_HEADER_SHORT_WRITE`,
  `MTRTOOL_TEST_META_INDEX_MAX_ROWS`, `MTRTOOL_TEST_META_INDEX_MAX_BYTES`,
  `MTRTOOL_TEST_EVENT_FSYNC_DELAY_MS`, `MTRTOOL_TEST_EVENT_FSYNC_DELAY_FILE` (0.5.10 runtime event-fsync delay),
  `MTRTOOL_TEST_EVENT_APPEND_FAIL` (0.5.11: force helper event-append failure),
  `MTRTOOL_TEST_RECORD_READ_FAIL_COUNT` (`>0` transient / `<0` permanent date-record read error),
  `MTRTOOL_TEST_RECORD_READ_ERRNO` (0.5.10), and
  `MTRTOOL_TEST_RECORD_FSTAT_FAIL_COUNT` (`>0` transient / `<0` permanent `fstat` EIO injection) /
  `MTRTOOL_TEST_RECORD_FSTAT_ERRNO` (0.5.11). Old `SCM_RIGHTS`-handoff hooks (`MTRTOOL_TEST_LOCK_FD_TRUNCATE`,
  `MTRTOOL_TEST_PREP_SKIP_LOCK_FD`, `MTRTOOL_TEST_PREP_LOCK_FD_DELAY_MS`) were removed with the handoff.
- Collector path/helper overrides (unset/empty keeps host defaults): `MTRTOOL_DEV_ROOT`, `MTRTOOL_SYS_DRM_ROOT`,
  `MTRTOOL_NVIDIA_SMI_PATH`, `MTRTOOL_PROC_MOUNTS`, `MTRTOOL_CGROUP_ROOT`, `MTRTOOL_MOUNT_PROBE_HELPER`,
  `MTRTOOL_PROC_DISKSTATS`, `MTRTOOL_SYS_BLOCK_ROOT`, `MTRTOOL_PROC_LOADAVG`.

### v0.5.3 security and hardening batch

- **Display sanitization:** `util_sanitize_display()` (shared in `src/util.c`) replaces C0/C1 controls (ESC, newline,
  tab, CR, DEL), Unicode bidi controls (U+202A–U+202E, U+2066–U+2069, U+200E/U+200F/U+061C), line/paragraph
  separators and invalid UTF-8 with visible `?`/space/U+FFFD while preserving printable UTF-8 (including wide CJK).
  Applied to TUI text drawing (`draw_text_screen`/`draw_right_screen`), collector display copies (service names,
  mount label/device/fstype), report generation (host, mount label, service names), Feishu hostname text, event
  message/extra fields and CSV text fields. Raw identities (mount key, cgroup path, hashes) stay unsanitized for
  lookup/storage; TUI never receives raw ESC/bidi sequences.
- **CSV formula mitigation:** text CSV fields whose first non-whitespace byte is `=`, `+`, `-` or `@` are prefixed
  with `'` after display sanitization; RFC4180 comma/quote quoting is preserved and numeric columns are unchanged.
- **Input limits:** config lines > `CONFIG_LINE_MAX` (16 KiB) or containing embedded NUL are rejected with a
  `path:line` error; duplicate sections/keys keep documented last-value-wins semantics; string values remain bounded
  by `CONFIG_STR_MAX`. Meta TSV and event JSONL lines > `STORAGE_LINE_MAX` (32 KiB) and state lines >
  `STORAGE_STATE_LINE_MAX` (16 KiB) are skipped whole (never truncated into a valid-looking prefix); embedded NUL
  lines are skipped. Since 0.5.8 config/event/state/TSV readers use `util_read_line_bounded()`/`util_read_line_clean()`
  (stack-bounded line buffer; overlong line bytes are drained without being retained) so malformed giant lines cannot
  raise peak RSS before rejection. `/proc/mounts` lines > 32 KiB, `/proc/diskstats`/`/proc/net/dev` lines > 16 KiB, cgroup
  `io.stat` lines > 16 KiB are rejected as a whole; device/interface names must match `[A-Za-z0-9._-]` and fit their
  fixed buffers (no silent truncation before sysfs path joins). `cgroup.procs` reads are bounded at 64 KiB and the
  leader PID is the smallest valid PID in that bounded prefix (approximate semantics; incomplete trailing token
  ignored), documented in code/docs.
- **Storage file safety & bounded locks:** existing history/events/meta/state/report-state files must be regular,
  single-link (`st_nlink == 1`), owned by the current euid and not group/other writable (`mode & 0022 == 0`), checked
  on the opened fd/dirfd; rejections leave the file untouched. History/event `flock(LOCK_EX)` waits are bounded by
  `STORAGE_APPEND_LOCK_WAIT_MS` (200 ms, nonblocking + poll); timeout or signal interruption skips that append and
  returns `STORAGE_ERR_LOCKED` without modifying existing data, recording a daemon `storage_error` event/throttled
  diagnostic. Lock-file polling also stops on EINTR/timeout instead of retrying forever. Report lock wait semantics
  are unchanged (bounded waits already; item 34 state machine not rewritten).
- **Subprocess lifecycle:** mount-probe helper, NVIDIA query and curl children call `PR_SET_PDEATHSIG(SIGKILL)` and
  verify `getppid()` after the race window; all pipe ends are `CLOEXEC`; children close every unnecessary fd
  (`close_range` when available, bounded fallback loop up to 65536) while curl keeps fd 3 for the payload and
  fd 0 for its stdin config. Report/event children already had parent-death/fd sanitization. `/proc/mounts` probing
  and event helpers avoid leaked/looping FDs on failed launches.
- **systemd unit:** `KillMode=mixed` (normal stop signals the main daemon only; forced stop cleans the cgroup),
  `NoNewPrivileges`, empty `CapabilityBoundingSet`/`AmbientCapabilities`, `UMask=0077`,
  `StateDirectoryMode=0700`, `ProtectSystem=strict` + `ReadWritePaths=/var/lib/mtrtool`, `ProtectHome=true`,
  `PrivateTmp=true`, kernel tunables/modules/cgroup protections, `RestrictAddressFamilies=AF_UNIX AF_INET AF_INET6
  AF_NETLINK`, `RestrictRealtime`, `LockPersonality`, `MemoryDenyWriteExecute`, `SystemCallArchitectures=native`;
  `PrivateDevices` is deliberately not enabled (GPU `/dev/nvidia*` and `/sys/class/drm` access). Real service
  start/stop remains maintainer-verified; `systemd-analyze verify` is checked offline. **Custom storage dir (0.5.8):**
  if `[storage] dir` or `MTRTOOL_STORAGE_DIR` points outside `/var/lib/mtrtool`, `ProtectSystem=strict` blocks writes
  and the daemon exits during storage init; keep the hardened unit and add a drop-in with `ReadWritePaths=<dir>` (or
  adjust `StateDirectory=`) and make the directory owned by `User=ubuntu` mode `0700`. The default unit is unchanged.

### v0.5.4 daily report state-machine hardening batch

- **Delivery failure classification:** Feishu async/sync outcomes are classified before recording state. The
  current precise contract (initial 0.5.4 wording "non-2xx" was tightened in 0.5.8/0.5.9 and finalized in 0.5.11) is:
  definite retryable `failed` covers pre-request failures (validation/launch, URL/proxy/DNS resolution, connection
  refused, TLS setup/verification; e.g. curl exit 6/7/35/60/126/127), explicit HTTP 4xx rejection except 408, and
  complete JSON business non-zero `code`/`StatusCode` rejections (e.g. 11232/19006); HTTP 1xx/3xx/408/5xx,
  timeout, cancel/signal, interrupted transfer, TLS shutdown (curl exit 80/56), empty/truncated/missing-status/
  malformed/unparseable responses and other post-send transport errors are uncertain `unknown` and never
  auto-retried, consistently across daemon normal poll, shutdown poll/cancel, and manual `report --send`
  (`feishu_last_failure_definite()`). Connection-pre-send failures remain retryable because no request bytes were
  sent. 0.5.11 decouples accepted HTTP status (`-w %{http_code}` stdout) from the bounded response body
  (`-o /dev/fd/4`) so complete 4xx status priority is independent of body NUL/overflow/backlog.
- **Prep failure conservative merge:** a prep worker exiting before a usable header no longer overwrites the date
  record. The finalizer preserves existing `delivered`/`unknown`/`intent` and newer `failed` attempts (no downgrade,
  no retry-state/event pollution); only absent/same-or-older failed dates become retryable `failed`. **0.5.8:** if
  the parent has not received the lock fd, it tries a non-blocking re-acquire of the same `report.lock`; otherwise it
  records only a diagnostic and leaves the date record untouched (no un-locked write/finalizer). **0.5.11:** the
  SCM_RIGHTS handoff (`lock_sock`, `report_try_recv_lock_fd`, `report_prep_ensure_lock`, `lock_holder_*`) was removed
  entirely: the parent acquires and owns `report.lock` (plus its pinned validated root dirfd) before starting prep,
  so a child exiting/failing can never leave the parent without confirmed lock ownership while writing.
- **Shutdown lock-fd/intent race:** prep cancel kills the worker and loops until reaped while continuously draining
  the `SCM_RIGHTS` socket; the matching-token intent is rolled back under `report.lock` (restoring prior failed
  metadata or removing the fresh intent) regardless of whether the fd arrived. Missing/truncated lock-fd transfer
  (`MSG_CTRUNC`) refuses to send and restores retryable state. **0.5.11 superseded:** there is no lock/root fd
  handoff socket any more; prep/finalize children inherit only a dup of the pinned root dirfd, and parent-owned
  `report.lock` is released only after the date record reaches a definite terminal state.
- **Legacy `report.pending` migration:** the decision path reads the old single-slot file: `status=attempt` /
  `delivered` migrate to `unknown` / `delivered` date records, `status=failed` migrates to a `failed` record
  (keeping attempt/backoff), malformed content conservatively marks today `unknown`; the legacy file is removed
  only after the durable record write. Manual recovery by removing the date record remains available.
- **Scheduling/persistence fixes:** legacy `state`/`report.receipt`/`report_sent` proof backfills delivered records
  for all proven dates including prior dates (fixing the `REPORT_REC_NONE` branch); `unknown`/`intent` suppression
  is keyed by the affected report date and paced monotonically (clock rollback no longer suppresses other dates);
  corrupt-scan diagnostics report actual corrupt entry name(s), not today's filename; canonical decimal record
  fields reject leading zeros.
- **Durability/shutdown budget:** `storage_ensure_dirs()` re-fsyncs the storage root on persistence paths (and
  parent dirs on component creation); diagnostic event appends run after the durable result is published and the
  finalizer child is detached/reaped off the `report.lock` path so a held event lock cannot delay lock release or
  later reports; shutdown fallback keeps the captured failure completion timestamp; manual sync failure backoff
  uses send completion time (bounded monotonic elapsed from attempt start); a live finalizer is only polled during
  shutdown (never raced by a second parent write) and the bounded 3 s budget then exits 1 leaving the last durable
  record consistent for recovery. **0.5.8 correction:** the synchronous parent fallback was removed; only the async
  finalizer worker writes date records, sends a stage-4 ack after directory `fsync` succeeds, and launch failure
  returns an error after ~100 ms while preserving on-disk evidence. **0.5.9:** normal polling also bounds finalizer
  record-persistence retries/launch/relaunch time and enters an explicit durable-failure terminal that releases
  `report.lock` while preserving intent/evidence; cancel waits only a short bounded grace period after stage 4.

### v0.5.5 remaining P2, binary size and docs/CI batch

- **Export storage-root binding:** `history_export_run()` opens the validated storage root with
  `storage_open_root()` before alias checking/opening the output parent and holds that dirfd (dev/ino) for the whole
  export. The alias traversal, `storage_list_series_at()`, `storage_meta_lookup_*_at()` and
  `storage_read_*_range_at()` all operate on the same rootfd; `storage_root_identity_matches()` rechecks the path
  identity before temp creation and before `renameat`, so a replaced/removed root fails safely (alias-style refusal)
  without reading the new tree or overwriting original storage files.
- **Strict event-line validation:** `storage_read_event_lines()` rejects overlong (>32 KiB) and embedded-NUL lines as
  before, then validates that the complete line is exactly one JSON object (`event_json_object_valid()`): strict
  UTF-8/escapes/surrogate pairs, no raw control characters, bounded nesting depth (32), leading/trailing JSON
  whitespace allowed and any other trailing byte rejected. Malformed lines are skipped and counted in
  `storage_read_stats_t.lines_rejected`; report event counting only sees validated lines.
- **Sampling gap on no-new-sample ticks:** `daemon_gap_tick_advance()` is shared by successful host-write ticks and
  healthy no-new-sample ticks (`last_history_ok`), so a loop stall is reported once even when it ends before the next
  collector sample is due (e.g. `interval_seconds=30`, `raw_interval_seconds=5`); failed writes still keep the old
  baseline, and advancing after each healthy tick prevents duplicate `sampling_gap` events.
- **Bounded service meta batches:** the daemon's `svc_meta_batch_t` stores only `hash + strdup(path) + strdup(name)`
  for changed identities and flushes at 256 items or 256 KiB through `storage_meta_upsert_services_view()`; the
  buffer array is reused across ticks, each flush is an atomic two-pass `services.tsv` rewrite with the same hash
  dedupe/last-wins semantics, and failures leave cache entries unmarked so the next services tick retries them.
  Meta cache updates happen after each successful batch flush; `svc_meta_prune` still runs only when all batches
  succeeded.
- **Report child fd 0 handling:** `report_record_read_at()` validates the dirfd with `dirfd < 0` (fd 0 is a valid
  descriptor), and report prep/finalize children reopen `/dev/null` on fds 0/1/2 after closing inherited stdio so
  storage/report descriptors are never recycled as fd 0; fixes the CI runner-only case where the workspace path
  component count made `storage_open_root()` return fd 1 and `report-state` become fd 0, which had marked valid
  records corrupt and left failed/unknown finalize transitions retrying.

### v0.5.6 performance optimization and validation docs batch

- **Disk topology cache (`collectors.c`):** `disk_topo_cache_entry_t` is keyed by device name + major/minor and stores
  the virtual/partition/stacked/physical verdict. Pure-name rejections are cached without syscalls; other entries
  recheck `/sys/block/<name>` dev/ino/mtime/ctime on every sample and recompute full topology (partition file,
  `slaves/`, `device` link, `realpath`, `/virtual/`) at least every 5 s. Hotplug removal clears baselines; same-name
  major/minor changes reset the baseline; a slot hint makes active-disk lookup O(1) while preserving the 256-state
  cap/detail cap and all-disk iterator.
- **cgroup scratch reuse (`collectors.c`):** per-recursion-depth path buffers and a reusable `io.stat` line buffer
  (raw `read` line splitter preserving whole-line oversize/embedded-NUL/EOF rejection) remove per-directory/per-service
  heap churn; `service_index_rebuild()` reuses its table when capacity is unchanged. Service identity/inode reset,
  top-K union, persistence iteration and high-water/free-list semantics are unchanged.
- **TUI changed-only snapshot/redraw (`collectors.h/.c`, `ui.c`):** new `collectors_ctx_collect_at_changed()` keeps the
  full-copy `collectors_ctx_collect_at()` contract for tests/daemon while copying the ~358 KiB snapshot only when
  `updated != 0`; the TUI collects directly into `st->snap` and drops the unconditional dirty flag after poll ticks,
  keeping second-level clock/state/message/stale/async updates.
- **Async publishing (`collectors.c`):** `mount_probe_publish()` returns early when no slot has publish_pending and
  no mount-due rebuild is pending; GPU presence/value snapshots suppress identical `METRICS_UPDATE_GPU` publishes
  (first result, timeout/error clearing and value changes still publish) while keeping query cadence/timeouts.
  **0.5.8 correction:** suppressing identical GPU updates let a constant healthy GPU age out of the live ring; every
  completed GPU observation now advances `gpu_timestamp`/`METRICS_UPDATE_GPU` while the TUI still skips redraws when
  only identical GPU values changed (probe failures still clear fields and insert a NAN gap).
- **Incremental 7d host history (`storage.c/.h`, `ui_data.c/.h`):** `storage_host_file_info_at()` and
  `storage_read_host_from_at()` expose per-date file identity/valid_end/future detection and offset streaming;
  the UI cache validates storage root + `history/` dir dev/ino, date list, per-file dev/ino/size/mtime and parsed offset,
  merges appended records, recomputes trimmed first bucket, tracks already-stored future records, and falls back to the
  original full `history_aggregate_host()` path on any replacement/tail/rollback/cross-day/error mismatch. Disk-series
  loading (`ui_history_load_disk`) and live merge behavior are unchanged.
- **Export metadata index (`storage.c/.h`, `history.c`):** `storage_meta_index_load_at()` parses `mounts.tsv` or
  `services.tsv` once into a compact hash index preserving first-valid-row-wins and error-as-fallback semantics;
  `export_mount`/`export_service` reuse it for all series while keeping the same pinned rootfd and CSV bytes.
  **0.5.8 bounds:** the batch index is capped at 4,096 rows / 2 MiB (row/byte limit failure falls back to
  per-key lookup with identical CSV), parsing is line-streamed, and single-series export always uses on-demand key
  lookup without loading the whole metadata table.

### v0.5.7 module structure refactor batch

Pure code-movement refactor of the five largest modules (version 0.5.7, binary unchanged at 346,528 B). No behavior,
CLI, configuration, storage/event format, log/i18n string, TUI output, state-machine semantics or performance
characteristics intentionally changed; public headers `report.h`/`storage.h`/`collectors.h`/`daemon.h`/`ui.h` keep
their APIs and structures, and shared internal declarations live in new private `*_internal.h` headers. Internal
cross-file helpers are prefixed (`report_state_*`, `storage_*`, `collectors_*`, `daemon_*`, `ui_draw_*`) and the build
continues to use the Makefile's `src/*.c` wildcard.

- `report.c` 6,390 → `report.c` 623 (CLI/attempt/reconciliation/public API), `report_generate.c` 1,027 (report
  generation/rendering), `report_state.c` 2,076 (date records/legacy pending/receipt/backfill/state transitions),
  `report_async.c` 2,695 (async prep/send/finalize + IPC/lock fd), plus `report_internal.h` 144.
- `storage.c` 4,463 → `storage.c` 1,822 (root identity/locks/cleanup/atomic writes/public entry), `storage_codec.c`
  340 (codecs/hashing/date paths), `storage_history.c` 834 (history append/read/listing), `storage_meta.c` 835
  (TSV meta upsert/lookup/index), `storage_events.c` 693 (events/state), plus `storage_internal.h` 80.
- `collectors.c` 3,605 → `collectors.c` 1,264 (context/scheduling/publication/host+GPU sampling),
  `collectors_cgroup.c` 888 (cgroup v2 services/top-K/iterators), `collectors_disk.c` 1,257 (diskstats/topology/disk
  usage/mount probe), plus `collectors_internal.h` 296.
- `daemon.c` 1,846 → `daemon.c` 790 (main loop/lock/scheduling/alerts/shutdown), `daemon_history.c` 998 (event queue,
  history writing/cleanup, service-meta batches), plus `daemon_internal.h` 135.
- `ui.c` 2,379 → `ui.c` 1,018 (main loop/input/header/status/help/splash), `ui_draw.c` 1,300 (draw helpers, chart
  grid/panels/pages), plus `ui_internal.h` 119.
- Not split in this batch: `feishu.c` (1,985), `history.c` (1,298), `ui_data.c` (1,086) and the remaining
  sub-1,300-line modules keep their existing layout; `docs/architecture*.md` remains untouched.

### v0.5.8 0.5.7 re-review fix batch

Implements the GPT read-only 0.5.7 re-review findings (2 P1 + 3 P2 + 3 P3; no GPT/codex review in this batch), version
0.5.8, binary unchanged at 346,528 B, `docs/architecture*.md` unchanged.

- **Uncertain delivery classification (`feishu.c`, `report.c`, `report_async.c`):** curl exit 80 (TLS shutdown) is no
  longer a definite failure; explicit HTTP 4xx rejection (except 408), complete JSON business rejections (numeric
  non-zero `code`/`StatusCode`, e.g. 11232/19006), and pre-request failures (validation/launch, DNS/connect/TLS
  setup; e.g. curl exit 6/7/35/60) are definite retryable `failed` (the 0.5.9 batch restores/clarifies this last
  category in code comments and docs); HTTP 1xx/3xx/5xx, timeouts, empty/truncated/malformed responses,
  canceled/interrupted transfers and post-send transport errors are `unknown` and never auto-retried across manual,
  daemon poll and shutdown cancel entry points.
- **Prep lock handoff (`report_async.c`):** `MTRTOOL_TEST_PREP_EXIT_BEFORE_HEADER` now exits before lock-fd handoff;
  `report_prep_ensure_lock()` re-acquires the same `report.lock` non-blockingly before any `PREP_FAILED` finalizer;
  if the lock is held elsewhere, only a diagnostic is recorded and the date record is left untouched. **0.5.11
  superseded:** prep never acquires or transfers `report.lock`; the attempt's parent already owns it for the whole
  attempt, so `PREP_FAILED` finalizers always run under the same parent-held lock.
- **Shutdown durability/budget/leaks (`report_async.c`, `report_state.c`):** finalizer sends a stage-4 ack only after
  the date record's directory `fsync` succeeds; cancel accepts only that ack/proof/done (not a visible renamed file).
  The synchronous parent persistence fallback was removed: finalizer launch failure retries ~100 ms, returns
  `STORAGE_ERR_IO` (daemon exits 1), and leaves intent/evidence on disk; total wait is bounded (~3 s including event
  budget). All cancel/failure exits free the finalizer allocation and fds.
- **GPU live series (`collectors.c`, `ui.c`):** every completed GPU observation advances timestamp/update mask;
  redraws remain throttled for unchanged visible values; real probe failures create NAN gaps.
- **Closed stdio curl channels (`feishu.c`):** `job_start()` moves config/payload/stdout/stderr source fds to
  `F_DUPFD_CLOEXEC` fds >=8 before installing targets 0–3, clears `FD_CLOEXEC` on 0–3 and closes all source/parent
  fds >=4, so `curl -K -` and `/dev/fd/3` still work when stdin/stdout/stderr were closed at startup.
- **Bounded line reads and metadata index limits (`util.c/.h`, `config.c`, `storage_events.c`, `storage_meta.c`,
  `history.c`):** streaming line readers drain overlong lines; batch export index is bounded and falls back to
  on-demand key lookups; single-series exports never load the full metadata table.
- **Docs/build:** systemd unit/README/implementation document the custom storage `ReadWritePaths` drop-in; Makefile
  includes `build/test_obj/main.d`. See `docs/known-issues.md` §12 for per-item tests and residual risks.

### v0.5.9 0.5.8 re-review fix batch

Implements the GPT read-only 0.5.8 re-review findings (1 P1 + 1 P2 + 1 P3 plus failure-classification contract/doc
consistency; no GPT/codex review in this batch), version 0.5.9, release-only LTO (`-flto=auto`; test objects stay
non-LTO), binary 330,144 B, `docs/architecture*.md` unchanged.

- **Active-root identity follows `report.lock` handoff (`storage.c/.h`, `report_state.c`, `report_async.c`,
  `storage_events.c`):** **(historical 0.5.9 implementation; superseded by 0.5.11 parent-owned lock + inherited
  pinned root dirfd, no SCM_RIGHTS handoff)** `storage_lock_dup_root_fd()` lets the prep child send the pinned validated root dirfd with
  the lock fd over `SCM_RIGHTS`; `storage_active_root_adopt()` registers/refcounts it in the parent (sharing the
  daemon `<dir>/lock` registration when present) and `report_release_lock()` drops exactly that reference without
  closing a daemon-held pinned root. The prep child keeps its active-root registration for post-handoff writes until
  exit. `report_finalize_launch()` passes a dup of the pinned root dirfd into the finalizer child (kept as fd 4 by
  `report_child_sanitize_fds_root()`), and `report_record_*_at()` / `storage_state_save_at()` /
  `report_receipt_write_impl(rootfd)` use it for date-record load/write/fsync/rename, receipt and state instead of
  re-resolving the storage path. A renamed/replaced root can no longer redirect finalizer writes to a new tree; lock
  and root identity stay bound and fds/active-root references are released without leaks.
- **Bounded normal finalizer terminal state (`report_async.c`):** the finalizer record retry loop has a ~2 s budget
  (50 ms spacing) and, on exhaustion, sends a `durable_failure` result (stage 2 with `durable_failure=1` /
  `proof_failed=1`) after a best-effort `storage_error` event; parent normal polling bounds launch retries (~3 s,
  100 ms spacing), child death relaunches (max 8 / ~3 s), and the whole finalize phase (~5 s). The terminal path
  preserves on-disk intent/evidence, suppresses automatic retry of that date in the context, emits a best-effort
  diagnostic event when parent-initiated, releases `report.lock` (including active-root ref), clears
  `in_flight`/phase/finalizer state, and returns a conservative error result
  (`durable_failure/state_save_failed/pending_unconfirmed`). Shutdown cancel keeps the bounded ~3 s budget and
  exit 1 semantics.
- **Stage-4 shutdown exit (`report_async.c`):** `record_ready` (stage-4 durable date-record confirmation) is part of
  the cancel wait condition; once stage 4 is received, shutdown only grants a short ~1 s bounded grace period for
  non-critical receipt/state/event tail output and then safely aborts/reaps/frees the finalizer. State consistency is
  anchored by the fsynced stage-4 record.
- **Failure classification contract (`feishu.c/.h`, `report*.c`, tests, docs):** unified exact policy: pre-request
  definite failures (validation/launch, URL/proxy/DNS/connect/TLS setup; e.g. curl exit 4/6/7/35/43/48/60/126/127,
  plus existing SSL setup codes) and explicit rejections (HTTP 4xx except 408; complete JSON numeric non-zero
  `code`/`StatusCode` such as 11232/19006) are retryable `failed`; post-send/timeout/empty/truncated/malformed
  responses, TLS shutdown (curl exit 80), and HTTP 1xx/3xx/408/5xx are `unknown` (0.5.10 clarifies status/body
  priority; 0.5.11 decouples status and body on separate curl fds: with curl exit 0, a complete valid 3-digit 4xx
  status except 408 from stdout `-w %{http_code}` wins over a NUL/oversized/backlog/unparseable body on fd 4 and is
  definite `failed`; missing/incomplete/garbled status remains `unknown`; 2xx success requires no NUL/overflow and a
  complete valid bounded JSON body with numeric zero `code`/`StatusCode`; empty 2xx/3xx/5xx/408/1xx are `unknown`;
  pre-connection curl exits 6/7/60 etc are `failed`, exit 56/80/timeout are `unknown`). Comments, CHANGELOG,
  known-issues, implementation and test expectations use this exact wording (removing the misleading “only
  4xx/business” absolute claim).
- **Docs/version:** version 0.5.9 (`common.h`/`i18n.c`/README/help/tests); updated README/README.zh-CN, `CHANGELOG.md`,
  `docs/implementation.md`, `docs/testing.md`, `docs/known-issues.md` (new §13 incl. honest residual risks and
  validation); `docs/architecture*.md` unchanged.

### v0.5.10 0.5.9 re-review fix batch

Implements the GPT read-only 0.5.9 re-review findings (1 P1 + 2 P2 + 1 P3 plus lazy `check-docs` probe step; no
GPT/codex review in this batch), version 0.5.10, `docs/architecture*.md` unchanged.

- **Partial `SCM_RIGHTS` receive leak (`report_async.c`, `report.h`):** *(historical; 0.5.11 removed the receiver
  and all lock/root fd handoff paths outright)* the lock-fd receiver collects every installed
  descriptor from all `SCM_RIGHTS` cmsgs into a bounded array before validating the message, and on any
  `MSG_CTRUNC`/`MSG_TRUNC`, missing/extra/invalid cmsg, non-1-byte payload or already-held lock it closes every
  received fd (including the first, lock fd installed before kernel truncation) and refuses the handoff. The active
  root is adopted only after the two-fd message validates; all failure paths release/rollback any registration and
  leave `report.lock` re-acquirable. A test-only `report_test_recv_lock_fd()` wrapper drives the real receiver from a
  forked helper: RLIMIT_NOFILE=5 leaves only one free fd slot so the kernel installs the lock fd and sets
  `MSG_CTRUNC` (partial receive), and a separate three-fd `SCM_RIGHTS` message covers extra-fd closure; both assert
  all received fds are closed, `report.lock` is re-acquirable, no active-root registration leaks and no LSan report.
- **Diagnostic event disk I/O off the daemon loop (`report_state.c`, `report_async.c`, `report_internal.h`,
  `storage_events.c`):** *(0.5.11 replaces the 4-slot best-effort tracking with a bounded queue/deadline/PID-retention
  design described below)* report diagnostic/report events are appended by a short-lived helper child that resets
  signals, attaches `/dev/null` to stdio and closes every inherited fd (including the parent's `report.lock`) before
  opening the event log. Synchronous/CLI paths (`report_event`, `report_state_save_error_event`,
  `report_delivery_event`) wait at most 250 ms for the helper and otherwise kill/reap it and emit a localized
  degradation warning while preserving durable report state; the daemon durable-failure terminal
  (`report_async_durable_failure_terminal`) instead spawns the helper detached and tracks/reaps it in
  `report_async_t` (bounded ~100 ms grace then kill on shutdown). `report_async_poll()`/the daemon main loop never
  block on event-log fsync; new test hook `MTRTOOL_TEST_EVENT_FSYNC_DELAY_MS`/`..._FILE` (30 s cap) simulates slow
  event fsync. Tests cover in-process durable failure with a 5 s fsync delay, bounded CLI `report --send` exit with a
  5 s delay, and a daemon whose 30 s-delayed terminal diagnostic event does not block sampling or SIGTERM.
- **Date-record read errors are not persistence success (`report_state.c`, `report_async.c`):** date-record loads
  now distinguish `REPORT_REC_OK`, `REPORT_REC_CORRUPT` (deterministic, preserves evidence, returns
  `STORAGE_ERR_CORRUPT` conservative terminal), `REPORT_REC_IO` (retryable read error, returns `STORAGE_ERR_IO`) and
  stronger existing records (`delivered`/`unknown`/protected `intent`/newer attempt stay untouched). Finalizer
  failed/unknown transitions retry IO reads within the ~2 s record budget, send stage-4 only after the transition
  persists, and on exhaustion send `durable_failure`; shutdown cancel therefore returns `STORAGE_ERR_IO` instead of
  success. Test hook `MTRTOOL_TEST_RECORD_READ_FAIL_COUNT` (`>0` transient, `<0` permanent) covers transient recovery
  (1/3 failures), permanent normal-poll durable failure preserving intent, and permanent/transient read errors on the
  shutdown path.
- **HTTP 4xx status/body precedence (`feishu.c`, `feishu.h`):** *(historical; 0.5.11 decouples status and body on
  dedicated pipes, see below)* stdout keeps a rolling 16-byte tail independent of
  the 4095-byte body capture cap, so a complete `\n%{http_code}` suffix is parsed even when the body overflows or the
  first capture contains NUL. Evaluation order for curl exit 0: missing/invalid status → `unknown`; complete valid
  HTTP 4xx (except 408) → definite retryable `failed` regardless of NUL/oversized/unparseable body; 408/1xx/3xx/5xx
  → `unknown`; 2xx then requires no NUL, no overflow/truncation and a valid JSON object with numeric zero
  `code`/`StatusCode` (success) or numeric non-zero rejection (`failed`). Fake-curl tests cover 400+NUL/oversized body
  (`failed`), 400+truncated status (`unknown`), 500+NUL (`unknown`), and 200+NUL/oversized (`unknown`).
- **Lazy sanitizer probe (`Makefile`):** see build section; `make check-docs` is independent of compiler probing.

### v0.5.11 simplified lock-ownership/bounded-terminal redesign + 0.5.10 final-review fixes

Implements maintainer option ② for the report async state machine (bounded terminal + simplified lock handoff) and the
0.5.10 final-report findings (no GPT/codex review in this batch), version 0.5.11, `docs/architecture*.md` unchanged.

- **Parent-owned `report.lock` + pinned root for the whole attempt (`report_async.c`, `report.c`, `report.h`,
  `report_state.c`, `storage_events.c`):** `report_async_begin()` acquires `report.lock` itself (bounded non-blocking
  try for the daemon loop; manual `report --send` waits up to 5 s), registers the validated root in active-root
  state, and holds both `lock_fd` and the pinned root dirfd until the date record reaches a definite terminal state
  (delivered/unknown/failed proof or explicit durable failure), releasing on every failure/timeout/cancel/shutdown
  path. Prep/finalize children inherit a dup of the pinned root dirfd only (no lock fd), close every other inherited
  fd, and run record/state/archive/receipt/event-scan operations relative to it (`*_at()` helpers including
  `storage_state_load_at`, `storage_state_save_at`, `storage_read_event_lines_at`, `report_archive_write_at`,
  `report_record_*_at`, `report_reconcile_locked_at`, `report_record_decide_at`, `report_legacy_backfill_proofs_at`);
  the failure finalize branch now saves compatibility `state` via `storage_state_save_at()` too. All SCM_RIGHTS
  lock/root fd handoff code, socketpair, receiver/adopt path, lock-holder/control pipe, and the old
  `MTRTOOL_TEST_LOCK_FD_TRUNCATE`/`PREP_SKIP_LOCK_FD`/`PREP_LOCK_FD_DELAY_MS` hooks were removed. Prep exits right
  after writing its bounded result pipe (no control wait); finalize uses the bounded stage protocol unchanged.
  Parent death closes the lock fd so the kernel releases `report.lock`; children are `PR_SET_PDEATHSIG`-bound.
  `report_attempt()` (manual CLI) also uses the pinned root dirfd for archive/intent/transitions/receipt/state.
- **Bounded attempt/prep/finalize terminals:** prep has a runtime budget (`REPORT_PREP_BUDGET_MS` 5 s, test override
  `MTRTOOL_TEST_PREP_BUDGET_MS`): on expiry the parent SIGKILLs and reaps the worker, then launches the bounded
  finalizer with outcome `REPORT_FINALIZE_PREP_CANCELLED`, which restores the matching-token intent (or prior failed
  metadata) inside the child so the daemon loop performs no synchronous record I/O; timeout terminal returns
  `attempted=1`, `sent=0`, "report preparation timed out", releases lock/in-flight. Finalizer record retries remain
  ~2 s, launch ~3 s, relaunch max 8 / ~3 s, full phase ~5 s, shutdown persistence wait ~3 s with stage-4 early exit
  (~1 s tail grace). Persistent failures enter `durable_failure` preserving intent/stronger evidence and never report
  delivered/success.
- **Bounded asynchronous diagnostic event queue (`report_async.c`, `report.h`, `report_internal.h`,
  `storage_events.c`):** parent-persisted terminal diagnostic events go through an 8-slot queue
  (`REPORT_EVENT_QUEUE_MAX`). Capacity is checked before `fork`: a full queue drops the new diagnostic event, increments
  `ctx->event_dropped`, and emits the localized degradation warning (never silent). Each helper has a shared runtime
  deadline (`REPORT_EVENT_HELPER_BUDGET_MS` 250 ms, same as CLI sync helper wait; CLI bounded kill/reap grace
  `REPORT_EVENT_REAP_GRACE_MS` 200 ms; shutdown grace `REPORT_EVENT_SHUTDOWN_GRACE_MS` 100 ms). Overdue or cancelled
  helpers are SIGKILLed, warned once, and their PID is retained until `waitpid` actually reaps it (never dropped on
  timeout); non-zero helper exits are counted/reported as degraded. New hooks `MTRTOOL_TEST_EVENT_APPEND_FAIL` and
  `report_test_event_submit/reap` exercise full-queue rejection, slow fsync kill/reap, helper failure exit, cancel,
  PID retention and fd/LSan cleanliness.
- **Record read error semantics (`report_state.c`, `report_async.c`, `report.c`):** `fstat`/read/close system-call
  failures (e.g. `EIO`) in `report_record_read_at()` are `REPORT_REC_IO` retryable, while only type/nlink/owner/mode/
  size/format/decode violations are `REPORT_REC_CORRUPT`; a non-directory/no-follow-symlink `report-state` entry
  (`ENOTDIR`/`ELOOP`) is deterministic `CORRUPT`. Prep and manual decide retry `REPORT_REC_IO` for up to ~2 s then
  enter conservative durable-failure without sending or migrating intent; finalize retries IO within its ~2 s budget
  and never sends stage-4 on exhaustion/corrupt. New `MTRTOOL_TEST_RECORD_FSTAT_FAIL_COUNT/ERRNO` hooks cover
  transient fstat EIO recovery, permanent finalize/prep durable-failure and evidence preservation.
- **HTTP status/body decoupling (`feishu.c`, `feishu.h`):** curl writes the response body to a dedicated inherited
  fd/pipe (`-o /dev/fd/4`) and the HTTP status alone to stdout (`-w %{http_code}`); body/status/stderr pipes are
  drained non-blocking across polls to EOF (4095-byte body capture cap, excess discarded safely, 2 s bounded
  post-exit drain deadline). Status stdout must be exactly a complete 3-digit 1xx–5xx code. Classification for curl
  exit 0: missing/incomplete/garbled status → `unknown`; complete valid HTTP 4xx except 408 → definite retryable
  `failed` regardless of body NUL/oversized/backlog/pseudo-tail/format; 1xx/3xx/408/5xx → `unknown`; 2xx requires no
  NUL, no overflow/truncation and a complete bounded JSON body with numeric zero `code`/`StatusCode` (success) or
  numeric non-zero business rejection (`failed`); empty 2xx body → `unknown`. Non-zero curl exit keeps the
  pre-connection (exit 6/7/60 etc → `failed`) vs post-send/timeout/exit 56/80 (→ `unknown`) split. Fake-curl scripts
  were updated to emulate the fd-4 body/stdout-status protocol, and new >64 KiB backlog/NUL/pseudo-`\n400` tests cover
  the decoupled path; argv/env whitelist/fd hygiene are preserved (`fd 4` added, close from 5).
- **Docs/failure-classification consistency:** `feishu.h`, tests, `CHANGELOG.md`, this document and
  `docs/known-issues.md` use the exact classification above and note that 0.5.8–0.5.10 internal descriptions
  (SCM_RIGHTS lock/root handoff, 16-byte rolling stdout tail, 4-slot detached event PID tracking) are superseded by
  the 0.5.11 design; `docs/architecture*.md` remain unchanged.

## 3. Collectors, metrics, and TUI

Formulas and design rationale are in [`architecture.md`](architecture.md) §6–7; implementation specifics:

- All rates use the real monotonic interval `Δt`; counter rollback (`Δ < 0`) discards the sample and rebuilds the
  baseline; unavailable values render `--`. CPU uses the first `/proc/stat` line (`busy = total - idle - iowait`).
  Memory uses `MemTotal - MemAvailable`; Swap uses `SwapTotal - SwapFree`. Network TX scans all of `/proc/net/dev` for
  configured comma-separated interface lists (summing them, ignoring `lo`; missing interfaces show `--`).
- GPU exists only when NVIDIA (`/dev/nvidia*` + executable `nvidia-smi`) or AMD sysfs is detected. NVIDIA queries are
  async across event-loop turns: nonblocking pipe setup, bounded reads per poll (8×1024 bytes then yield),
  `waitpid(WNOHANG)`, 500 ms timeout, `SIGKILL` + deferred reap, 50 ms poll wake, first CSV line retained, multi-GPU
  drain, per-field `[N/A]`, independent used/total formatting; paused completions keep their completion timestamp; no
  GPU means zero subprocesses and a localized notice.
- Disk usage probes run as per-mount helper child processes:
  `fork`/`exec <exe> --mount-probe-helper <path> <fstype> <device>`, at most one in-flight helper per mount in a
  bounded slot table (128 slots, scanning beyond the 16-mount display cap, alias dedup by `st_dev`). The helper opens
  the mount path once and derives identity/capacity/fstype via
  `fstat`/`fstatvfs`/`fstatfs` (with `O_PATH` fallback), rejecting a resolved filesystem magic that does not match the
  recorded fstype (for example NFS/FUSE overmounted behind a stale ext4 record) as stale/unavailable. Local-fs
  allowlist: ext2/3/4, xfs, btrfs, vfat/fat/msdos, exfat, ntfs/ntfs3, f2fs, jfs, reiserfs/4, nilfs2, minix, ufs,
  hfs/hfsplus, iso9660, udf, squashfs, erofs, zfs. Reads are bounded/NUL-terminated by read length; timeout/cancel sends
  `SIGKILL` and reaps with `waitpid(WNOHANG)` without joining, so a helper stuck in uninterruptible wait cannot block
  the TUI/shell exit. Healthy mounts publish independently; failed/timed-out/rejected mounts become `-- [stale]` with
  NaN fields; device/fstype changes invalidate cached values. `getline` reads full records, full unescaped paths live in
  `mount_key` (display label truncated independently), and paths overflowing `PATH_MAX` are skipped before probing.
- Disk IO reads `/proc/diskstats` for whole physical disks only: partitions excluded via sysfs `partition` + name rules;
  virtual/stacked devices excluded (`loop`, `ram`, `sr`, `zram`, `fd`, `dm-*`, `md*`, `nbd`, `rbd`, `drbd`, `bcache`,
  `mtdblock`, `zd*`) plus sysfs topology checks (`device` link, no path under `/virtual/`, non-empty `slaves/`).
  Metrics: read/write KB/s, await ms, svctm ms, busy %; baselines use the monotonic timestamp at the diskstats read
  (injectable clock in tests); busy% clamped 0–100. All physical disks (up to 256 baselines) feed overview aggregates;
  Disk Details shows up to 16; overview IO Busy is the max per-disk busy%. Zero denominators render `--`.
- Services read cgroup v2 (`/sys/fs/cgroup`) active cgroups (`pids.current > 0`): systemd system/user `.service` units,
  `.scope` units, and Docker scopes (`docker-<id>.scope` → `docker:<12-char-id>`); `.slice`, `init.scope`, non-service
  and plain non-unit dirs are excluded. Columns: Tasks, %CPU (`Δusage_usec`), Memory (`memory.current`), Input/s and
  Output/s (`Δio.stat rbytes`/`wbytes`). Uses dirfd `openat`/`fdopendir`, same-fd `fstat` identity, rolling full-path
  hash, path-identity hash table with free list and dev/inode recreation validation. Candidates use bounded streaming
  top-K min-heaps (K=512) per CPU/Memory/IO key, unioned/deduplicated by cgroup identity (`path_hash`/`dev`/`ino`) into
  a bounded snapshot (3×K=1536) sorted with qsort; same display names in different slices stay distinct, and services
  beyond position 512 still enter for `m`/`i`. `io.stat` is streamed through a reused line buffer with whole-line
  overlong/NUL rejection (same semantics as `getline`); missing/malformed resets baselines;
  readable empty `io.stat` is zero traffic after baseline.
- Metric data: snapshot with per-group update masks and timestamps; per-disk IO records; disk usage keeps a full-length
  `mount_key` identity; service records; fixed ring buffers; `metrics_store_t` sizes capacity from the minimum positive
  collector period so a fast=10 s configuration still keeps full 15-minute GPU/disk-usage windows. Groups append only
  at their own update timestamps; per-mount `updated`/capture timestamps keep interleaved completions independent.
  `collectors_ctx_for_each_service`/`collectors_ctx_for_each_disk` expose all active services/disks for persistence
  independently of the bounded TUI snapshot; fast snapshots capture `/proc/loadavg` at collection time for retries.
- **TUI v0.4b (current version 0.5.11):** fixed classic terminal theme (black background; white text; green titles/normal data/selection accent;
  yellow warn; red crit; cyan info; dark gray axes/secondary labels/threshold lines; fixed after `start_color()`/`use_default_colors()`,
  monochrome fallback without colors; no theme switching). Startup splash shows only the static ANSI Shadow logo (69×6 cells, U+2588 main
  green mass + box-drawing shadow in gray) and version line, with no tagline/slogan or dismiss hint; any key or ~2 s dismisses it
  non-blockingly while sampling continues. Header keeps the compact `◇ mtrtool 0.5.11` mark; help/about shows only `mtrtool 0.5.11`
  (no tagline or version/redesign slogan); the help overlay includes the logo, host, terminal, storage path, history state, pages, all keys,
  windows, sources, color legend and notes. Layout uses a framed content area with panel title rules, two-column chart
  grid (single column on narrow widths), two status rows and a key hint footer; 80×24 and 120×30 are usable and `KEY_RESIZE` reallocates
  buffers and repaints.
- **Pages and keys:** `1` System (CPU %, memory used + %, swap used + %), `2` Network & GPU (public/internal TX, GPU util/memory/temp
  live charts or localized "No GPU detected" notice with explanation), `3` Disks (one Braille donut per mount + legend with mount, used/
  total, %, device; >90% red, >85% yellow, stale `-- [陈旧]`; scrollable; `[sampling] disk_usage_seconds` auto + `f` async refresh;
  the status bar shows the configured period), `4` Disk IO (read/write KB/s,
  await ms, svctm ms, busy % for aggregate by default; `d` cycles aggregate/each physical disk; info panel with current selection,
  disk list and switch hint), `5` Services (PID, Service,
  Tasks, %CPU, Memory, Input/s, Output/s; `↑/↓` selects/scrolls; selected detail shows full name and cgroup path from
  `collectors_ctx_service_path`; long names truncated with U+2026). `←/→` cycles 1h/24h/7d (initial from `[ui] default_range`); `l`
  toggles zh/en live (including inside help); `p` pause/resume (freezes display/sampling/history reload, no fake Δt spikes); `r` clears
  live rings/baselines and resets collectors while loaded history stays visible and storage files are untouched; `f` requests immediate
  mount-usage probes (`collectors_ctx_request_disk_usage_refresh`, helpers remain async) and shows a status message (while paused it
  shows a "resume first" status message and does not refresh); `?` opens a scrollable
  help overlay (`↑/↓`/`PgUp/PgDn`/`j/k`, `l` language, any other key closes, pinned hint row). `draw_help` records the actual
  `help_max_scroll`; input clamps against it and only marks dirty / `clearok` when the scroll position actually changes or `l`
  toggles language, so extra scroll keys at the top/bottom boundary emit no repaint; `q` exits and restores terminal/cursor
  (SIGINT/SIGTERM likewise). Services sort keys: `t` Tasks, `c` %CPU, `m` Memory, `i` Input, `o` Output, `n` Name, `P` PID (uppercase;
  lowercase `p` stays pause); each key selects its column (numeric descending / Name,PID ascending by default) and re-pressing toggles
  asc/desc; active header shows `▼`/`▲`; ties break deterministically by name and cgroup identity (qsort O(n log n)).
- **Charts and axes:** Y-axis uses nice ticks with unit labels (`%`, `K/M/G` for memory MB, compact `K/M` with Mbps/KB/s in titles,
  `ms`, `°C`); fixed bounds are 0–100% for CPU, memory %, swap %, disk busy and IO busy, and 0–total MB for memory/swap used (and GPU
  memory when total known); bandwidth/read/write/await/svctm/GPU temp auto nice-scale from 0 with 10% headroom and include enabled
  warn/crit thresholds, lower bound 0. X-axis shows evenly spaced local time labels (1h/24h `HH:MM`, 7d `MM-DD`) under the plot. Each
  chart title shows the current value (semantic warn/crit colour) and optional `W.../C...` threshold annotation; the summary row shows
  min/max/avg; dashed neutral threshold lines are drawn at their exact scaled positions and only breaching data cells use yellow/red.
  Help text and the mounts status bar reference configuration keys (`disk_usage_seconds`, `raw_interval_seconds`) instead of
  hard-coded 5 s values. Axis/time tick calculations guard finite/range bounds before float-to-int conversions, so extreme
  finite values cannot trigger undefined conversions or runaway tick counts.
  `charts.c` adds `braille_chart_render_scaled` (explicit Y range, gaps, threshold lines/flags) and `braille_donut_render` (thick used
  arc + thin free outer band).
- **History loading and merging:** `ui_data.c` loads host history via `history_aggregate_host` for 1h/24h/7d (10/60/300 s buckets);
  per-disk history is loaded only for the currently selected disk to bound RSS. Charts merge bucket averages (NaN for empty buckets)
  with live ring samples mapped from monotonic to wall time; live samples newer than the last history bucket are appended, with explicit
  NaN gap markers for live gaps >3× interval and transition gaps >1.5×bucket+live interval. The selected window reloads on startup, range
  change and every 5 s while a chart page is visible (not every second; paused reload is skipped), so 7d files are not rescanned at 1 Hz.
  States: storage disabled, unreadable, no history/daemon not running, insufficient history (<range), stale history; each maps to a
  localized notice while live charts keep working. Disk IO also tracks the selected disk's own read result (`disk_read_error`): a
  readable Host with an unreadable selected-disk file shows a disk-specific notice instead of silently degrading, clears on switching
  to aggregate/another disk and recovers on retry; aggregate mode keeps using the Host state. The notice is shown in status line 1 only on history-backed pages
  (`page_uses_history_notice`: 1 System, 2 Network & GPU, 4 Disk IO); pages 3 Disks and 5 Services are real-time only and keep their
  own hints (mounts hint, `sort.keys`) while the help overlay still shows the history notice. Transient `status_msg` messages
  (p/f/r) keep priority over the notice. GPU charts are live-only because the v0.4a record format has no GPU fields.
- **Services PID and collector change:** cgroup v2 services read `cgroup.procs` (bounded first 8 KiB) and expose the smallest valid
  positive leader PID as `metrics_service_t.pid` (0 when missing/unreadable/malformed -> `--` in UI); identity (`path_hash`/`dev`/`ino`)
  and top-K heaps/union are unchanged; persistence iteration (`collectors_ctx_for_each_service`) also carries the PID (not persisted in
  the fixed 44-byte service record, so on-disk format is unchanged). `collectors_ctx_request_disk_usage_refresh()` clears the disk-usage
  schedule timestamp so the next collect starts/parses mount probes immediately without blocking.

## 4. Alerts and Feishu delivery

- `alerts_init_rule`/`alerts_evaluate` implement the pure state machine. Disabled rule: no events, state reset to OK.
  Non-finite/NaN/Inf value: state unchanged, no event (unavailable data never recovers). OK: `value >= warn` →
  PENDING (`pending_since = now`, provisional WARN/CRIT, duration 0). PENDING: `value < warn` → OK quietly;
  `now - pending_since >= for_seconds` (exact boundary supported) → FIRING(WARN/CRIT) with
  `firing_since = last_sent_time = now`, `last_sent_level`, duration and threshold. FIRING(WARN): `value <= warn` → OK +
  RECOVERED (threshold warn); `value >= crit` → FIRING(CRIT) + ESCALATED (threshold crit, bypasses cooldown); same
  level re-notifies FIRING only after `cooldown_seconds`. FIRING(CRIT): `value <= warn` → RECOVERED; `value <= crit`
  → downgrade to FIRING(WARN) (notify FIRING only if cooldown elapsed); otherwise re-notify after cooldown. Returned
  events fill type, level, value, threshold, duration_seconds and rule_index. Timestamps start at 0 with monotonic
  `now`, so the first firing is not suppressed by cooldown.
- daemon rule values: `cpu`→`cpu_util_pct`, `memory`→`mem_util_pct`, `swap`→`swap_util_pct`, `disk`→max `use_pct` of
  non-stale finite mounts, `io_busy`→`io_busy_pct`, `await`→max finite per-disk `await_ms` falling back to
  `io_await_ms`; rules are evaluated only when their collector group updated in that sample and the value is finite.
  Events write `alert_triggered`/`alert_escalated`/`alert_recovered`; notes are `触发 (FIRING)`/`升级 (ESCALATED)`/
  `恢复 (RECOVERED)` (English: `FIRING`/`ESCALATED`/`RECOVERED`).
- `[alerts] enabled=false` gates rule evaluation, alert sending/polling, pending-alert dispatch and all alert event
  types; the daemon still collects, persists history and schedules the daily report. When enabled, delivery is a single
  in-flight async curl with at most one latest-pending alert queued (bounded; newer replaces older). Success logs and
  writes `alert_sent`; failure logs a short redacted stderr line and writes `alert_send_failed` (never the full
  webhook/secret). Missing/invalid webhook is not a startup precondition: it warns and records send failures.
- Feishu payload/signing (`src/feishu.c/.h`): `feishu_sign` computes
  `Base64(HMAC-SHA256(key=timestamp + "\n" + secret, msg=""))` via libcrypto EVP (Feishu custom-bot protocol;
  NUL-terminated; errors on empty/NULL args or undersized buffer). Timestamps are Unix seconds (Feishu requires
  within 3600 s). Payload is
  `{"msg_type":"text","content":{"text":"<escaped>"}}` with JSON escaping (`\u00XX` for control chars), UTF-8 preserved,
  hostname, localized rule name/level, event/note, value, threshold, duration, readable time and epoch timestamp. With
  a secret, top-level `timestamp` (Unix seconds) and `sign` are added; without a secret neither appears. Helper builders
  cover explicit timestamps and the localized test payload.
- Webhook validation accepts only `https://` (plain `http://` is rejected with a localized error), no whitespace/control chars, and an authority with hostname, dotted
  IPv4 or bracketed IPv6 literal plus optional port 1–65535 (rejects empty host, invalid labels/chars, userinfo `@`,
  bad IPv6/brackets/ports) with localized errors in daemon alerts, `report --send`, and `test-feishu`. Delivery
  `fork`/`execve`s curl (`/usr/bin/curl`, test override `MTRTOOL_CURL_PATH`) with `-q` first (ignore `~/.curlrc`),
  `--silent --show-error --globoff --proto =https --proto-redir =https --max-redirs 0 --max-time <timeout> -X POST
  -H 'Content-Type: application/json' -K - --data-binary @/dev/fd/3 -w '\n%{http_code}'`. The webhook is passed only
  in a curl config on stdin (`url = "..."`, quotes/backslashes escaped), the JSON payload through a dedicated
  inherited pipe fd, and the child receives a minimal allow-listed environment (`PATH`, proxy and CA variables, plus
  test-only fake-curl switches while `MTRTOOL_CURL_PATH` is set); credentials and `HOME` are never inherited. stdout
  (response body + status suffix) and stderr (diagnostics) use separate nonblocking pipes, drained boundedly on
  every poll and after exit; success uses stdout only while stderr is only for redacted failure diagnostics. Child
  fds/signals are reset before exec; default TLS certificate/hostname verification is kept (no `-k`).
- Success requires curl exit 0 **and** a complete valid UTF-8 JSON object on stdout whose **top-level** `code` or
  `StatusCode` member is numeric `0`, **plus HTTP status 2xx**. A complete valid HTTP 4xx status (except 408)
  returned with curl exit 0 is a definite rejection even if the body contains NUL or exceeds the capture/parse cap;
  a missing/truncated status suffix or transport uncertainty remains `unknown`. Rejected: strings (`"0"`), nested
  values (`{"data":{"code":0}}`), malformed JSON,
  invalid UTF-8/unpaired `\u` surrogates, trailing garbage, empty stdout (even if stderr has JSON), stdout larger than
  the 4095-byte capture cap (truncated), stdout containing an embedded NUL, missing/malformed HTTP status, and any
  non-2xx status with a success-shaped body. Timeout sends `SIGKILL` after
  `timeout_seconds + 0.5 s` grace and reaps boundedly. Failure diagnostics use bounded snippets scrubbed of the full
  webhook/secret (`[redacted]`); full webhooks are never printed. `feishu_send_test` is synchronous: localized success
  on stdout/0, or localized redacted error (`error.runtime`) and exit 1.

## 5. Storage layout and binary format

All files live under `[storage] dir` (default `/var/lib/mtrtool`; `MTRTOOL_STORAGE_DIR` overrides). Directories are
created on demand with mode `0700`, files with `0600`:

```text
/var/lib/mtrtool/
├── lock                          # flock(LOCK_EX|LOCK_NB) single-instance daemon lock
├── report.lock                   # flock shared by daemon and manual `report --send`
├── report.receipt                # durable last-delivered report receipt (reconciliation proof)
├── report-state/                 # per-report-date durable records (never cross-day overwritten)
│   └── YYYY-MM-DD                # version=1: date, status, attempt, started_ts, updated_ts, token, prev_*
├── state                         # legacy key=value watermark/cache, backfilled from date records
├── history/
│   ├── host-YYYYMMDD.bin         # host metrics, one record per raw_interval_seconds
│   ├── disk-<dev>-YYYYMMDD.bin   # per physical disk IO
│   ├── mount-<hash>-YYYYMMDD.bin # per mount usage
│   └── svc-<hash>-YYYYMMDD.bin   # per active cgroup service
├── meta/
│   ├── mounts.tsv                # hash <TAB> mount_key <TAB> mount label <TAB> device <TAB> fstype
│   └── services.tsv              # hash <TAB> cgroup relative path <TAB> display name
├── events/events-YYYYMMDD.log    # JSONL event log (30-day default retention)
└── reports/report-YYYYMMDD-HHMM.txt  # plain-text daily report archive (30-day default retention)
```

- Every binary file starts with a 20-byte little-endian header: 8-byte magic (`MTRHOST1`, `MTRDISK1`, `MTRMNT01`,
  `MTRSVC01`), `u32 version=1`, `u32 record_size`, `u32 reserved=0`. Records are explicit little-endian fixed-size
  buffers (no C struct padding/alignment reliance); IEEE-754 doubles are little-endian and unavailable values are
  encoded/decoded as `NAN` (`--` in text/CSV).
- Record layouts: **host 144 B** = `i64 epoch` + 17 doubles (`cpu_pct`, `mem_used_mb`, `mem_total_mb`, `mem_util_pct`,
  `swap_used_mb`, `swap_total_mb`, `swap_util_pct`, `net_public_tx_mbps`, `net_internal_tx_mbps`, `disk_read_kbps`,
  `disk_write_kbps`, `io_await_ms`, `io_svctm_ms`, `io_busy_pct`, `load1`, `load5`, `load15`); **disk 48 B** = epoch +
  5 doubles (`read_kbps`, `write_kbps`, `await_ms`, `svctm_ms`, `busy_pct`); **mount 44 B** = epoch + 4 doubles
  (`used_bytes`, `total_bytes`, `avail_bytes`, `use_pct`) + `u32 flags` (bit 0 = stale; stale records carry NAN numeric
  fields and stay in the timeline); **service 44 B** = epoch + `u32 tasks` + 4 doubles (`cpu_pct`, `memory_bytes`,
  `input_bps`, `output_bps`). Load averages are captured from `/proc/loadavg` in the fast snapshot with that sample's
  publication wall epoch and reused on history retries/misaligned raw ticks (not re-read at write time).
- Only raw samples are persisted; aggregated results/other granularities are never written. Each sample carries a real
  wall-clock epoch captured at collector publication (`fast_wall_epoch` for host/disk, mount completion `wall_epoch`,
  service `wall_epoch`), independent of write-loop time or wall-clock jumps; injected test clocks use the same mapping.
  Host/disk write only when the fast collector publishes a new sample (`snap->fast_timestamp` advances); mounts write
  with each mount's own completion timestamp; services write one record per new services sample (`sample_time`). If
  `raw_interval_seconds` is shorter than a sampling interval, stale values are not duplicated; cross-midnight records
  roll by the real sample timestamp. Host/disk/mount/service series track their own last successfully appended sample
  timestamp so a partial failure never duplicates already-written series on retry while the failed series retries and
  retains the `sampling_gap` baseline. All active services (not just the TUI top-K union) and all active physical disks
  (up to 256 baselines, independent of the 16-disk detail cap) are persisted; full paths (up to 4096 bytes) are used in
  meta and identity hashes.
- Storage size estimate at 5 s: host ≈ 2,488,340 B/day (≈ 2.37 MiB), each disk ≈ 829,460 B/day (≈ 0.79 MiB), each mount
  ≈ 760,340 B/day (≈ 0.73 MiB), each active service ≈ 760,340 B/day (≈ 0.73 MiB).
- Files roll over by **local date** (`YYYYMMDD` from the record epoch via `localtime_r`). Writes use `O_APPEND`/
  `O_CREAT`, write the header first for a new date file, write each record with one `write()` (no per-record fsync; OS
  page cache). Before appending, the writer takes `flock(LOCK_EX)` with the bounded 200 ms wait on the history file, validates the header, and
  `ftruncate()`s a partial trailing record back to the last complete boundary. If a new (previously 0-byte) file's
  header write fails partially (short write/ENOSPC), the writer keeps the lock and best-effort truncates the file back
  to 0 so a later same-day retry can succeed; a pre-existing non-empty file shorter than its header stays corrupt and
  is never overwritten. Event appends and report archive writes call `fsync()`. Reads ignore a trailing
  incomplete record and skip files with wrong magic/version/record_size (counted as corrupt/skipped); missing files mean
  no data. Out-of-order epochs (wall-clock rollback) append to their own local-date file and never overwrite bytes; reads
  filter/aggregate by epoch.
- Mount/service hashes use stable **FNV-1a 64-bit** (offset basis 14695981039346656037, prime 1099511628211), formatted
  as 16 lowercase hex chars. Mount hash input is the full unescaped `mount_key`; service hash input is the cgroup v2
  path relative to the cgroup root (e.g. `system.slice/foo.service`), never a truncated buffer. Meta TSV fields escape
  `\\`, `\t`, `\n`, `\r`; upserts deduplicate by hash and update atomically (temp file + rename). Service meta upserts
  stream `services.tsv` in two bounded-memory passes with a hash index for only submitted rows, rewriting only when a
  row is new/changed; unchanged ticks do not rewrite, and the daemon submits only new/changed identities from a bounded
  cache via compact views in bounded batches (<=256 items/<=256 KiB each; `storage_meta_upsert_services_view()`).
  Series enumeration uses a compact open-addressing hash set sized by distinct names; report service enumeration
  streams directly into a bounded top-5 + total count without copying all service hashes. `storage_state_load()` checks
  persisted `last_report_date`/`pending_report_date` as real calendar dates; invalid/corrupt watermarks are treated as
  unsent so reconciliation can repair them. The daemon prunes its per-service timestamp map to the active set each
  services tick and compacts meta cache slots on disappearance while preserving probe chains.
- Path safety: subdirectories (`history/`, `meta/`, `events/`, `reports/`) must be real directories; creation/
  validation uses `lstat`/`openat(O_NOFOLLOW|O_DIRECTORY)`/`fstat` and rejects symlinks. Cleanup enumerates opened
  directory fds with `fdopendir()` and deletes only with `unlinkat()` relative to the validated dirfd; the validated
  `meta/` dirfd stays open across reference scanning and atomic metadata replacement so swapping `meta/` for a symlink
  mid-cleanup cannot write outside the storage root. All append/read paths use validated dirfds and regular-file checks:
  history/event appends open with `openat(O_NOFOLLOW|O_DIRECTORY)` then `openat(O_NOFOLLOW|O_NONBLOCK)`, verify regular
  file via `fstat` (regular, single link, owner euid, `mode & 0022 == 0`), then bounded `flock(LOCK_EX)`/repair/write on that fd; flock failure or timeout aborts before tail inspection/repair and returns `STORAGE_ERR_LOCKED` (or I/O error) without touching data.
  State/history/events/meta reads open with `O_NOFOLLOW|O_NONBLOCK` and require a regular file before reading, rejecting
  FIFOs/symlinks without blocking. State/meta/archive/receipt updates use exclusive dirfd temp names
  (`openat(O_CREAT|O_EXCL|O_NOFOLLOW, 0600)`; collision retries a new unique name), `fsync`, `renameat`, and directory
  fsync, replacing a final symlink entry without following its target. The storage root is normalized and walked
  component-by-component from `/` with `openat(O_DIRECTORY|O_NOFOLLOW)`; `mkdirat` runs on the validated parent dirfd
  and its parent directory is fsynced after creation. `storage_ensure_dirs()` re-fsyncs the storage root on every
  persistence/retry path (even when root/subdirs already exist) so created/replaced child entries are durable; a
  root fsync failure returns `STORAGE_ERR_IO` and aborts the write without sending.
  Lock acquisition registers the validated root dirfd + dev/ino in an active-root binding tied to lock lifetime
  (refcounted across locks, never evicted); later root opens revalidate the no-symlink walk and dev/ino identity and use
  a dup of the pinned fd (fork children revalidate/compare identity). Replacing an ancestor with a symlink or another
  real directory makes storage operations fail with I/O errors rather than redirecting; startup through a symlinked
  ancestor fails without touching the target. Lock files (`lock`, `report.lock`) are opened relative to the validated
  root with `O_NOFOLLOW`, must be regular files without hard-link aliases before PID truncation/write.
- Event JSONL lines: `{"ts":<epoch integer>,"time":"<local ISO-8601 with numeric offset, e.g. 2026-12-22T12:00:00+08:00>","type":"...","level":"info|warn|error","message":"..."}`
  plus optional `rule`,
  `alert_level`, `value`, `threshold`, `duration_seconds`, `gap_seconds`, `delta_seconds`, `reason`, `report_date`,
  and cleanup counts. Types include `daemon_start`, `daemon_stop`, `alert_triggered`, `alert_escalated`,
  `alert_recovered`, `alert_sent`, `alert_send_failed`, `report_sent`, `report_failed`, `report_skipped`,
  `sampling_gap`, `clock_jump`, `storage_error`, `cleanup`. `report_sent` carries explicit `report_date` (report local
  date) while `ts`/`time` are delivery completion time, so a report started before midnight stays reconciled to its
  starting date. Invalid UTF-8/truncated multibyte strings are replaced with U+FFFD. Event log appends serialize on
  bounded `flock(LOCK_EX)` (200 ms; timeout/interrupt skips the append/returns `STORAGE_ERR_LOCKED` without repair),
  repair a partial trailing line to the last newline before appending, flush/fsync, and readers skip
  an unterminated trailing fragment. `report_sent` reconciliation requires a complete top-level JSON object with strict
  token/value parsing (no trailing garbage or duplicate required keys), string `type`/`time`/`level`/`message`,
  non-negative integer `ts`, and a calendar-valid `report_date` when present; malformed, embedded-NUL, wrong-type or
  invalid-date lines are rejected. Since 0.5.8 readers use the bounded streaming line reader (drain overlong
  lines without retaining them); lines containing embedded NUL bytes, overlong lines or anything other than one
  complete valid JSON object (trailing
  whitespace allowed) are skipped and counted in `lines_rejected`; malformed alert/`sampling_gap` lines therefore
  cannot pollute report counts. Reconciliation continues reading later date files
  after an unreadable one and returns an incomplete scan explicitly; newer complete proof is still used, a
  `storage_error` is recorded, and with no proof an incomplete scan conservatively withholds sending (300 s cooldown).
- Retention compares local calendar dates with the current wall-clock local date: cleanup strictly matches
  `host-YYYYMMDD.bin`, `disk-<valid-dev>-YYYYMMDD.bin`, `mount-<hash16>-YYYYMMDD.bin`, `svc-<hash16>-YYYYMMDD.bin`,
  `events-YYYYMMDD.log`, and `report-YYYYMMDD-HHMM.txt` (valid HH/MM) and ignores unrelated dated files. A matched file
  is deleted when `(today - file_date) > retention_days` and kept when `<= retention_days` (N=7 keeps a 7-day-old file
  and deletes an 8-day-old one; future-dated files are kept). Defaults: raw history 7 days, events 30 days, reports 30
  days; configurable 1–3650. Cleanup runs at daemon startup and hourly and writes counts to a `cleanup` event. Meta
  pruning removes entries no longer referenced by any remaining history file and is skipped with an error if the
  history reference scan is incomplete or `meta/` is not a real directory. `storage_list_series` enumerates distinct
  names via compact open-addressing set before sorting.
- Locks: `<dir>/lock` is opened `O_RDWR|O_CREAT|O_CLOEXEC` (0600) and held with `flock(LOCK_EX|LOCK_NB)` for the
  daemon lifetime; a second daemon prints a localized lock-held error and exits 1; the lock file is not unlinked on
  release. `<dir>/report.lock` serializes daemon async attempts and manual `mtrtool report --send`: the parent process
  of the attempt (daemon main loop/CLI) acquires it before starting prep (bounded try; manual CLI waits up to 5 s),
  writes its PID, keeps the locked fd and the validated active-root pinned root dirfd until the date record reaches a
  definite terminal state (delivered/unknown/failed durable proof or explicit durable failure), and releases both on
  every failure/timeout/cancel/shutdown path (kernel closes the lock fd on parent death). Prep/finalize children
  inherit only a pinned-root dup and close the parent lock fd; no SCM_RIGHTS lock/root fd handoff exists. Report
  helpers ignore terminal signals and are parent-supervised; state is re-read under the parent-held lock.
  `storage.enabled=false` creates no directories/locks/events.

## 6. Daemon behavior and events

- Syntax: `mtrtool daemon [--config <path>] [--lang zh|en]`; `mtrtool watch` runs the same loop (compatibility alias).
  No TTY/curses required. `SIGINT`/`SIGTERM`/`SIGHUP` stop gracefully (cancel/SIGKILL/reap in-flight curl and collector
  helpers, write `daemon_stop`, release lock, exit 0); `SIGPIPE` is ignored.
- Startup: load config → if `storage.enabled`, ensure directories exist/writable (failure: localized error, exit 1) and
  acquire `flock(LOCK_EX|LOCK_NB)` (held: localized error, exit 1) → create collectors and alert rule states → write
  `daemon_start` synchronously (failure: localized error, release lock, exit 1) → event loop. Missing/invalid webhook or
  all rules disabled are not startup preconditions (they warn/record send failures or run collection/history only).
  Startup stderr line: `mtrtool daemon started: host=... rules=N storage=<dir|disabled> (...)`.
- Event loop wakes at the earliest of collector due time, history write tick, report check, and at most 0.5 s; it polls
  async GPU/mount-probe work and the shared single in-flight Feishu job (50 ms wake while async work is active).
  History writes are scheduled on the **monotonic clock** every `raw_interval_seconds` (first write immediately after
  the first collection). Only new samples append with their real sample timestamps; stale snapshots are not rewritten
  when raw ticks are faster than sampling. Each tick writes one host record (including loads and NAN for unavailable
  fields), every available disk record, every mount record (stale = NAN + stale flag), and every active service record,
  and upserts mount/service meta. Disappearing mounts/services simply stop producing records; new ones appear in meta;
  no backfill while the daemon is not running.
- Runtime events (alert/report/storage/cleanup/clock/sampling) use a bounded in-memory queue (64 entries; oldest
  dropped and counted when full) drained by a short-lived child worker, so an occupied event-log flock or EINTR retry
  never blocks sampling or SIGTERM; shutdown attempts a bounded drain, kills/reaps a blocked worker, and records
  dropped counts on stderr. Storage errors write `storage_error` events rate-limited to once per 60 s and the daemon
  keeps running.
- Sampling gap detection: if the monotonic interval since the last **successful healthy** history write/tick exceeds
  `raw_interval_seconds * 2.5`, write `sampling_gap` with `gap_seconds`. A failed history write does not advance the
  baseline, so the next successful write reports the full gap; ticks with no new sample due count as healthy and check
  the same gap before advancing the baseline (so stalls ending before the next sample are still reported once). Clock
  jump detection: wall-clock and monotonic deltas disagree by more than 5 s (or the local date goes backwards) →
  `clock_jump` with `delta_seconds` when available; append-only per-date files avoid overwriting history.

## 7. Daily report scheduling and report-state state machine

- The daemon runs the daily report at local `daily_time` (default 10:00) once per local date, with catch-up on a
  later same-day start. Manual `report --send` bypasses only the `daily_time` check, never delivery/unknown/failed
  record state. `report.enabled=false` skips the daemon schedule; `storage.enabled=false` warns/skips (no 24 h data).
- Authoritative durable state is **keyed by report date** in `<dir>/report-state/YYYY-MM-DD`. Canonical `version=1`
  record fields: `date`, `status=intent|unknown|failed|delivered`, `attempt`, `started_ts`, `updated_ts`, `token`, and
  `prev_attempt`/`prev_started_ts`/`prev_updated_ts` for restoring prior failed metadata on pre-send cancellation.
  Every write is a full-byte temp-file write + file `fsync` + `renameat` + strict directory `fsync` (errors such as
  `EINVAL`/`EROFS`/`EBADF` are never ignored); a failed write refuses to start curl and records an error. Parsing is
  strict: exact canonical field order, canonical decimal integers (single `0` accepted, leading zeros such as `01`
  rejected), no duplicate/unknown fields, final newline required, and truncated/trailing-garbage/embedded-NUL
  records rejected and treated conservatively as corrupt/unreadable (daemon/manual send refused with a localized
  manual-repair hint naming the actual corrupt `report-state` entry/entries; never overwritten/deleted automatically).
- Status semantics:
  - **intent**: pre-send intent written after report archive and before Feishu/curl; carries per-attempt `token` and
    prior `prev_*` metadata. **unknown** records an ambiguous canceled in-flight send or any outcome whose delivery
    cannot be proven or disproven (curl timeout, signal/cancel, interrupted transfer, empty/truncated/missing-status/
    malformed/unparseable response). Both mean that report date is never auto-resent and never manually resent by
    `report --send` across restarts, clock rollbacks or day changes; daemon suppression is keyed to that report date
    with monotonic pacing so clock rollback does not suppress other dates. Manual requests remain usable per date.
  - **failed**: explicit/confirmed not-delivered failures (validation/launch failure, connection/URL/TLS setup
    failure, explicit HTTP 4xx rejection except 408, or complete JSON with numeric non-zero `code`/`StatusCode`) store
    per-date attempt count and `updated_ts` = failure completion time (not attempt/prep start; manual sync failure
    uses bounded monotonic send duration; shutdown fallback preserves the captured completion time). Enforces
    5-minute (300 s) backoff and max 3 attempts per report date independently; clock rollback still obeys elapsed
    backoff/remaining attempts.
  - **delivered**: durable delivery proof independent of the legacy state watermark; old date records are retained and
    never overwritten/deleted by another date's send/failure, so D+1 writes only D+1 and a clock rollback to D still
    sees D's record. Reconciliation backfills the state watermark from delivered records.
- Delivery flow: report text is archived to `reports/report-YYYYMMDD-HHMM.txt` (0600, fsynced atomic rename) before the
  intent record and before contacting Feishu. Success finalization writes the strict delivered record first, then
  best-effort legacy `report.receipt`/state watermark (`state` fields `last_report_date`, `pending_report_date`,
  `report_fail_count`, `report_last_attempt_epoch`), publishes the durable result to the parent, and only then
  attempts the diagnostic `report_sent` event append in the detached finalizer child (0.5.10/0.5.11: all report event
  appends run in short-lived bounded helper children / the bounded async event queue, so a slow event fsync cannot
  block the daemon main loop, the finalizer, or an independent CLI report); failure finalization writes
  the strict failed record with completion timestamp before legacy state/`report_failed` event. A held event lock
  therefore never delays `report.lock` release or the next day's report; the child is reaped by maintenance/cancel
  and may be killed on shutdown without losing durable proof (stage-4 ack is sent only after directory `fsync`).
  If the date-record store is unavailable until the
  bounded shutdown retry budget expires, shutdown exits 1 leaving the last durable intent/unknown/failed/delivered
  record rather than relying on memory; recovery restart/manual refuses resend with localized hints. Delivery
  succeeded but legacy watermark save failed: report printed as delivered-state-failed and exit 1; later
  reconciliation repairs state and still refuses resend.
- Cancellation: preparation-phase cancel before curl (phase PREP receives SIGTERM/SIGINT) kills the prep child,
  loops until it is reaped, and rolls back only this attempt's matching-token intent under the parent-held
  `report.lock`/pinned root (removing it or restoring previous failed/backoff metadata without consuming an attempt);
  it then releases the lock/active-root reference and does not block same-day restart/manual catch-up. There is no
  lock-fd handoff for a kill gap to lose. In-flight send cancellation with no captured response
  records `unknown` (never `failed`, never removed), so it cannot be auto-retried; completed definite failures are
  `failed`, completed uncertain failures are `unknown`. Shutdown finalization runs only in the async finalize worker:
  it sends a stage-4 durability ack after the date record's directory `fsync`; the parent accepts only that ack or
  the full proof/done result (never a merely visible renamed record) and waits within a bounded ~3 s budget. If the
  finalizer cannot be launched (or dies), no synchronous parent persistence fallback runs: shutdown returns
  `STORAGE_ERR_IO`, exits 1 and leaves the durable intent/evidence on disk (~100 ms bounded launch retry). All
  cancel/failure paths free the finalizer allocation and its fds. 0.5.10: a date-record read returning
  `REPORT_REC_IO` is retried within the finalizer's ~2 s budget (never acknowledged as stage-4 persistence); after
  exhaustion (or deterministic `REPORT_REC_CORRUPT`) the finalizer sends `durable_failure`, preserves the on-disk
  evidence/intent and shutdown returns `STORAGE_ERR_IO` instead of reporting success.
- Scheduling is a cheap local cache/time check in the sampling loop: before `daily_time`/while cached state says not
  due, `report_async_begin()` performs no storage I/O (no `report.lock` open/PID write, no state load/merge, no
  receipt/event/date-record scan). Once locally due, the parent acquires `report.lock` (bounded non-blocking try) and
  the pinned validated root dirfd, launches an async preparation child carrying only the pinned root dirfd (no lock
  fd; prep has a 5 s runtime budget), which loads/merges state, reconciles receipt/events/date records, decides
  due-ness, generates/archives the report and writes the strict intent record; the parent then sends. Startup
  reconciliation and background state repair also run in children. Preparation/background/finalize children close
  inherited locks/unneeded fds and bind to the parent via `PR_SET_PDEATHSIG` + parent-PID check. The single in-flight
  Feishu curl job is owned by its starter: an alert curl may run while report preparation waits for Feishu
  availability; transient `busy` never consumes an attempt. The send phase is asynchronous; all completion outcomes
  transition the date record in the async finalize worker (no synchronous parent persistence fallback; shutdown uses
  the same bounded worker) while the parent retains `report.lock`/pinned root and polls non-blocking
  read/`waitpid(WNOHANG)`; prep timeout finalization also runs in that bounded child (`PREP_CANCELLED` restores the
  matching-token intent without parent disk I/O). The shutdown/cancel path polls an already-completed-but-unpolled
  send first and uses current wall time as completion timestamp at that detection point (keeping `report_date` as the
  scheduled date for cross-midnight placement); fallback finalization of an already captured outcome keeps that
  earlier completion timestamp. Diagnostic terminal events use the bounded async queue (8 slots, 250 ms runtime
  deadline, pre-fork capacity check with drop counter/warning, SIGKILL + PID retention until reaped, non-zero helper
  exit reported). `daemon_stop` is written by a bounded child. No-data 24 h skips write `report_skipped`, leave
  record/state untouched, and report exit 1.
- Manual `report --send`: takes `report.lock`, re-reads state fresh, reconciles receipt/events and date records,
  refuses same-date resend/intent/unknown/failed backoff/cap with localized errors (exit 1), archives then sends via
  Feishu, records durable proof, and prints localized success (exit 0) or redacted failure (exit 1). Manual send
  ignores `report.enabled` (explicit user request), and a definite failure records retry state for the daemon using
  failure completion time; uncertain failures record `unknown`. The daemon daily report and `report` share
  `report_generate()`.
- **Manual operator handling (daemon and `report --send` hints):** verify Feishu first. If the report was
  **delivered**, do NOT delete `<dir>/report-state/YYYY-MM-DD` — keep the record; only with the daemon stopped and no
  concurrent send may the delivered watermark be persisted. If confirmed **not delivered**, ensure no concurrent send
  and then manually remove that date record to allow a retry. Corrupt/unreadable records use the same conservative
  branch with inspect/repair instructions. Legacy `state` fields, `report.receipt`, and `report_sent` events remain for
  compatibility and are reconciled into date records (delivered proof backfills the proven dates, including prior
  dates). An earlier intermediate `report.pending` single-slot format (development round 8, version a5e9326) is
  migrated by the decision path: `attempt`/`delivered` become `unknown`/`delivered` records, `failed` becomes a
  `failed` record, malformed content conservatively blocks today as `unknown`; manual per-date recovery remains.
- Mount comparison requires full current/previous 24 h windows and internally checks coverage against the **effective
  persisted mount cadence** `max(raw_interval_seconds, disk_usage_seconds)`: probes may run every `disk_usage_seconds`,
  but history persists at most one mount row per raw tick. Expected samples (~90% of expected), bounded max gaps (≤3×
  cadence), and coverage near both window edges are required for both windows; sparse/large-gap windows produce "no
  comparison".
- Historical review limitations in this state machine (round-10 4 P1 / 6 P2 / 2 P3 and report-related older P2/P3)
  were fixed in v0.5.4; the remaining non-report items (export root race, event JSON trailing garbage, daemon sampling
  gap, large service meta batch) were fixed in v0.5.5; follow-ups are tracked in [`known-issues.md`](known-issues.md).

## 8. `mtrtool export` semantics

```text
mtrtool export [--config <path>] [--lang zh|en] --range 1h|24h|7d \
  [--from <epoch|'YYYY-MM-DD HH:MM:SS'>] [--to <epoch|'YYYY-MM-DD HH:MM:SS'>] \
  --type host|disk|mount|service [--name <dev|mount_key|hash|cgroup_path>] --out <file.csv>
```

- Ranges: `--range` alone uses current time as end and `end - range` as start; `--from`/`--to` override bounds and
  accept non-negative epoch seconds or local `YYYY-MM-DD HH:MM:SS`/`YYYY-MM-DDTHH:MM:SS`. Providing one bound without
  `--range`, an invalid bound, or `start >= end` is a usage error. Export writes **raw stored records** in
  `[start, end]` (not aggregated rows).
- Types and CSV headers (ASCII; local `time` column `YYYY-MM-DD HH:MM:SS`; non-finite numbers `--`):
  - `host`: `epoch,time,cpu_pct,mem_used_mb,mem_total_mb,mem_util_pct,swap_used_mb,swap_total_mb,swap_util_pct,`
    `net_public_tx_mbps,net_internal_tx_mbps,disk_read_kbps,disk_write_kbps,io_await_ms,io_svctm_ms,io_busy_pct,`
    `load1,load5,load15`
  - `disk`: `epoch,time,disk,read_kbps,write_kbps,await_ms,svctm_ms,busy_pct`
  - `mount`: `epoch,time,hash,key,mount,used_bytes,total_bytes,avail_bytes,use_pct,stale` (`stale` is `1`/`0`)
  - `service`: `epoch,time,hash,path,name,tasks,cpu_pct,memory_bytes,input_bps,output_bps`
- `--name`: disk device name (e.g. `vda`); mount `mount_key` (FNV-1a 64 hashed) or 16-hex hash; service full cgroup
  relative path (up to 4095 bytes, matching persistence/meta) or 16-hex hash; `--name` with `host` is rejected. With no
  `--name`, all series of the type are exported into the single `--out` CSV in ascending series-name order, with the
  identifying columns on every row. Missing meta falls back to the supplied hash/key.
- CSV text fields are display-sanitized (no C0/C1 controls, ESC, CR/LF/tab or bidi marks) and dangerous
  spreadsheet formula prefixes (`=`, `+`, `-`, `@`, including after leading whitespace) are neutralized with a
  leading `'`; comma/quote RFC4180 quoting is preserved and numeric columns are unchanged. Numeric formatting is
  locale-independent (`.` even under comma-decimal locales). Export opens and
  holds a validated storage root dirfd (`storage_open_root()`) and the actual output parent dirfd before alias
  validation, checks aliases without converting either fd back to a path string (the same rootfd is used for all
  series/meta reads and history reads via `storage_*_at()`), rechecks root path identity before temp creation and
  commit, and fails safely if the root was replaced. It compares the held parent's `fstat` dev/ino against the storage root and a dirfd traversal
  (`openat(..., O_NOFOLLOW)`) of every directory in the storage tree, validates the destination entry via
  `fstatat(pfd, basename, ..., AT_SYMLINK_NOFOLLOW)` (and its dereferenced target via `O_PATH`+`fstat`) against regular
  files/directories/storage symlink targets/inodes, creates a private `0600` temp file relative to the held dirfd with
  `openat(O_CREAT|O_EXCL|O_NOFOLLOW)` (respecting umask, never widening permissions), commits with `renameat` relative
  to the same dirfd, and cleans up with `unlinkat`. Read/write/open failure preserves any existing output file, and
  directory-identity swaps or parent-path changes after open/check cannot redirect temp/rename into storage or replace
  internal entries. An `--out` path aliasing a history storage entry is rejected with exit 1 without touching it:
  direct/relative paths, symlinks/realpath targets, hard links, a history entry that is itself a symlink (entry
  protected) and the dereferenced target of such a symlink.
- Missing series/data performs no rename and creates/touches no output file (existing CSV preserved); it prints a
  localized notice to stderr and exits **1** (`HISTORY_EXPORT_NO_DATA`, distinct from I/O error). Exit codes: `0`
  success with at least one data row (corrupt files skipped and reported on stderr); `1` runtime error (config load,
  output alias/open/write failure, read I/O) or no data; `2` usage error (bad range/time/type/name, missing `--out`,
  option used with wrong command). Errors are localized on stderr.
- History library API (`storage.c/.h`, `history.c/.h`): streaming range reads only open local-date files intersecting
  `[start,end]` (no out-of-range files); aggregation uses epoch-aligned buckets `bucket_start = floor(epoch / B) * B`
  for `1h→10s`, `24h→60s` (1m), `7d→300s` (5m), or custom `start/end/B`, emitting per-bucket `record_count` and
  per-metric `avg/min/max/count`; missing buckets stay gaps (`record_count=0`, `avg/min/max=NAN`, `count=0`) and never
  fabricate zeros.

## 9. `mtrtool report` generation and Feishu output

- `mtrtool report [--config <path>] [--lang zh|en]` computes the past 24 h report from storage and prints it to stdout
  only: no archive, no state change, no event; missing data or disabled storage prints a localized error and exits 1.
  `mtrtool report --send` archives and sends it via the state machine in §7.
- Window: `[now - 24 h, now]` inclusive. If the earliest host record in the window is more than 2 effective host
  sampling intervals after the requested start, the report uses the actual range and prints a "less than 24 h of data"
  note. Effective host sampling interval = `max(raw_interval_seconds, interval_seconds)` (fast samples are persisted at
  most once per fast collector interval); expected records = `floor((now - effective_start) / effective_interval) + 1`.
  Sampling coverage = actual/expected; sampling gap count comes from `sampling_gap` events in the window.
- Report sections (plain text, zh/en per language, `--`/"no data" for unavailable/empty items): title, host, local
  timestamp, window, load/uptime (`/proc/loadavg` values stored in host records; uptime from `/proc/uptime`), CPU
  avg/peak, memory avg/peak (MB/% with total), Swap avg/peak, per-mount current use% (used/total bytes), 24 h peak
  use%, and change vs the previous 24 h peak in percentage points ("no comparison" when the current window is less
  than 24 h or current/previous windows lack sufficient coverage near both boundaries; a single previous sample or
  partial window never produces a comparison; stale marker shown), disk IO read/write avg/peak, await peak, busy peak,
  public/internal TX avg/peak Mbps, top 5 services by 24 h memory peak (name, memory peak, CPU peak; generated by
  streaming series directly into a bounded top-5 + total count, resolving meta names for only the selected top ≤5 via
  streaming `services.tsv` lookup), alert summary counts from event logs (triggered/escalated/recovered/send failed),
  and sampling integrity (records/expected/coverage/gaps).
- Missing webhook or invalid URL produces a localized redacted error/event (daemon keeps running with bounded retries;
  CLI exits 1). Archive text is written before sending (`reports/report-YYYYMMDD-HHMM.txt`, 0600, fsynced).
- `report --send` reconciles receipt/event proof and date records before sending, refuses intent/unknown and failed
  backoff/cap with localized errors (exit 1), and reports delivered-but-watermark-save-failed with exit 1 while still
  preventing duplicate sends.

## 10. Measured resources and constraints

Measured on the development host (2 vCPU / 3.6 GiB Ubuntu 24.04), 20 s daemon run with 1 s sampling, 5 s raw history
interval, fake curl, 38-service cgroup fixture, and one memory alert fired/sent:

- RSS 8,932 kB (VmHWM 8,932 kB); CPU 4 jiffies = 0.04 s over the 18.03 s measurement window (~0.22% of one core;
  ~0.20% over the full 20 s run); release binary at the time of this run was 305,432 bytes (~298 KiB, `-Os` +
  stripped `-Wl,-s`; 0.5.5 was 334,240 B, 0.5.6 was 346,528 B, 0.5.7/0.5.8 keep 346,528 B with DT_RELR/hardening, 0.5.9 is 330,144 B with release-only LTO, 0.5.10 is 334,240 B and 0.5.11 is 334,240 B); no residual curl
  child after exit. Targets: RSS < 15 MB, CPU < 0.5% single core, binary < 350 KB.
- The 20 s run wrote 13,813 bytes under `storage/`: history 10,316 bytes (host 740 B = 5 records at 5 s, one disk 260 B,
  one mount 196 B, 38 service files × 240 B), meta 2,696 bytes (1 mount row 36 B + 38 service rows 2,660 B), events 797
  bytes (5 valid JSONL lines), reports 0 (report disabled), plus the small `lock` and `report.lock` files. Normal/
  report-disabled paths leave no `report-state/` directory; it appears only after a report attempt.
- Maintainer-host verification (read-only checks through 2026-12-28) covered systemd service operation (host still on
  0.4.0 old unit), daily Feishu report delivery (12-26 rate-limit and 12-28 `code=19006 internal error` failures with
  10:05 retries succeeding; `reports/report-20261228-1005.txt` archived), and 12-27 real CPU CRIT + RECOVERED alert
  delivery. The new 0.5.3+ hardened unit/sandbox, a real 7-day retention run (due around 12-30), real GPU hardware,
  and real host clock jump/midnight rollover still need maintainer validation; details and follow-ups are in
  [`known-issues.md`](known-issues.md) and [`testing.md`](testing.md).

### v0.4b TUI measurements

Measured on the same development host with the release `./mtrtool` built by `make` (stripped `-Os`), PTY at 80×24,
seeded fixture storage with 120,961 host records across 8 local-date files (17,418,384 bytes of host records plus
7-day `vda` disk history, 23 MB total), real host collectors and a 20 s steady-state run per configuration:

- Worst case, System page at 7d (5 s full-window history reload + 1 s live sampling + per-second redraw of five charts):
  RSS 10,184–10,340 kB (VmHWM equal; target < 15 MB), CPU 17–21 jiffies = 0.17–0.21 s over 20.0 s = **0.85–1.05% of
  one core** (repeated runs; occasionally just above the 1% target because the 7d host reload costs ~22–28 ms every 5 s
  plus ~6 ms/s of chart building/drawing over 2,017 buckets). Default 1h range on the same page: RSS 9,344–9,412 kB,
  CPU 6–8 jiffies = **0.30–0.40%**; Services page at 7d: RSS 10,212–10,328 kB, CPU 4–5 jiffies = **0.20–0.25%**.
- History load timings (best of 5, clock monotonic across repeated runs): 1h host aggregation 0.46–0.50 ms (361
  buckets), 24h 3.7–4.6 ms (1,441 buckets), 7d 22–28 ms (2,017 buckets), 7d per-disk (`vda`) 8.1–10.1 ms. Loading is
  synchronous before the next frame, so a range switch to 7d adds roughly the 22–28 ms load plus redraw; 1h/24h
  switches are sub-5 ms.
- No residual child processes or zombies after `q`/exit; while running, the short-lived mount-probe helpers are visible
  as transient children/zombies until reaped on the 50 ms async poll (at most one per mount, bounded slots). Release
  binary 342,360 bytes at the 0.4b measurement (0.5.4 was 354,648 B, over the 350 KB target; 0.5.5 was 334,240 B
  with DT_RELR; 0.5.6/0.5.7/0.5.8 is 346,528 B, 0.5.9 is 330,144 B, 0.5.10 is 334,240 B and 0.5.11 is 334,240 B, under target), links only libncursesw/libtinfo/libcrypto/libm/libc.
