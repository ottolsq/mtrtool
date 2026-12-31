# mtrtool 已知问题与技术债

- 记录日期：2026-12-30（0.5.11 第十批 日报状态机简化锁交接/有界终态重设计 + 0.5.10 终审发现修复更新）
- 适用版本：0.5.11（分支 `ottolsq/mtrtool-rereview-fixes`，基于 `main` `02f9f3bbe00af8bd7b7c6fa4cf267ce9ce142b22`，0.5.7 PR #15 已合并）
- 来源：v0.4a 审查遗留取自 `/home/ubuntu/.orca/bots/bot-architect/memory/mtrtool-v0.4a-unresolved-review.md`
  （本地审查记录，未入库）；部署/运行观察与真实验证状态来自 2026-12-28 对当前维护者主机的只读核对（含 12-27 真实告警投递与 12-28 日报失败重试成功）；其余缺口来自代码/文档盘点与路线图取舍。
- 状态说明：本文按“已确认代码缺陷 / 运行观察 / 未验证项 / 功能与架构 backlog / 工程流程债 / PR #11 已修复项 / 0.5.4 日报状态机修复项 / 0.5.5 剩余 P2 与体积/文档护栏修复项 / 0.5.6 性能优化与文档验证项 / 0.5.7 模块结构重构项 / 0.5.8 0.5.7 复审批次 / 0.5.9 0.5.8 复审批次 / 0.5.10 0.5.9 复审批次 / 0.5.11 第十批重设计与终审修复”分区，并标注日期、适用版本与来源/状态；0.5.2/0.5.3（PR #11）见第 7 节，0.5.4 第三批见第 8 节，0.5.5 第四批见第 9 节，0.5.6 第五批见第 10 节，0.5.7 第六批见第 11 节，0.5.8 第七批见第 12 节，0.5.9 第八批见第 13 节，0.5.10 第九批见第 14 节，0.5.11 第十批见第 15 节；第 1/2 节对应条目已标注已修复/缓解状态，未标注条目仍未解决。
- 变更范围：PR #10 为纯文档整理（0.5.1）；PR #11（0.5.2/0.5.3）更新代码、测试、systemd unit 与文档并合并本文件；0.5.4 第三批修复 `src/report.c` 日报状态机、相关 report 边界与测试并更新文档；0.5.5 第四批修复剩余 4 个旧 P2、二进制体积（DT_RELR/hardening）、新增 `make check-docs` 与最小 GitHub Actions CI，并在首次远端 CI 暴露 report 子进程 fd 0 问题后修复并更新文档；0.5.6 第五批实施安全性能优化（磁盘拓扑缓存、cgroup 缓冲复用、TUI 无变化不复制/不重绘、异步结果按变化发布、7d 历史增量缓存、导出元数据索引），并按 2026-12-28 真实验证事实更新文档；0.5.7 第六批纯结构重构按职责拆分 `report.c`/`storage.c`/`collectors.c`/`daemon.c`/`ui.c`，不改变任何对外行为、格式、文案、TUI 输出或状态机语义，并更新 `docs/implementation.md`/`docs/testing.md`/本文件；0.5.8 第七批修复 0.5.7 只读复审（GPT 报告）确认的 2 个 P1 + 3 个 P2 + 3 个 P3（日报不确定投递、prep 无锁写入、关停持久化/预算/finalize 泄漏、恒定 GPU 曲线、关闭 stdio 的 curl 通道、有界流式读取与导出元数据索引/回退、自定义 storage dir 文档、Makefile 测试 main.d），同步文档与版本号；0.5.9 第八批修复 0.5.8 只读复审（GPT 报告）确认的 1 个 P1 + 1 个 P2 + 1 个 P3（active-root 身份随 lock fd 交接、正常 finalizer 持久化/启动/子进程死亡有界终态、stage-4 后关停退出条件）并统一失败分类契约与文档残余风险表述；0.5.10 第九批修复 0.5.9 只读复审（GPT 报告）确认的 1 个 P1 + 2 个 P2 + 1 个 P3（`SCM_RIGHTS` 部分接收泄漏 `report.lock`、终态诊断同步事件 I/O 卡主循环、日期记录读错被当持久化完成、HTTP 4xx 与响应体校验优先级），并按复审报告使 `make check-docs` 不依赖编译器探测（未能本地复现其 core dump，见第 14 节）；0.5.11 第十批按维护者方案 ②实施 `report_async` 状态机小范围重设计（父进程全程持有 `report.lock` 与 pinned root、取消 SCM_RIGHTS lock/root fd 交接、有界终态与异步诊断事件队列、HTTP 状态/响应体解耦、失败分支 pinned state）并修复 0.5.10 终审发现，同步测试与文档；0.5.8/0.5.9/0.5.10/0.5.11 各批均不做 GPT/codex 审查；`docs/architecture*.md` 保持逐字未改；版本号 0.5.11。
- 安全说明：文档中不包含任何真实 webhook 或 secret；测试仅使用 fake curl、fixture 与注入时钟。

## 总览

| 分类 | 条目概况 | 性质 | 建议优先级 |
|---|---|---|---|
| 1. v0.4a 审查遗留 | 0.5.4 修复 4 个 P1、10 个 report/测试相关 P2 与 5 个 P3；0.5.5 修复剩余 4 个旧 P2（#3/#4/#7/#8；任务条目 #3/#4/#6/#7）；0.5.7 只读复审另发现 2 个 P1 + 3 个 P2 + 3 个 P3，已在 0.5.8 修复（见第 12 节）；0.5.8 只读复审另确认 1 个 P1 + 1 个 P2 + 1 个 P3，已在 0.5.9 修复（见第 13 节）；0.5.9 只读复审另确认 1 个 P1 + 2 个 P2 + 1 个 P3，已在 0.5.10 修复（见第 14 节）；0.5.10 终审另确认 1 个 P1 + 2 个 P2 + 2 个 P3（交接竞态根因、helper 超时/回收、`fstat` 读错分类、HTTP 尾标截断、失败分支 pinned state），已在 0.5.11 通过父进程锁所有权/有界终态重设计与状态/响应体解耦一并修复（见第 15 节） | 已确认代码缺陷（v0.4a merge 时接受为已知限制；0.5.7/0.5.8/0.5.9 复审项为新增） | 历史项已处理；0.5.8–0.5.11 修复项由 fake curl/fixtures/注入时钟/故障注入与真实内核受限 fd 场景验证，真实主机行为仍待维护者复核 |
| 2. 部署与运行观察 | 7 项（2026-12-28 核对；新增真实告警投递） | 运行观察/运维事项，非代码缺陷 | 中：按需升级与观察 |
| 3. 真实环境未验证项 | 已验证 3 类（服务/日报/真实告警）；仍未验证多项 | 环境/场景覆盖缺口 | 中：维护者择机验证 |
| 4. 功能与架构缺口 | OOM 快照、事件 TUI、GPU 历史等 | backlog/有意取舍，非缺陷 | 低到中：按路线图 |
| 5. 工程质量与流程债 | 0.5.5 已补最小 CI、`make check-docs` README 预算/链接护栏；CI 已在 GitHub Actions 远端通过；0.5.7 已按职责拆分 report/storage/collectors/daemon/ui 五个最大文件；0.5.10 将 sanitizer 探测改为仅 test 目标按需求值，`check-docs`/release/clean 不调用编译器；0.5.11 以父进程持锁/有界终态/异步事件队列替代 SCM_RIGHTS 交接骨架，并保持惰性探测；feishu/history/ui_data 等仍待后续拆分 | 工程流程债 | 低到中：按需拆分 |

## 1. v0.4a 审查遗留（代码缺陷，最高优先）

- 记录日期：2026-12-23
- 对应版本：v0.4a（PR #5，合并到 `main` 的提交 `1a0beb4680c67398f755f38d03487c38f9381079`）
- 处置：以下条目在 v0.4a 合并时由维护者决定不再修复，**merge 时已接受为已知限制**，留待后续跟进。
- 状态（2026-12-28 核对，0.5.5 第四批更新）：第 1.2 节 4 个 P1、第 1.3 节 6 个 P2、第 1.4 节 2 个 P3、第 1.6 节 3 个测试 P3，以及 report 相关旧 P2 #1/#8/#9 已在 0.5.4 修复（见第 8 节）；第 1.5 节其余 4 项（本文件旧 P2 #3/#4/#7/#8，对应任务条目 #3/#4/#6/#7）已在 0.5.5 修复（见第 9 节）。
- 影响范围：限于极端日报状态机场景（在途取消、跨日/时钟回拨、并发与关停持久化、崩溃/慢 fsync、旧存储复用）、存储
  边界（符号链接/目录身份替换、损坏或畸形记录、锁 fd 传递、大服务快照资源）与测试细节；正常采集、告警、历史读写、
  `export` 与日报主流程不在这些条目范围内。
- 行号说明：行号来自对应审查快照（候选 head 见各节），后续提交（含 v0.4b/0.5.x TUI 改动）可能移动代码位置；以条目描述为准，行号仅作定位参考，可能漂移。
- 集中度与建议：这些遗留项集中在 `src/report.c`（约 6,375 行，占 `src/*.c` 约 26.7k 行的近四分之一）的日报状态机
  （取消/未知状态、跨日、关停持久化、重试与锁 fd 传递）及存储/守护边界。建议优先简化日报状态机，再处理存储边界与测试细节。
- 历史说明：第 9 轮评审发现并随后修复了 5 个 P1 + 5 个新 P2；此前已记录的 1 个 P2（原 P2 #6，手动 `report --send`
  在保存失败状态前追加 `report_failed`）被第 9 轮按日期键控重构自然消除，故不计入下表。

### 1.1 汇总

| 来源 | P1 | P2 | P3 |
|---|---|---|---|
| 最终第 10 轮复审（head `bd2e0f131acde3cb386d4a234997d1a8231a3c3e`）新增未解决 | 4 | 6 | 2 |
| 更早已豁免（第 7–8 轮，扣除被重构消除的 1 个 P2） | 0 | 10 | 3 |
| **合计（merge 时已接受为已知限制）** | **4** | **16** | **5** |

即：0.5.4 修复全部 4 P1 + 6 P2 + 2 P3（第 10 轮新增）与旧 P2 #1/#8/#9、旧 P3 三项；0.5.5 修复最后 4 个旧 P2（#3 导出根身份竞态、#4 事件 JSON 垃圾后缀、#7 daemon sampling gap、#8 大服务 meta 批量 RSS，即任务条目 #3/#4/#6/#7）。历史合计 4 P1 + 16 P2 + 5 P3 已处理；**0.5.7 只读复审另确认 2 个 P1 + 3 个 P2 + 3 个 P3，已在 0.5.8 修复（第 12 节）；0.5.8 只读复审另确认 1 个 P1 + 1 个 P2 + 1 个 P3，已在 0.5.9 修复（第 13 节）；0.5.9 只读复审另确认 1 个 P1 + 2 个 P2 + 1 个 P3，已在 0.5.10 修复（第 14 节）；0.5.10 终审另确认 1 个 P1 + 2 个 P2 + 2 个 P3，已在 0.5.11 通过父进程锁所有权/有界终态重设计与 HTTP 状态/响应体解耦修复（第 15 节）。这些项仅经 fake curl/fixtures/注入时钟与故障注入（含真实内核部分受限 fd 场景）测试验证，残余风险与真实验证缺口分别见第 12.3、13.3、14.3、15.3 节；不构成无条件保证。**

### 1.2 最终第 10 轮 P1（4 项，0.5.4 已全部修复）

审查对象：第 9 轮日期键控状态机重构后的 head `bd2e0f131acde3cb386d4a234997d1a8231a3c3e`。以下 4 项未被后续提交修复：

1. **（0.5.4 已修复；0.5.8 进一步收紧分类）`src/report.c:4772-4775` — curl 超时/无可用响应被当作可重试 `failed`。** `FEISHU_ASYNC_FAILED` 在正常轮询、
   关停轮询和手动路径都按可重试失败处理；飞书可能已经接收，但重试会重复发送日报。只有确认未送达时才应记为 `failed`，
   否则应记为 `unknown`。
2. **（0.5.4 已修复）`src/report.c:4463-4468` — 准备子进程在返回可用 header 前退出会无条件覆盖当天记录。** 父进程收到 `PREP_FAILED`
   时不知道子进程是否已经拿锁、查过凭证或建过 attempt；finalizer 随后无条件覆盖日期记录，可能把已有 `delivered`/
   `unknown` 证据改成可重试失败。
3. **（0.5.4 已修复）`src/report.c:5053-5062` — 关停阶段锁 fd 传递竞态与 reap 循环提前退出。** 关停只在杀 prep worker 前尝试收取锁
   FD；若 worker 在此间隙发送 FD 并提交 intent，父进程因 `lock_held` 仍为 false 而跳过回滚，随后关闭 socket 释放锁，
   导致没有 curl 运行但重启后拒发该日期；20 ms reap 循环也可能在 worker 仍存活时退出。
4. **（0.5.4 已修复）`src/report.c:2684-2687` — 复用旧 storage 时未检查旧记录。** 决策路径只读新 `report-state/`，不检查上一版本
   （`a5e9326`）使用的 `report.pending`；若旧 daemon 以 `status=attempt` 退出且飞书可能已接收，新版本会重发。需要迁移
   或对该日期拒发直到人工处理。

### 1.3 第 10 轮新增 P2（6 项，0.5.4 已全部修复）

1. **（0.5.4 已修复）手动 `report --send` 退避起点取错。** 使用调用开始时间而非失败完成时间，慢失败后冷却期被提前。
2. **（0.5.4 已修复）关停兜底时间戳取错。** 写入 later shutdown time，而不是已捕获的失败完成时刻。
3. **（0.5.4 已修复）storage 根未重新 fsync。** 目录已存在时重试没有重新 fsync storage 根（`mkdir` 后掉电风险）。
4. **（0.5.4 已修复）legacy 证明回填分支不触发。** legacy `state`/`report.receipt`/事件证明存在、但日期记录缺失时，回填分支因
   `REPORT_REC_NONE` 不触发。
5. **（0.5.4 已修复）`unknown`/`intent` 抑制范围过宽。** 按墙钟 deadline 全局应用而非仅针对该日期；时钟回拨可长期抑制 daemon 日报
   （手动路径不受影响）。
6. **（0.5.4 已修复）损坏扫描报错文件名错误。** 报错显示今天的文件名，而非真正失败的条目。

### 1.4 第 10 轮新增 P3（2 项，0.5.4 已修复）

1. **（0.5.4 已修复）数据记录解析拒绝非规范十进制字段**（如 `version=01` 或补零字段）。
2. **（0.5.4 已修复）新回归测试 wait 时长缺陷**（多处使用以秒计的差点，可达约 83 分钟），应限制等待时间。

### 1.5 更早已豁免 P2（10 项；0.5.3 修复 3 项，0.5.4 修复 report 相关 3 项，0.5.5 修复剩余 4 项）

以下条目来自第 7–8 轮评审（PR #5 合并前记录的 11 个 P2 中，原 P2 #6 已被第 9 轮重构消除，剩余 10 项）：

1. **（原 P2 #1，0.5.4 已修复）`src/report.c:3350-3356`** — 正常运行时 `report_finalize_step()` 在 durable state 已确认后仍等待诊断
   事件 append 完成才释放 in_flight/`report.lock`；事件锁长期被占时后续日报无法开始、手动发送等锁超时。建议把诊断
   事件 append 与 report lock 解耦（独立重试或丢弃）。0.5.3 将诊断事件/历史/事件写锁统一为 200 ms 有界等待；
   0.5.4 进一步将 finalizer 结果（含 durable 证明）在诊断事件 append 之前发布并释放 `report.lock`，finalizer 子进程
   转入后台回收，事件锁长期占用不再阻塞后续日报/手动发送（见第 8 节）。
2. **（原 P2 #2，0.5.3 已修复/缓解）`src/daemon.c:1336-1345`** — 启动当天事件日志已被锁时，同步启动事件 append 在 `flock(LOCK_EX)` 等待
   且 `storage_event_append()` 对 EINTR 重试，stop 信号无法中断启动等待并持有实例锁；应保留启动失败检查但限定/可中断
   锁等待，让显式停止能干净退出。0.5.3 已改为 200 ms 有界等待（EINTR 立即返回，超时返回错误），启动事件失败会快速
   报错释放实例锁，显式停止可及时响应；有界等待/诊断事件测试已覆盖。
3. **（原 P2 #3，0.5.5 已修复）`src/history.c:736-739`** — 导出别名检查先固定输出父目录，之后才打开配置的 storage 路径；若 storage
   根在此期间被替换，检查比对错误根而读取来自新根，可能覆盖原目录存储文件。0.5.5 将导出绑定到同一已验证 storage
   根身份（dirfd/dev/ino）：别名检查、序列/元数据查询与历史读取均使用持有的 rootfd（`storage_*_at()`），并在创建临时
   文件与提交前用 `storage_root_identity_matches()` 复核路径身份；根被替换时安全失败、不读取新根、不覆盖原目录文件（见第 9 节）。
4. **（原 P2 #4，0.5.3 仅加行上限；0.5.5 已修复）`src/storage.c:2711-2721`** — 事件读取用 `nread` 拒绝内嵌 NUL，但合法 JSON 对象后跟非 NUL 垃圾后缀的
   换行终止行仍会交给 `event_line_cb()`（`src/report.c:497` 只抽 ts/type），畸形 alert/sampling_gap 行仍影响日报统计。
   0.5.5 在事件读取回调前校验整行是单个完整合法 JSON 对象（允许首尾空白、拒绝任何非空白尾随字符，严格 UTF-8/转义/
   嵌套深度/控制字符），畸形行跳过并计入 `storage_read_stats_t.lines_rejected`；日报统计不再被污染（见第 9 节）。
5. **（原 P2 #5，0.5.3 已修复）`src/storage.c:2809-2818`** — `storage_state_load()` 丢弃 `nread`，按 C 字符串解析状态行；含合法日期
   后接 NUL 的损坏水位可通过日历检查并持续抑制日报。应在解析前拒绝内嵌 NUL 并加二进制 state 回归测试。0.5.3 已在解析前
   按 `nread` 跳过内嵌 NUL/超长行，并新增二进制 state 回归测试；原始状态行身份字段保持严格校验。
6. **（原 P2 #7，0.5.5 已修复；任务条目 #6）`src/daemon.c:1516-1524`** — 当 `interval_seconds=30`、`raw_interval_seconds=5` 时，20 秒停顿可能在
   下一次采集到期前结束；该历史 tick 走 no-new-sample 分支并重置 `last_healthy_mono`，不检查超时，停顿未报
   `sampling_gap`。0.5.5 让无新样本的健康 tick 也经 `daemon_gap_tick_advance()` 检查 gap 并推进基线，只报告一次（见第 9 节）。
7. **（原 P2 #8，0.5.5 已修复；任务条目 #7）`src/daemon.c:892-905`** — 启动/服务大变动时每个变化身份暂存到 `storage_service_meta_t` 数组（每条
   内嵌 4096B path）；4096 个活跃服务时仅批次就 >16MB，daemon 超过 15MB RSS 目标。0.5.5 改为紧凑 hash + 堆字符串的
   有界批次（≤256 项/≤256 KiB），经新 `storage_meta_upsert_services_view()` 分批原子 upsert，复用缓冲并保留去重/失败重试
   语义；不再有 N×4096 字节同时驻留（见第 9 节）。
8. **（原 P2 #9，0.5.4 已修复）`src/report.c:3476-3483`** — daemon 在 `recvmsg` 时若 fd 上限触发 `MSG_CTRUNC`，锁 FD 被丢弃但分支仍
   信 `pm->lock_held`，可能无 `report.lock` 启动 curl，并发 `report --send` 可重复投递；需确认收到锁 fd 后才继续。
9. **（原 P2 #10，0.5.4 已修复）`src/report.c:3922-3925`** — 关停 3 秒时若 live finalizer 仍在写，daemon 会同步启动第二次持久化写入，
   慢 fsync 可阻塞关停超出预算；应继续只轮询 worker，把回退持久化放后台。
10. **（原 P2 #11，0.5.3 已修复）`systemd/mtrtool.service:34`** — `KillMode=process` 在 daemon 异常被 kill 时不清理仍在运行的 curl/
    mount probe/NVIDIA probe（未设 parent-death signal），探针可残留、in-flight POST 可在跟踪进程退出后继续；建议
    `KillMode=mixed`（主进程只收 SIGTERM，强制停止仍 cgroup-wide SIGKILL）。运行现状见第 2 节。0.5.3 已将 unit 改为
    `KillMode=mixed` 并增加沙箱项，同时为 curl/mount helper/nvidia-smi 设置 `PR_SET_PDEATHSIG` + parent race 检查与
    FD 卫生；需维护者重装 unit 后实机验证。

### 1.6 更早已豁免 P3（3 项，0.5.4 已修复）

1. **（原 P3 #1，0.5.4 已修复）`tests/test_unit.c:15570-15576`** — 启动事件失败测试只匹配中英文片段，未断言完整本地化诊断行，错误
   前缀/额外诊断仍可通过。
2. **（原 P3 #2，0.5.4 已修复）`tests/test_unit.c:15390-15399`** — 慢 state 测试等待的 marker 同时会被启动对账写，可能未真正到达
   due preparation worker 的 slow state read；应使用 preparation 专用 marker 或先完成启动对账再跨过截止时间。
3. **（原 P3 #3，0.5.4 已修复）`tests/test_unit.c:15854-15856`** — missing-event 测试若事件日志未创建，循环等待以秒计差点 33 分钟；
   应限制为 2 秒。

## 2. 部署与运行观察（2026-12-28 核对，非代码缺陷）

来源：2026-12-27 与 2026-12-28 对维护者主机部署、systemd 日志、`/var/lib/mtrtool` 与报告归档的只读核对；
状态均为运行观察/运维建议，不是新代码缺陷。

1. **运行版本落后于仓库：已安装二进制与 systemd daemon 仍为 0.4.0。**
   - 现状：`/usr/local/bin/mtrtool --version` 为 0.4.0（安装时间 2026-12-23 13:39），systemd daemon 自 2026-12-23 13:42 起运行；
     2026-12-28 核对时已安装二进制与运行服务仍未更新；仓库 `main` 已到 0.5.5（PR #13 已合并），当前第五批分支为 0.5.6。
   - 建议：需要时由维护者手动安装并重启（本次文档任务不执行）：
     ```sh
     make
     sudo install -m 0755 mtrtool /usr/local/bin/mtrtool
     sudo systemctl restart mtrtool.service
     /usr/local/bin/mtrtool --version   # 合并 0.5.6 后期望 0.5.6
     ```
2. **`systemd/mtrtool.service` 的 `KillMode=process`（对应第 1.5 节第 10 条；0.5.3 已修改 unit，待重装验证）。**
   - 现状：主机部署的 0.4.0 旧 unit 仍为 `KillMode=process`、`ProtectSystem=no`、`UMask=0022`，自 2026-12-23 运行。
     daemon 异常被 kill 时可能残留 curl、挂载探测与 `nvidia-smi` 子进程（未设 parent-death signal），
     极端情况下 in-flight POST 仍可能继续。0.5.3 分支已将 unit 改为 `KillMode=mixed`，并增加 `NoNewPrivileges` 等沙箱项；
     curl/mount helper/nvidia-smi 已增加 `PR_SET_PDEATHSIG` 与 FD 卫生，但主机上部署的旧 unit 尚未替换。
   - 建议：维护者重装新 unit 并 `daemon-reload` 后，实测正常 stop 与强制 stop 下的日报/告警数据一致性与沙箱兼容性。
3. **`MemoryMax=64M` 已接近/触顶。**
   - 现状：2026-12-27 核对 cgroup `MemoryCurrent≈30.7MB`、`MemoryPeak=64MB`（进程 RSS≈6.7MB；差额主要是 cgroup 计入的 page cache）；
     `MemoryPeak` 已触及 64M 限额，高负载或大目录缓存下可能触发回收/限额。
   - 建议：继续观察内存峰值与 journal 中的 OOM/回收迹象，按实际稳态占用评估上调限额或保持现状。
4. **飞书限频与内部错误真实发生，重试机制有效。**
   - 现状：2026-12-26 10:00 首次发送返回 `code=11232 frequency limited`（记录为 `report_failed`，`report-state` 中该日 `attempt=2`）；
     10:05 自动重试成功并归档 `reports/report-20261226-1005.txt`，状态 `delivered`。2026-12-28 10:00 首次发送返回
     `code=19006 internal error` 失败，10:05 自动重试成功并归档 `reports/report-20261228-1005.txt`。
   - 0.5.2/0.5.3 已加固飞书签名、HTTPS-only、curl 参数/最小环境/HTTP 2xx、URL 非 argv 与诊断脱敏（见第 7 节）；限频重试策略保持。
   - 建议：可评估为发送重试增加指数退避 + 抖动，并考虑对限频/连续失败发出明确告警或日志标记；当前机制已满足“失败可重试并最终送达”。
5. **配置权限警告反复出现。**
   - 现状：`/etc/mtrtool/config.ini` 为 `root:ubuntu 0640`（含 webhook/secret），每次启动或命令运行都会打印 group 可读警告；
     程序不会自动改权限。
   - 0.5.2 已修正权限判断为实际打开 fd 的 `fstat` 且仅当文件自身字段含凭据时告警（纯环境变量凭据不再误报）；0640 含凭据
     配置仍会告警，属于预期提示。
   - 建议：可将密钥迁移到 `/etc/mtrtool/feishu.env`（`root:root 0600`，systemd `EnvironmentFile` 读取）并收紧/清理 `config.ini` 中的敏感项；
     或评估仅在检测到非空 webhook/secret 且权限过宽时告警、调整提示频率与文案。
6. **7 天留存尚未实际到点，稳态占用待观察。**
   - 现状：最早历史文件为 `20261223`，首次真实清理预计在 2026-12-30 左右（按 `(today - file_date) > retention_days` 的边界，实际触发日可能在 12-30 或之后）；
     当前 `/var/lib/mtrtool` 约 134MB，覆盖 12-23 起约 4 天数据（约 33MB/天）。
   - 建议：待首次清理后核对已删除文件、events/reports/meta 留存与磁盘占用，确认 7 天稳态符合预期。
7. **真实告警已触发并成功投递（2026-12-27）。**
   - 现状：2026-12-27 19:10:43 CPU 规则 CRIT（严重）告警发送成功；19:10:53 恢复（RECOVERED/正常）通知发送成功（journalctl 可见）。
   - 说明：真实 WARN/CRIT 告警触发、飞书投递与恢复通知路径已由运行观察验证；阈值与冷却配置以维护者主机 `/etc/mtrtool/config.ini` 为准。

## 3. 真实环境未验证项

### 3.1 已真实验证（2026-12-28 更新）

- **systemd 服务安装/启停/日志**：2026-12-23 起以 `/usr/local/bin/mtrtool daemon --config /etc/mtrtool/config.ini` 运行；
  systemd 状态 active，journal 中可见启动、清理与日报日志，历史/事件/报告持续落盘。
- **每日 10:00 报告真实飞书投递与重试成功**：2026-12-23～12-27 每日 10:00 报告成功（12-23 为启动后补发）；
  12-26 10:00 因飞书 `code=11232 frequency limited` 失败、10:05 重试成功并归档；12-28 10:00 因
  `code=19006 internal error` 失败、10:05 重试成功并归档 `reports/report-20261228-1005.txt`；对应日期 `report-state/`
  最终为 `delivered`，归档文件存在。
- **真实告警触发并投递**：2026-12-27 19:10:43 CPU 规则 CRIT（严重）告警发送成功，19:10:53 恢复（RECOVERED/正常）
  通知发送成功（journalctl 可见）；真实告警投递路径已验证。告警状态机边界、冷却/升级/回退等仍由自动化测试
  （fake curl/注入时钟）覆盖。
- README 同步：旧版 README 曾把真实 systemd 安装、飞书投递与真实告警列为“未验证”，已按本节 2026-12-28 核对结果
  更新为已验证；同时保留仍未验证项（真实 GPU 硬件与 GPU 历史、真实物理 TTY/SSH TUI、7 天留存清理与长时间 7d
  历史、Ubuntu 26、其他文件系统/容器、真实时钟回拨、新 systemd 沙箱/强制停止与 0.5.3+ 新 unit 重装验证）。

### 3.2 仍未验证

- **真实 GPU 硬件（NVIDIA/AMD）与 GPU 历史**：尚未在真实 GPU 主机验证采集/展示；且 v0.4a 存储格式无 GPU 字段，GPU 图仅显示本次运行的实时数据。
- **真实物理终端/SSH 下的 TUI 最终观感**：PTY 集成测试使用合成终端输出，尚未记录维护者在真实 TTY/SSH 客户端下的最终视觉验收。
- **真实 7 天留存清理与长时间 7d 历史**：留存清理尚未到点（最早文件 20261223，预计 2026-12-30 左右首次触发，见第 2 节），
  也尚无长时间真实 7d 历史数据量与 TUI 7d 视图观感验证。
- **Ubuntu 26 / 新内核兼容性**：当前构建与运行验证基于 Ubuntu 24.04（gcc 13.3、内核/库为当前主机版本），更高版本系统未验证。
- **其他硬件/文件系统/容器环境**：多磁盘/网络文件系统/容器 cgroup 差异、其他主机配置下的行为未验证。
- **真实主机时钟回拨/极端跨日场景**：跨午夜正常运行已发生，但时钟回拨与在途取消/跨日状态机极端场景仍仅由注入时钟测试覆盖。
- **0.5.3+ 新 systemd 沙箱与 KillMode=mixed**：离线 `systemd-analyze verify` 已通过（仅既有无关 `tat_agent` 提示），但主机
  仍部署 0.4.0 旧 unit（`KillMode=process`、`ProtectSystem=no`、`UMask=0022`）；新 unit 的
  `ProtectSystem=strict`/`ProtectHome`/`PrivateTmp`/`ProtectControlGroups`/`MemoryDenyWriteExecute` 等限制、强制停止清理
  与新二进制需维护者重装/重启后实机验证；PR #11 的 Feishu/curl/GPU 路径仍只用 fake curl/fixtures/注入时钟验证。
- **0.5.4 日报状态机修复**：失败分类（`unknown`/`failed`）、prep/关停锁 fd/intent 竞态、旧 `report.pending` 迁移、按日期抑制、
  事件锁解耦、关停预算与时间戳等仅由 fake curl/fixtures/注入时钟与故障注入测试验证；真实主机时钟回拨/极端跨日、真实 Feishu
  端点超时/限频/断网与真实 systemd 关停时序仍待维护者实机复核。
- **0.5.5 修复与构建/CI**：4 个旧 P2 修复仅由临时目录/fixtures/注入时钟/SIGSTOP/测试 barrier hooks 验证；`make check-docs`
  与构建已在本地验证且 `.github/workflows/ci.yml` 已在 GitHub Actions 远端通过（首次 run `52213302720` 暴露 report
  子进程 fd 0 问题，修复后重跑通过）；DT_RELR 运行时最低要求 glibc >= 2.36，未在 glibc 2.36 实机验证（本机 2.39）。
- **0.5.6 性能优化**：磁盘拓扑缓存、cgroup 扫描缓冲复用、TUI 无变化不复制/不重绘、mount/GPU 异步结果按变化发布、
  7d 历史增量缓存与导出元数据索引均由本地 fixtures/临时目录/fake helper/注入时钟的单元、基准与 PTY 测试验证；
  维护者主机仍运行 0.4.0，真实部署上的 7d 历史加载耗时、空闲 CPU 与热插拔/同名重建未在实机重测。

## 4. 功能与架构缺口（backlog/取舍，非缺陷）

以下为当前版本有意未实现或取舍项，供后续排期参考，**不是已确认缺陷**：

- **OOM/压力现场快照缺失**：尚无 PSI（`pressure/`）、Top 进程与 Top cgroup 的高压现场快照；OOM 前后只能依赖历史指标与事件推断。
- **事件可观测性不足**：事件仅 JSONL 落盘（`events/events-YYYYMMDD.log`），TUI 无事件页/告警标记，需人工查看日志或 `export`。
- **服务历史已落盘但服务页仅实时**：服务元数据/历史已持久化，服务页目前只展示实时状态，未提供历史趋势或已消失服务回看。
- **GPU 历史未落盘**：v0.4a 存储格式无 GPU 字段，GPU 图仅本次运行实时；新增需存储格式版本/迁移与采集接线。
- **Docker cgroup 名未映射容器名**：容器指标只显示 cgroup 标识，缺少到容器名/镜像的映射。
- **带宽口径按接口而非公网/内网拆分**：默认按 `eth0`/`tailscale0` 等接口统计，非精确公网/内网流量拆分（需 nftables 或云监控数据源）。
- **配置无热加载，无 `mtrtool doctor` 自检**：修改配置需重启 daemon；缺少环境/权限/存储/依赖的一站式诊断命令。
- **告警仅飞书 webhook 单通道**：没有邮件/钉钉/通用 webhook/本地通知等备用通道。
- **单机定位，无多机/Web UI**：单主机终端工具是有意取舍；多机汇总与 Web UI 留待另行设计。

## 5. 工程质量与流程债

- **最小 CI（0.5.5 已补齐并在 GitHub Actions 通过）**：新增 `.github/workflows/ci.yml`（ubuntu-24.04：`make clean && make`、`make check-docs`、`make test SANITIZE=1`），
  已在 GitHub Actions 远端执行（首次 run `52213302720` 暴露的 report 子进程 fd 0 问题已修复，修复后 `build-test` 通过）。
- **README 长度/格式护栏（0.5.5 已补齐）**：新增 `make check-docs`（`scripts/check_docs.py`，同时作为 `make test` 依赖），强制
  README.md ≤150 行/≤12,000 B/单行≤160 字符、README.zh-CN.md ≤152 行/≤12,100 B/单行≤160 字符，并检查 README/docs/CHANGELOG 本地链接目标存在。
- **大文件维护成本（0.5.7 已拆分五个最大文件）**：0.5.7 按职责拆分原 `report.c` 6,390 → `report.c` 623 /
  `report_generate.c` 1,027 / `report_state.c` 2,076 / `report_async.c` 2,695（+ `report_internal.h` 144）；
  `storage.c` 4,463 → `storage.c` 1,822 / `storage_codec.c` 340 / `storage_history.c` 834 / `storage_meta.c` 835 /
  `storage_events.c` 693（+ `storage_internal.h` 80）；`collectors.c` 3,605 → `collectors.c` 1,264 /
  `collectors_cgroup.c` 888 / `collectors_disk.c` 1,257（+ `collectors_internal.h` 296）；`daemon.c` 1,846 →
  `daemon.c` 790 / `daemon_history.c` 998（+ `daemon_internal.h` 135）；`ui.c` 2,379 → `ui.c` 1,018 /
  `ui_draw.c` 1,300（+ `ui_internal.h` 119）。当前 `src/*.c` 最大单文件为 `report_async.c` 2,695 行（拆分前最大 6,390 行）；
  仍待后续拆分：`feishu.c` 1,985、`history.c` 1,298、`ui_data.c` 1,086 及若干 800–1,000 行模块。测试约 23.6k 行
  （`tests/test_unit.c` 实测 23,606 行）。
- **架构文档未覆盖 0.5.x TUI 细节**：`docs/architecture.md` 与 `docs/architecture-v0.4.md` 按约定保持逐字不变，因此未描述 v0.4b/0.5.x 五页 TUI 细节；
  当前实现细节记录在 `docs/implementation.md`，测试说明在 `docs/testing.md`。
- **README 旧表述历史**：旧版 README 中的“真实 systemd／飞书投递未验证”等表述已按第 3 节与本次同步更新；历史 PR 或文档片段如仍出现，以第 3 节为准。

## 6. 后续跟进与优先级建议

- **历史代码缺陷（0.5.4/0.5.5 项已修复；0.5.7 复审项在 0.5.8 修复、0.5.8 复审项在 0.5.9 修复，均未真机复核）**：0.5.4 已修复日报状态机 4 个 P1、第 10 轮 6 个 P2/2 个 P3 与 report 相关旧 P2 #1/#8/#9/测试 P3；
  0.5.5 已修复最后 4 个旧 P2：#3（history 导出根身份竞态）、#4（事件 JSON 垃圾后缀完整校验）、#7（daemon sampling gap）、
  #8（大服务 meta 批量内存），对应任务条目 #3/#4/#6/#7；`report.c` 拆分仍为后续工程任务。
- **运行与运维（近期可做）**：合并 0.5.6 后按需将 `/usr/local/bin/mtrtool` 与 systemd daemon 从 0.4.0 手工升级到 0.5.6，
  重装加固后的 unit 并重启；`KillMode=mixed` 与 parent-death 已实现待实机验证；持续观察 `MemoryMax=64M` 与峰值；
  将 webhook 迁移到 0600 的 `feishu.env` 或调整权限警告；
  评估发送退避加抖动/限频告警；在 2026-12-30 左右核对首次 7 天留存清理结果与稳态磁盘占用。
- **真实验证（维护者）**：真实 GPU 硬件采集；真实物理终端/SSH 下的 TUI 观感；
  长时间 7d 历史与留存；Ubuntu 26/新内核与其他文件系统/容器环境；真实主机时钟回拨/极端跨日场景。
- **Backlog（非缺陷，按需排期）**：OOM/压力现场快照、TUI 事件页/告警标记、服务页历史、GPU 历史（含存储格式版本/迁移）、
  Docker 容器名映射、精确公网/内网带宽口径、配置热加载与 `mtrtool doctor`、多告警通道、多机/Web UI（另行设计）。
- **工程质量**：0.5.5 已引入最小 GitHub Actions CI 与 `make check-docs`（README 预算 + 本地链接护栏），首次远端 CI 暴露的 report fd 0 问题已修复并通过；
  0.5.6 已完成性能热点优化与 2026-12-28 真实验证文档更新（见第 10 节）；0.5.7 已完成 report/storage/collectors/daemon/ui
  五个大文件按职责拆分（见第 11 节），后续按需拆分 `feishu.c`/`history.c`/`ui_data.c` 等剩余较大模块，并在不破坏
  “架构文档逐字不变”约定的前提下继续把实现细节维护在 `docs/implementation.md`。
- 0.5.4 已按优先级修复日报状态机与 report 相关边界/测试条目（见第 8 节）；0.5.5 已修复剩余旧 P2、二进制超预算与文档护栏/CI（见第 9 节）；
  0.5.6 已按 2026-12-28 核对结果把真实告警与 12-28 日报失败重试记为已验证并完成性能优化（见第 10 节）。
- PR #10 文档整理未修改任何代码或测试；PR #11 的 0.5.2/0.5.3 修复项与本地验证见第 7 节，未标注的 v0.4a 审查项未重新验证。
- 文档中不包含任何真实 webhook 或 secret；测试仅使用 fake curl、fixture 与注入时钟。

## 7. PR #11（0.5.2 / 0.5.3）修复说明、取舍与验证

以下为分支 `ottolsq/mtrtool-review-fixes` 在 0.5.1 基础上完成的两批修复；未标注项保持第 1–6 节记录，未做 GPT/codex 审查。

### 7.1 v0.5.2（第一批）

- **已修复：** Feishu 签名改为协议要求的 `Base64(HMAC-SHA256(key=timestamp + "\n" + secret, msg=""))` 并加独立向量；
  webhook 仅接受 `https://`，curl 首参 `-q`、`--globoff`、`--proto =https`、`--proto-redir =https`、`--max-redirs 0`，
  URL 经 stdin curl 配置（不再进 argv）、载荷专用 fd、最小白名单环境，成功需 HTTP 2xx + 业务成功 JSON；错误日志脱敏。
- **已修复：** config 权限警告改用实际打开文件的 `fstat`，且仅当文件自身字段含凭据时告警（纯环境变量凭据不误报）；
  Makefile 两套对象树补 `-MMD -MP` 与 `.d` 依赖；历史文件首次 header 短写（ENOSPC 注入）在持锁时回滚到 0 以便重试；
  Disk IO 单盘历史读取失败状态独立显示；TUI 周期文案跟随 `disk_usage_seconds`/`raw_interval_seconds`；UI tick 计算
  防极端浮点转 int UB；删除无调用 collector 包装、报告冗余字段/入口与未使用宏/i18n 条目。

### 7.2 v0.5.3（第二批）

- **已处理：** 外部名称显示清洗（TUI/日报/飞书/事件/CSV）；CSV 公式注入中和；config 内嵌 NUL/超长行拒绝与重复节/
  键后值覆盖文档化；meta/state/event/mounts/diskstats/net-dev/cgroup io.stat 行与名称上限；cgroup.procs 有界 64 KiB
  前缀最小 PID 近似语义；诊断脱敏扩展到截断 token/百分号编码/片段；history/events/meta/state/report-state 普通文件+
  单硬链接+owner+非 group/other 写检查；history/event 写锁 200 ms 有界等待（超时/EINTR 跳过写入并记录诊断，原有
  数据不变）；curl/mount helper/nvidia-smi 的 parent-death 与 FD 卫生（CLOEXEC、close_range/有界关闭、保留 curl
  fd 3）；systemd unit 加固与 `KillMode=mixed`；`MTRTOOL_TEST_*`、`MTRTOOL_CURL_PATH`、`MTRTOOL_*_PATH/ROOT` 测试
  覆盖项的编译期 `MTRTOOL_TEST_HOOKS` gating（生产二进制忽略）。
- **保留/未改：** 日报状态机（含 item 34 并发/取消/跨日状态机与锁交接）整体语义未重写；日报 `report.lock` 仍保留
  既有有界等待（超时/关停预算）语义，仅共享事件锁的 append 采用统一的 200 ms 有界等待（事件锁长期被占时诊断事件
  可能失败，但不会阻塞采样/退出，交付证明仍由 receipt/state 持久化优先保证）。第 1.5 节原 P2 #11（systemd
  `KillMode=process` 与子进程残留）已由本轮 `KillMode=mixed` + parent-death signal 处理，保留原记录作为历史。

### 7.3 仍未修复 / 保留项（摘要）

- PR #11 合并时第 1.2 节 4 个 P1、第 1.3 节 6 个 P2、第 1.4 节 2 个 P3、第 1.6 节 3 个 P3 仍未修复；
  第 1.5 节中 P2 #2/#5/#10 已修复、P2 #1 部分缓解，其余 P2（导出根身份、事件 JSON 垃圾后缀、sampling gap、
  服务 meta RSS、MSG_CTRUNC、关停兜底持久化）仍未修复。0.5.4 已继续修复其中 report/测试相关条目，见第 8 节；
  第 7 节保留原记录作为历史。
- 0.5.3 仅新增事件行长/NUL 上限，未实现完整 JSON 对象校验；日报状态机未重写；历史/事件锁超时策略为跳过写入并
  返回 `STORAGE_ERR_LOCKED`，事件锁长期被占时诊断事件可能失败但不阻塞采样/退出。

### 7.4 验证与未验证

- **本地验证（最终提交、干净工作区重跑）：** `make clean && make` 零警告；`ASAN_OPTIONS=detect_leaks=1
  UBSAN_OPTIONS=print_stacktrace=1 make test` 全量通过（含 0.5.2/0.5.3 新增安全/边界/子进程/PTY/测试 hook gating 用例），
  无 sanitizer 报告；`systemd-analyze verify systemd/mtrtool.service` 仅既有无关 `tat_agent` 提示；README 行数/字节/行宽
  预算通过；`docs/architecture*.md` 未改。
- **仍需维护者真实验证：** 新 systemd unit 安装/启停/沙箱兼容性（尤其 `ProtectSystem=strict`/`ProtectHome`/`PrivateTmp`/
  `ProtectControlGroups`/`MemoryDenyWriteExecute`/`KillMode=mixed` 对挂载探测与 nvidia-smi 的影响）；PR #11 改动后的
  Feishu 签名/HTTPS/curl 路径在真实端点的复验（既有每日报告真实投递已按第 3.1 节验证；真实告警投递已于 2026-12-27
  在主机验证，见第 3.1 节）；真实 GPU 硬件、
  真实 7 天留存/7d 历史、真实物理终端 TUI 与主机时钟回拨/极端跨日场景。

## 8. v0.5.4（第三批）日报状态机与 report 边界修复、取舍与验证

以下为分支 `ottolsq/mtrtool-report-p1` 在 0.5.3 基础上完成的第三批修复；未做 GPT/codex 审查。

### 8.1 已修复（逐条对应第 1 节）

- **第 1.2 节 P1（4 项）**：
  1. curl 超时/空响应/部分响应/连接中断/不可解析响应等不确定结果统一记 `unknown`（不自动重发），仅确认未送达
     （校验/启动失败、连接/URL/TLS、当时口径的“明确非 2xx HTTP”或完整 JSON 数值非零业务码）记可重试 `failed`；daemon 正常轮询、
     关停轮询/取消与手动 `report --send` 一致（`feishu_last_failure_definite()`）。**历史口径已更正：0.5.8/0.5.9 收紧为
     明确 HTTP 4xx（408 除外）与连接前失败为 failed、3xx/5xx/1xx 等为 unknown；0.5.10 明确 curl 正常退出且 HTTP 状态
     完整时有效 4xx 优先于响应体校验；0.5.11 进一步将状态与响应体解耦到独立 curl FD（`-w %{http_code}` stdout 与
     `-o /dev/fd/4` body，无尾标猜测），状态缺失/不完整仍 unknown，见第 13、14、15 节。**
  2. prep 子进程在返回可用 header 前退出时 finalizer 保守合并日期记录：保留已存在的 `delivered`/`unknown`/`intent`
     与更晚 attempt，仅无更强证据时写 `failed`，不污染旧 state。
  3. 关停 prep 取消在 kill 后循环 reap 并持续收锁 FD；无论 FD 是否到达，均在持有 `report.lock` 下回滚本次
     matching-token intent（恢复上次 failed 或移除），避免“无 curl 但记录不可重试”。
  4. 决策路径检查旧版 `report.pending`（a5e9326 格式）：`attempt`/`delivered` → `unknown`/`delivered` 日期记录，
     `failed` → `failed` 记录，畸形 → 当日 `unknown`；持久化记录成功后才移除旧文件，保留按日期删除记录的人工入口。
- **第 1.3 节 P2（6 项）**：手动 `report --send` 失败时间戳改为失败完成时刻（基于单调耗时的有界偏移）；
  关停兜底沿用已捕获的失败完成时刻；`storage_ensure_dirs()` 每次持久化/重试都重新 fsync storage 根并在创建路径
  组件时 fsync 父目录；legacy state/receipt/事件证明可为缺失日期（含更早日期）回填 `delivered` 记录（修复
  `REPORT_REC_NONE` 分支）；`unknown`/`intent` 抑制按日期 + 单调时钟，时钟回拨/未来记录不影响其他日期；
  损坏扫描错误显示实际损坏条目名（支持多日期/非法文件名）。
- **第 1.4 节 P3（2 项）**：日期记录严格规范十进制（拒绝 `version=01`/前导零，单 `0` 接受）；
  测试中按秒计的毫秒常量等待（可达约 83 分钟）改为 2–5 秒有界超时。
- **第 1.5 节旧 P2（report 相关 3 项）**：原 P2 #1 诊断事件 append 已完全在 durable 结果/释放 `report.lock` 之后
  由后台 finalizer 子进程执行并有界回收；原 P2 #9 检查 `MSG_CTRUNC`/缺少锁 FD，未确认锁 FD 时安全失败不发送并恢复
  intent；原 P2 #10 关停只轮询 live finalizer，不并发二次写入，3 秒预算到期退出 1 且保留最后持久化记录一致。
- **第 1.6 节测试 P3（3 项）**：启动事件失败断言完整本地化诊断行；慢 state 测试改用 preparation 专用 marker/延迟；
  missing-event 等测试等待上限改为 2 秒（并修全同类毫秒/秒混用等待）。

### 8.2 仍未修 / 未验证

- **仍未修：** 第 1.5 节旧 P2 #3（历史导出根身份竞态）、#4（事件 JSON 合法对象后垃圾后缀完整校验）、
  #6（daemon sampling gap）、#7（大服务 meta 批量 RSS）；`report.c` 仍未拆分。0.5.4 时点记录保留；上述 4 项已由 0.5.5 修复（见第 9 节）。
- **未验证（维护者实机）：** 0.5.4 的日报状态机修复仅由 fake curl、fixtures、注入时钟与并发/故障注入测试验证；
  真实主机时钟回拨/极端跨日、真实 Feishu 端点超时/限频/断网恢复、真实 systemd 关停时序仍待维护者实机复核。

### 8.3 本地验证

- `make clean && make` 零警告（仅 `-lncursesw -lcrypto -lm`）；`ASAN_OPTIONS=detect_leaks=1
  UBSAN_OPTIONS=print_stacktrace=1 make test` 全量通过、无 sanitizer 报告（含新增 round-11 失败分类、prep/关停竞态、
  旧 pending 迁移、legacy 回填、按日期抑制/损坏条目、root fsync、规范十进制、事件锁解耦、锁 FD 截断/缺失、
  时间戳/关停预算测试；关键用例重复运行 3 次）。
- `git diff --check` 通过、工作区干净、`docs/architecture*.md` 未改、README 行数/字节/行宽预算通过。

## 9. v0.5.5（第四批）剩余旧 P2、二进制体积、文档护栏与 CI

以下为分支 `ottolsq/mtrtool-p2-size-docs` 在 0.5.4（`main` `9ab5f5154de1d105ca120d6a31b3e4dc46425c61`）基础上完成的第四批修复；未做 GPT/codex 审查。

### 9.1 已修复

- **旧 P2 #3（0.5.5 已修复）导出存储根身份竞态**：`history_export_run()` 在打开/校验输出父目录前先经
  `storage_open_root()` 固定已验证 storage 根 dirfd（含 lock 的受保护 dev/ino 身份）；别名检查、序列枚举、meta 查询与
  历史读取全部使用同一 rootfd（新增 `storage_*_at()` API），不再按路径重新解析 storage；在临时文件创建前与
  `renameat` 提交前用 `storage_root_identity_matches()` 复核路径身份，根被替换/移除时安全失败（alias 拒绝），不读取
  新根、不覆盖原目录文件。测试 `export_root_identity_race` 覆盖别名检查前与别名检查后两种根替换（原目录 state 保持
  原值、输出目标保持不变）。
- **旧 P2 #4（0.5.3 仅加行上限；0.5.5 已修复）事件 JSON 完整校验**：`storage_read_event_lines()` 在回调前把整行校验为
  单个完整合法 JSON 对象（允许首尾 JSON 空白、拒绝任何非空白尾随字符，严格 UTF-8、转义/代理对、控制字符与嵌套深度
  上限），畸形行跳过并计入 `storage_read_stats_t.lines_rejected`；保留 32 KiB 行长与内嵌 NUL 拒绝。日报 alert/
  `sampling_gap` 计数不再被“合法对象 + 非 NUL 垃圾后缀”污染。测试 `event_json_validation` 覆盖合法/尾随空白/嵌套转义、
  垃圾后缀、双对象、非法 UTF-8、截断、孤立代理、深嵌套、尾随控制符、内嵌 NUL、超长行及 report 计数。
- **旧 P2 #7（0.5.5 已修复；任务条目 #6）daemon no-new-sample 采样 gap**：新增 `daemon_gap_tick_advance()` 并让
  `host_ok` 与“无新样本但健康”的 history tick 都先检查 gap 再推进 `last_healthy_mono`；`interval_seconds=30`/
  `raw_interval_seconds=5` 下停顿在下次采集到期前结束时仍记录一次 `sampling_gap`，不会在后续 tick 重复计数。测试
  `sampling_gap_no_new_sample` 含注入时钟 helper（正常 5s tick 序列无 gap、20s 停顿报一次、失败写不推进基线）与真实
  SIGSTOP daemon 集成（gap_seconds≈13.x、恰好 1 条事件、未写入多余 host 记录）。
- **旧 P2 #8（0.5.5 已修复；任务条目 #7）服务 meta 批次内存**：daemon 不再为变化身份暂存 `storage_service_meta_t`
  （4 KiB path）数组，改为紧凑 `hash + strdup(path/name)` 的有界批次（≤256 项/≤256 KiB，缓冲数组跨 tick 复用），
  达到上限即经新 `storage_meta_upsert_services_view()` 分批原子 upsert（保持 hash 去重/最后值胜出/失败重试与原子
  temp+rename 语义）；峰值内存与 4096 项不再线性 17 MB 驻留。测试 `service_meta_bounded_batch` 校验 4096 个紧凑
  view upsert 的宽松 RSS 增量（<8 MiB，ASan 下通过）、去重/非法 hash 拒绝与 300 服务 daemon 批次统计（≤256 项/≤256 KiB、
  ≥2 批、pending 清空）。
- **二进制体积（0.5.4 超 350,000 B 已记录；0.5.5 已修复）**：0.5.4 发布二进制实测 354,648 B，超过 350,000 B 目标。
  0.5.5 Makefile 启用 `-Wl,-z,pack-relative-relocs`（DT_RELR），最终发布二进制 **334,240 B**（含新增代码与显式
  hardening；低于目标 15,760 B）。A/B（同工具链）：新代码无 DT_RELR 362,840 B；DT_RELR 334,240 B；DT_RELR+LTO
  313,760 B（LTO 已测量但未启用：DT_RELR 已满足预算且构建更简单/更少风险）。DT_RELR 要求运行时 glibc >= 2.36
  （Ubuntu 24.04 为 2.39，加载器需支持 DT_RELR），旧 glibc 目标可 `make NO_DT_RELR=1` 关闭。未为省字节重写
  HMAC/SHA-256 或移除 libcrypto/ncursesw/libm。
- **显式 hardening flags**：检查当前 Ubuntu 24.04 gcc 13.3 实际 ELF 属性后，Makefile 显式固定 `-fstack-protector-strong`、
  `-D_FORTIFY_SOURCE=3`（该工具链默认级别为 3，`-U` 后重定义以保证一致性）、`-fPIE`、`-pie -Wl,-z,relro,-z,now,-z,noexecstack`；
  `readelf` 确认 PIE、GNU_RELRO、BIND_NOW、PT_GNU_STACK RW（不可执行）、DT_RELR、`__stack_chk_fail` 与 fortified imports。
- **文档护栏 + 最小 CI**：新增 `scripts/check_docs.py` 与 `make check-docs`（并入 `make test`，运行 <0.1 s）：检查
  README.md ≤150 行/≤12,000 B/单行≤160 字符、README.zh-CN.md ≤152 行/≤12,100 B/单行≤160 字符，以及 README/README.zh-CN/
  docs/*.md/CHANGELOG.md 的本地相对 Markdown 链接目标存在；失败返回非零。新增 `.github/workflows/ci.yml`（ubuntu-24.04：
  安装 `libncurses-dev libssl-dev`、`make clean && make`、`make check-docs`、带 sanitizer 的 `make test SANITIZE=1`）。
- **首次远端 CI 暴露的 report 子进程 fd 0 修复**：GitHub Actions run `52213302720` 中 `report_attempt_and_cli`、
  `daemon_integration` 与 round-11 report 测试失败，本地同命令全过；根因是 report prep/finalize 子进程关闭继承的
  stdio（0/1/2），而 GitHub runner 工作区路径组件数奇偶与本地相反，使 `storage_open_root()` 返回 fd 1、
  `report-state` 目录成为 fd 0；`report_record_read_at()` 用 `!dirfd` 把 fd 0 当成无效，导致合法日期记录被判
  corrupt、failed/unknown finalize 转换持续重试并在超时路径泄漏 finalizer 对象。现改为 `dirfd < 0`，子进程关闭
  stdio 后把 0/1/2 重定向到 `/dev/null`（不再回收为存储 fd），并新增 `report_child_fd0_record_read`（构造奇数路径
  组件数在任意主机复现）回归测试。

### 9.2 仍未修 / 未验证

- **未修（后续工程任务）**：`report.c` 等大文件拆分；可选 sanitizer 子进程覆盖扩展；真实环境验证项见第 3.2 节。
- **未验证**：DT_RELR 未在真实 glibc 2.36 主机验证（本机 glibc 2.39）；其余维护者实机项不变。`.github/workflows/ci.yml`
  已在 GitHub Actions ubuntu-24.04 远端通过（含 apt 依赖安装、构建、文档护栏与 sanitizer 全量测试）。

### 9.3 本地验证

- `make clean && make` 零警告（`-Wall -Wextra -Werror`，仅 `-lncursesw -lcrypto -lm`）；最终 `./mtrtool` 334,240 B（<350,000 B）；
  `readelf -h/-d/-l/-s` 验证 PIE、GNU_RELRO、BIND_NOW、noexec stack、DT_RELR、stack_chk 与 fortified imports；PTY/CLI 冒烟通过。
- `ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 make test` 全量通过、无 sanitizer 报告，含新增 4 项 P2 回归、
  `report_child_fd0_record_read` 与 `make check-docs`；`git diff --check` 通过、工作区干净、`docs/architecture*.md` 未改；
  CI workflow 已在 GitHub Actions ubuntu-24.04 远端通过 `build-test`；测试仅用临时目录、fixtures、fake curl、注入时钟、
  SIGSTOP 与仅测试构建生效的 barrier/env hooks。

## 10. v0.5.6（第五批）性能优化与文档真实验证

以下为分支 `ottolsq/mtrtool-perf-docs` 在 0.5.5（`main` `92168dc4d2dace5d64b5446d26f86d50f4738862`，PR #13）基础上完成的
第五批性能优化与文档更新；未做结构拆分/大文件搬迁、未改变报告内容/CSV 格式/存储格式，未做 GPT/codex 审查。

### 10.1 已实施与实测（本地 benchmark harness + fixtures/临时目录/fake helper/注入时钟）

- **磁盘拓扑识别缓存**（`collectors.c`）：按设备名+major/minor 缓存 `/sys/block` 拓扑判定（sysfs 条目 dev/ino/mtime/ctime
  每次抽样复核，5 s TTL 全量复核），并加 O(1) 槽位提示与同名不同 major/minor 基线重置；保持虚拟盘/分区/堆叠/热插拔过滤
  语义。本地实测 steady 采样：256 盘+1024 无效行 5.892 → 1.198 ms/轮（strace 92157 → 约 2.6 万 syscall 级，含 TTL
  复核；精确 26,365 次），16/128 盘分别 0.295→0.147 ms、1.830→0.610 ms。新增 `collectors_disk_topology_cache` 覆盖同名重建、热插拔、
  major/minor 变化基线重置、slaves 变化与 TTL 复核。
- **cgroup 扫描缓冲复用**（`collectors.c`）：按递归深度复用路径缓冲、复用 `io.stat` 行缓冲并改用原始 `read` 行解析
  （保留整行拒绝/内嵌 NUL/EOF 语义），复用 service 索引表重建（不再每轮 malloc/free）；`sample_services` 高水位/回收/
  top-K/迭代器/持久化语义不变。本地实测每轮采样：100/1,000/4,096 服务 2.418→1.636、27.584→18.094、106.870→72.836 ms，
  仓库代码分配次数由每轮 102/1002/4098 次降为 0；strace 180,225→168,225 syscall（1000 服务 5 轮）。新增
  `collectors_services_scratch_reuse` 覆盖高水位缩回、深层路径与重增长。
- **TUI 无变化不复制/不重绘**（`collectors.c`/`ui.c`）：新增 `collectors_ctx_collect_at_changed()`，仅在 `updated != 0`
  时复制 358 KiB 快照到 `st->snap` 并置 dirty；TUI 改为直接收集进 `st->snap`（消除每轮局部大快照 + 二次复制），移除
  无更新轮次的强制重绘，保留秒级时钟/页码/范围/暂停变化与 stale/async 结果更新。本地 20 s 空闲+慢 mount helper
  PTY 实测：CPU 60–70 → 40–50 ms（约 25–33% 降），终端输出字节 2.6–2.9 → 2.2–2.9 KB（随重绘相位波动）。
- **异步发布路径**（`collectors.c`）：`mount_probe_publish` 仅在 slot 待发布或 due 重建时才构造/比较 16 项挂载输出
  （2000 轮稳态调用 0.041→0.010 ms/轮）；GPU 按已发布值比较，相同结果不重复置 `METRICS_UPDATE_GPU`（保留首次结果、
  超时清除/变化发布）；未减少 mount 候选/未改 fork 周期（bind mount/子卷/重挂载语义风险，记录为未做项）。新增
  `collectors_gpu_publish_change`。
- **7d 历史加载增量缓存**（`storage.c`/`ui_data.c`）：按 storage 根/history 目录 dev/ino、日期文件 dev/ino/size/mtime/
  parsed_end 校验缓存，仅增量读取新增完整记录并重算窗口边界桶；根/文件 inode 替换、尾部修复、跨日、时钟回拨、
  未来记录、布局变化/未对齐时回退完整聚合；单盘历史与实时拼接行为保持。本地实测（120,961 条 host 记录，5 s 滑窗）：
  静态热态 1h/24h/7d 0.375→0.242、3.592→0.546、22.149→0.360 ms/轮；每轮追加 1 条记录时 0.407→0.278、
  3.647→0.442、23.648→0.347 ms/轮；首次冷加载约 0.5/3.8/23.5 ms。新增 `ui_history_cache_refresh`（约 30.3 万断言，
  每步与 `history_aggregate_host` 全量回退结果逐桶比对）。
- **导出元数据索引**（`storage.c`/`history.c`）：新增单次加载 `storage_meta_index_t`（first-valid-row-wins 与旧查询一致），
  `export_mount`/`export_service` 单次复用，仍走同一 pinned rootfd 与别名/根身份校验。本地实测 2000 服务/500 挂载：
  服务导出 196.969→23.814 ms、挂载导出 95.903→8.796 ms；挂载导出分配调用 450 万→9,105 次（总 3 轮）。新增
  `storage_meta_index_behavior` 覆盖畸形/重复行首行胜出与空 meta 回退。
- **版本与文档**：版本 0.5.6（common.h/README/help/CHANGELOG/测试同步）；README 预算与 `make check-docs` 通过；发布二进制
  **346,528 B**（≤350,000 B；较 0.5.5 的 334,240 B 增加新增代码 12,288 B）。

### 10.2 未实施 / 未验证

- **未实施**：mount 候选去重/减少探测（保留 `/proc/mounts` 全部候选与 fd 校验语义）；GPU 查询周期调整（保持 2 s 与超时
  行为）；UI 单盘历史增量缓存（单盘 7d 聚合仍按 5 s 重读，当前 `ui_history_load_disk` 行为保持）；磁盘/服务等其余大文件
  结构拆分留待下一批独立 PR。
- **未验证**：以上基准均为本地 fixtures/fake helper/注入时钟与 2 核沙箱实测，不构成维护者主机实机性能数据（主机仍运行
  0.4.0）；真实 7d 历史量下的 TUI 主线程延迟、真实恶意/热插拔磁盘、真实磁盘拓扑与长期缓存稳定性、真实 systemd 新 unit
  沙箱与 7 天留存清理（12-30 左右到点）均待维护者实机复核。

## 11. v0.5.7（第六批）模块结构重构

以下为分支 `ottolsq/mtrtool-refactor` 在 0.5.6（`main` `b6e58a73d13c5c0df209915ee2c06ab672287a15`，PR #14）基础上完成的
纯结构重构；只做代码搬迁、模块边界整理与最小内部头文件/符号可见性调整，未改变对外行为、CLI、配置、存储/事件格式、
日志/文案、TUI 输出、状态机语义或性能特征，未做 GPT/codex 审查。

### 11.1 已完成拆分（按职责，前后行数）

- `report.c` 6,390 → `report.c` 623（CLI/`report_attempt`/启动对账/对外 API 与调度）、`report_generate.c` 1,027
  （报告数据读取/聚合/文本渲染）、`report_state.c` 2,076（日期记录/legacy `report.pending`/receipt/回填与状态转换）、
  `report_async.c` 2,695（async prep/send/finalize 生命周期与 IPC/锁 fd），以及私有 `report_internal.h` 144。
- `storage.c` 4,463 → `storage.c` 1,822（根目录身份/锁/清理/原子写/公共入口）、`storage_codec.c` 340（定长二进制
  header/记录编解码/哈希/日期路径）、`storage_history.c` 834（历史记录追加/读取/列举）、`storage_meta.c` 835
  （mounts/services TSV、meta upsert/索引）、`storage_events.c` 693（事件 JSONL 与 state 文件），以及私有
  `storage_internal.h` 80。
- `collectors.c` 3,605 → `collectors.c` 1,264（上下文/调度/发布/CPU/内存/网络/GPU/负载）、`collectors_cgroup.c` 888
  （cgroup v2 服务扫描/指标/顶层快照与迭代器）、`collectors_disk.c` 1,257（diskstats/磁盘拓扑缓存/磁盘使用/mount probe），
  以及私有 `collectors_internal.h` 296。
- `daemon.c` 1,846 → `daemon.c` 790（主循环/锁/调度/告警分发/关停）、`daemon_history.c` 998（事件队列/历史写入与清理/
  服务 meta 批量），以及私有 `daemon_internal.h` 135。
- `ui.c` 2,379 → `ui.c` 1,018（主循环/输入/header/状态栏/help/启动页）、`ui_draw.c` 1,300（绘制原语/图表网格/面板/
  页面绘制），以及私有 `ui_internal.h` 119。

### 11.2 边界保持与未拆分项

- 公开头文件 `report.h`/`storage.h`/`collectors.h`/`daemon.h`/`ui.h` 的对外 API、结构体与语义保持不变，共享内部声明只
  放入新的私有 `*_internal.h`；跨文件内部非 static 符号保留并统一模块前缀（`report_state_*`、`storage_*`、
  `collectors_*`、`daemon_*`、`ui_draw_*`），其余尽量保持 static。Makefile 仍以 `src/*.c` wildcard 自动纳入新文件，
  依赖仍只有 `-lncursesw -lcrypto -lm`；`docs/architecture*.md` 未改。
- **未拆分**：`feishu.c` 1,985、`history.c` 1,298、`ui_data.c` 1,086 及其他 800–1,000 行模块留待后续按需拆分；本次
  已显著降低最大单文件规模（6,390 → 2,695 行）。

### 11.3 本地验证

- 版本号 0.5.7（`common.h`/README/help/CHANGELOG/测试断言同步；README 预算与 `make check-docs` 通过）。
- `make clean && make` 零警告（`-Wall -Wextra -Werror`），发布二进制 346,528 B（≤350,000 B，与 0.5.6 相同）；
  `ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 make test` 全量通过（117 tests，0 failures，无 sanitizer
  报告）；`git diff --check` 通过、工作区干净、无真实密钥；测试仅用临时目录/fixtures/fake curl/注入时钟。
- 只做本地与 GitHub Actions `build-test` 验证；远端 CI run 结果记录在 PR 中。未做 GPT/codex 审查。

> **0.5.11 取代说明：** 第 12、13、14 节中关于 prep 子进程自行获取 `report.lock`、`SCM_RIGHTS` lock/root fd 交接、
> `report_try_recv_lock_fd()`/`report_prep_ensure_lock()`、`LOCK_FD_TRUNCATE`/`PREP_SKIP_LOCK_FD`/
> `PREP_LOCK_FD_DELAY_MS` 测试 hook、curl stdout 16 字节滚动尾标猜测 HTTP 状态、以及 4 槽 detached 事件 helper
> PID 跟踪等内部实现描述均已被 0.5.11 的父进程全程持锁 + pinned root、有界终态/异步事件队列、HTTP 状态与响应体
> 独立 FD 解耦设计取代（见第 15 节）；这些旧节保留为历史记录，不再代表当前实现。CLI、配置项、`report-state/YYYY-MM-DD`、
> `report.pending`、`report.lock` 独占语义以及事件/归档/receipt/state 格式与兼容行为保持不变。

## 12. v0.5.8（第七批）0.5.7 只读复审发现项修复

以下为分支 `ottolsq/mtrtool-rereview-fixes` 在 `main` `02f9f3bbe00af8bd7b7c6fa4cf267ce9ce142b22`（0.5.7，PR #15）基础上完成的修复；来源为 GPT 只读复审 0.5.7 报告，确认 2 个 P1 + 3 个 P2 + 3 个 P3。**未做 GPT/codex 审查**；`docs/architecture*.md` 未改；版本号 0.5.8；二进制仍为 346,528 B（≤350,000 B）。**该批随后被 0.5.8 只读复审指出残留/衍生问题，已在 0.5.9 修复（见第 13 节）；本节中关于失败分类的绝对化表述由第 13.1 节统一更正。**

### 12.1 已修复项（逐条对应第 1 节与复审报告）

- **P1 不确定投递不再被判可重试失败**：`feishu.c` 中 curl 退出码 80（SSL shutdown）从“确定失败”列表移除；
  HTTP 状态仅明确 4xx 拒绝（408 除外）视为确定未送达，5xx 网关/上游错误与 3xx/1xx 归为不确定；200 响应仅完整
  JSON 且数值非零 `code`/`StatusCode`（如 11232/19006）为明确业务拒绝。**（0.5.9 更正：连接前明确失败——如
  curl exit 6/7/35/60 的 DNS/连接/TLS setup 在发送请求前失败——同样保留为确定可重试 `failed`；只有发送后/
  超时/空响应/TLS shutdown/HTTP 3xx/5xx 等不确定场景才是 `unknown`。0.5.10 明确：HTTP 状态完整且
  curl 正常退出时，有效 4xx（408 除外）优先判 `failed`，不受响应体 NUL/超长/不可解析影响；状态缺失/截断仍
  `unknown`。0.5.11 改为独立 FD 输出状态与响应体后仍保持该口径。）** 手动 `report --send`、daemon 正常轮询与
  关停取消三入口共用 `feishu_last_failure_definite()`，不确定结果统一写入 `status=unknown`、不自动重发并返回
  `pending_unconfirmed`。旧 HTTP 500 测试已改为期望 `unknown`；新增 fake curl 覆盖 502/504/curl exit 80/超时/
  空响应/部分 JSON 与 11232 重试成功，并验证 CLI 退出码/提示、同日记再次发送被抑制与 daemon 不重试。
  本节**更正**第 8.1 节旧描述“明确非 2xx HTTP 即 failed”：明确 4xx（408 除外）拒绝与连接前已确认未发送的失败
  算确定失败，3xx/5xx/1xx 等不确定场景归 unknown。
- **P1 prep 异常退出不绕过 `report.lock`**：测试 hook 移至锁 fd 交接之前（`MTRTOOL_TEST_PREP_EXIT_BEFORE_HEADER`，
  仅测试构建生效）；父进程未确认持有 `report.lock` 时 `report_prep_ensure_lock()` 先尝试重新取得同一把非阻塞锁，
  成功才启动 `PREP_FAILED` finalizer，否则只在结果/日志记录诊断并释放本地状态，不读写日期记录。新增并发测试：
  prep 在交接前退出，同时手动 `report --send` 持锁提交 `intent`/`delivered`，验证父进程不无锁覆盖、证据保持
  `delivered`、重启后同日不重发。
- **P2 关停持久化确认、预算与泄漏**：finalizer 日期记录在 `renameat` 后只有目录 `fsync` 成功才发送 stage-4 持久化
  确认；关停只接受该确认（或完整 proof/done），不再仅凭重读可见记录判成功。移除了父进程同步持久化回退：finalizer
  启动失败在约 100 ms 有界重试后返回 `STORAGE_ERR_IO`（daemon 退出 1）并保留磁盘 intent/证据；总等待预算约 3 s
  （含事件收尾预算）；所有失败/终止出口都释放 finalize 分配与 fd（LSan 无泄漏）。新增目录 `fsync` 失败/延迟超过
  预算、finalizer 启动失败叠加慢 `fsync`、失败出口 LSan 与预算测试；旧“同步兜底成功”测试更新为安全失败语义。
  本节**更正**第 8.1 节旧描述“同步关停兜底持久化”：0.5.8 起父进程不再同步写日期记录。
- **P2 恒定 GPU 读数保留实时曲线**：每次完成的 GPU 观测（含相同数值）都推进 `gpu_timestamp` 并置
  `METRICS_UPDATE_GPU`，ring 持续有新样本；TUI 对仅 GPU 且可见值未变的样本不单独重绘（保留性能优化）；
  真实探测失败/超时清空字段并写入 NAN 缺口。更新 `collectors_gpu_publish_change` 旧时间戳断言，新增恒定 fake GPU
  超过一个显示窗口仍有曲线样本及失败产生缺口的测试。
- **P2 关闭 stdin/stdout/stderr 时 curl 通道正常**：`job_start()` 在子进程安装目标 fd 前先把配置/载荷/输出/错误
  源 fd 以 `F_DUPFD_CLOEXEC` 移到 ≥8，再 `dup2` 到 0–3 并显式清 `FD_CLOEXEC`，关闭源 fd 与所有 ≥4 的父进程 fd。
  新增测试分别在 fork 子进程关闭 fd 0/1/2 后发送，fake curl 均读到配置（`-K -`）与 `/dev/fd/3` 载荷并成功。
- **P3 有界流式行长与导出元数据索引**：新增 `util_read_line_bounded()`/`util_read_line_clean()`（排空超长行、保留
  NUL/行长上限语义），config、JSONL 事件、state、mounts/services TSV 改用它，避免 `getline` 先把畸形大行整行读入
  RSS；mounts/services 元数据解析改为逐行流式且批量索引设行数/字节上限（默认 4096 行 / 2 MiB，超限返回错误并由
  `history.c` 回退到按 key 查询），单 series 导出始终按需查询不加载整张元数据表。新增 2 MiB 超长行（config/
  events/state/TSV）跳过/后续有效行测试、单/多 series 导出与索引上限回退 CSV 逐字节一致测试、索引边界测试。
- **P3 自定义 storage dir 与 systemd `ProtectSystem=strict`**：在 `systemd/mtrtool.service` 头部与 `ReadWritePaths`
  注释、README/README.zh-CN 和 `docs/implementation.md` 说明 `[storage] dir` 或 `MTRTOOL_STORAGE_DIR` 指向
  `/var/lib/mtrtool` 之外时需通过 unit drop-in 增加 `ReadWritePaths=<dir>`（或调整 `StateDirectory`），目录归属
  `User=ubuntu` 且 `0700`；**默认 unit 加固保持不变**。未安装系统 unit 实机验证（见 12.3）。
- **P3 Makefile 测试 CLI 头文件依赖**：`-include` 纳入 `$(TEST_MAIN_OBJ:.o=.d)`（`build/test_obj/main.d`）；实测先构建
  `build/mtrtool_test` 后 `make -n -W src/common.h build/mtrtool_test` 会重编 `build/test_obj/main.o`。
- **文档/版本**：版本号升级 0.5.8（`common.h`/`i18n.c help.about`/README/测试断言同步）；更新 `docs/implementation.md`、
  `docs/testing.md`、`CHANGELOG.md`、本文件；移除“无未决 P1/P2/P3”“同步关停兜底”等过度陈述；README 预算与
  `make check-docs` 保持通过。

### 12.2 本地验证（最终候选提交、干净工作区）

- `make clean && make`：零警告（`-Wall -Wextra -Werror`），链接仅 `-lncursesw -lcrypto -lm`；发布二进制 **346,528 B**
  （≤350,000 B；与 0.5.6/0.5.7 相同）。
- `ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 make test`：全量通过（121 tests，约 37.2 万 checks）、
  0 failures、无 sanitizer/LSan 报告（含新增 0.5.8 回归测试）。
- `make check-docs` 通过；`git diff --check` 通过；`docs/architecture*.md` 未改；无真实密钥；工作区干净；
  新分支正常 push 并创建 PR；等待 GitHub Actions 新 run `build-test` SUCCESS（run id/URL 记录在 PR 正文）。
- `make -n -W src/common.h build/mtrtool_test` 验证 `build/test_obj/main.o` 重编。

### 12.3 残余风险与未验证项（如实记录）

- **关停持久化仍不是无条件的“3 秒完全保证”**：其为有界等待（约 3–3.3 s，受调度/慢速存储与事件收尾预算影响）；
  目录 `fsync` 卡住/失败时关停会返回 `STORAGE_ERR_IO` 并由 daemon 退出 1，保留最后持久化记录（可能是可见但未确认的
  `delivered` 等），运维需按第 7 节人工规则核实；真实慢 `fsync`/掉电/文件系统故障只用测试 hook 模拟，未在维护者
  主机做内核级故障注入。finalizer 启动失败时父进程不会同步补写，因此该次状态转换可能停留在 `intent`，恢复正常后
  仍需人工核实（这是保守取舍，不是自动重发）。
- **真实 Feishu/systemd/GPU/7d 未实测**：502/504/exit 80/11232 等分类仅由 fake curl 验证，真实飞书网关行为、真实
  网络 TLS shutdown 与真实 systemd 关停时序仍待维护者实机确认；自定义 storage dir 的 unit drop-in 仅文档说明与
  离线 `systemd-analyze verify` 检查，未实际安装运行；GPU 恒定/失败曲线仅由 fake `nvidia-smi` 验证，真实 NVIDIA/AMD
  硬件与热插拔未测；7 天留存与 7d 长时间历史仍待真实运行。
- **0.5.7 复审项未做独立外审**：按要求不做 GPT/codex 审查；本批修复与测试由实现者自检完成，结论仅代表本地
  sanitizer/CI 证据，最终放行建议由维护者复核。

## 13. v0.5.9（第八批）0.5.8 只读复审发现项修复

以下为分支 `ottolsq/mtrtool-rereview-fixes` 在 `52045961785f4a9f73ec77735ae7ef5ed36fba53`（0.5.8）基础上完成的
修复；来源为 GPT 只读复审 0.5.8 报告，确认 1 个 P1（active-root 身份交接）、1 个 P2（正常 finalizer 持久化/
启动/子进程死亡无终态）、1 个 P3（stage-4 后关停等待）以及失败分类契约/文档不一致（按 P3 处理）。**未做
GPT/codex 审查**；`docs/architecture*.md` 未改；版本号 0.5.9。

### 13.1 已修复项

- **P1 active-root 身份随 `report.lock` fd 交接**：prep child 在交接时把锁 fd 与已固定验证的 storage root
  dirfd 一起经 `SCM_RIGHTS` 发送（新增 `storage_lock_dup_root_fd` / `storage_active_root_adopt` /
  `storage_active_root_dup_fd` / `storage_active_root_release`），父进程接收时注册/refcount 该 active root
  身份（与 daemon 全生命周期 `<dir>/lock` registration 同 refcount，释放时保留 daemon registration）；
  prep child 交接后保留自己的 active-root registration 直至退出。finalizer 启动时取得 pinned root dirfd 并
  在 finalizer 子进程中固定为 fd 4，日期记录 load/write/fsync/rename 全部改为 `report_record_*_at()` 走该
  dirfd，receipt/state 收尾也使用 `storage_state_save_at()` + pinned root fd，不再按路径重新解析到新 root；
  释放路径关闭 lock fd、duplicate dirfd 与 active-root 引用，无 fd/内存泄漏。测试：在 prep intent barrier
  后分别用 rename+新建目录、rename+symlink 替换 storage root，验证 delivered 日期记录/receipt 写入原 root、
  新 root 无污染、锁可重新获取且 active root 已释放；另验证 daemon 长期 registration 在报告周期后仍保留。
- **P2 正常 finalizer 有界终态**：finalizer 日期记录写入/目录 fsync 重试改为有界时间预算（约 2 s，50 ms 间隔），
  超限后发送显式 `durable_failure` 终态消息并 best-effort 记录 `storage_error` 事件；保留磁盘上已有
  `intent`/证据、不写无依据成功。父进程正常轮询对 finalizer 启动失败（约 3 s 预算，100 ms 间隔）、子进程
  未持久化即反复退出（最多 8 次/约 3 s）、整个 finalize 阶段（约 5 s）均设上限；达到上限后进入显式
  durable-failure 终态：best-effort 记录诊断事件、释放 `report.lock`、清除 `in_flight`/phase、设置
  `res.durable_failure`/`res.state_save_failed`/`res.pending_unconfirmed` 与错误文本，并对该日期在 ctx 内抑制
  自动重试；后续日期/手动发送不被阻塞。关停路径保持 0.5.8 的有界约 3 s 等待与 exit 1 语义。测试：永久目录
  fsync `EINVAL` 失败、只读 `report-state` 目录、finalizer 启动持续失败（100 次）、finalizer 子进程持续退出
  （`MTRTOOL_TEST_FINALIZE_CHILD_EXIT`）均在有限时间内结束、释放锁、保留 intent/证据/无 fd 泄漏，并验证
  次日 async 与手动发送可继续。
- **P3 stage-4 后关停及时退出**：`report_cancel_finish_finalize()` 等待条件加入 `record_ready`；收到 stage-4
  durable 日期记录确认后不再等待完整关停预算，仅为 receipt/state 非关键收尾保留约 1 s 有界宽限期，随后安全
  中止并释放 finalizer 对象/fd；状态一致性仍由 stage-4 的目录 fsync 后记录保证。测试：stage-4 后注入 6 s
  慢 receipt，关停取消在约 1 s 有界时间内返回成功并保留 delivered 记录；0.5.8 关停测试保持通过。
- **P3 失败分类契约统一**：明确并统一口径为——**保留连接前明确失败为确定可重试 `failed`**（如 curl exit
  6/7/35/60 的 DNS/连接/TLS setup 在请求发送前失败，以及 exit 4/43/48/126/127 等本地 setup/launch 失败）；
  **明确拒绝为 `failed`**（HTTP 4xx 除 408——0.5.10 明确须 curl 正常退出且 HTTP 状态完整，0.5.11 起状态来自
  stdout `-w %{http_code}`、body 在 `/dev/fd/4`，完整 4xx 优先于响应体校验，NUL/超长/不可解析 body 不影响；
  完整 JSON 数值非零业务码如 11232/19006）；**发送后/超时/空响应/
  截断/畸形响应/TLS shutdown（exit 80）/HTTP 3xx/5xx/1xx 等不确定为 `unknown`**。`feishu.c`/`feishu.h` 注释、
  CHANGELOG、known-issues、implementation、既有测试注释与新测试期望统一为该精确表述；删除“只有 4xx/business
  才 failed”的误导性绝对说法。新增 fake-curl 覆盖 HTTP 400（failed）、408/302（unknown）、curl exit
  6/60（failed）、exit 56（unknown）、业务码 19006（failed）。
- **文档一致性**：更新 `docs/known-issues.md`（本第 13 节与第 1/2/12 节摘要）、`CHANGELOG.md`、
  `docs/implementation.md`、`docs/testing.md`、README/README.zh-CN 为 0.5.9 状态；如实保留残余风险，不再出现
  “全部 P1/P2 已修复/无条件保证”等表述；`docs/architecture*.md` 保持逐字未改。发布构建启用 release-only
  `-flto=auto`（测试对象保持原 sanitizer 构建），使二进制回到体积预算内。

### 13.2 本地验证（最终候选提交、干净工作区）

- `make clean && make`：零警告（`-Wall -Wextra -Werror`），仅链接 `-lncursesw -lcrypto -lm`；发布二进制
  **330,144 B**（≤350,000 B；release-only LTO）。
- `ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 make test`：125 tests、377,763 checks 全过、
  0 failures、无 sanitizer/LSan 报告（含新增 4 组 0.5.9 回归测试）。
- `make check-docs` 通过；`git diff --check` 通过；`docs/architecture*.md` 未改；无真实密钥；工作区干净；
  正常 push 更新 PR #16，等待 GitHub Actions 新 run `build-test` SUCCESS（run id/URL 记录在 PR 正文）。

### 13.3 残余风险与未验证项（如实记录）

- **真实 Feishu/TLS/网络仍只由 fake curl 验证**：HTTP 4xx/408/3xx/5xx、业务码 11232/19006、curl exit 6/7/
  35/56/60/80 等分类逻辑与测试通过，但真实飞书网关/代理/TLS shutdown/重定向行为未实测；真实发送后的不确定
  结果仍按保守 `unknown` 处理，需要人工核实。
- **持久化/掉电与慢 fsync 未做内核级验证**：有界重试与 durable-failure 终态由故障注入 hook、只读目录和慢
  receipt/fsync 测试覆盖，未在维护者主机做真实 EIO/只读挂载/掉电/内核级慢 fsync 故障注入；正常路径达到预算
  后是保守失败（保留已有证据并抑制该日期自动重试），不保证任何情况下自动恢复或自动重发；关停仍有界等待
  约 3 s 而非无条件保证。
- **真实 GPU、7d 留存、真实 TTY/systemd 关停时序仍未实测**：GPU 恒定/失败曲线仅由 fake `nvidia-smi`
  验证；7 天留存与 7d 长历史、真实 NVIDIA/AMD 硬件与热插拔、真实 systemd 关停时序、自定义 storage dir
  drop-in 实机安装仍未验证；这些残余缺口与 0.5.8 第 12.3 节一致。
- **0.5.8 复审修复未做独立外审**：按要求不做 GPT/codex 审查；本批修复与测试由实现者自检完成，结论仅代表
  本地 sanitizer/CI 证据，最终放行建议由维护者复核。

## 14. v0.5.10（第九批）0.5.9 只读复审发现项修复

以下为分支 `ottolsq/mtrtool-rereview-fixes` 在 `f793266c746dbd269e254a4420868eecbe355b3d`（0.5.9）基础上追加的
修复；来源为 GPT 只读复审 0.5.9 报告（`/home/ubuntu/.orca/bots/bot-architect/temp/codex-rereview-0.5.9-report.md`），
确认 1 个 P1（`SCM_RIGHTS` 部分接收泄漏 `report.lock`）、2 个 P2（终态诊断同步事件 I/O 卡 daemon 主循环、日期
记录读错被当作持久化完成）与 1 个 P3（HTTP 4xx 与响应体校验优先级），并处理默认 `make check-docs` 在只读/受限
环境疑似 core dump 的编译器探测问题。**未做 GPT/codex 审查**；`docs/architecture*.md` 保持逐字未改；版本号 0.5.10。

### 14.1 已修复项

- **P1 `SCM_RIGHTS` 部分接收/多余 fd 泄漏 `report.lock`**：`report_try_recv_lock_fd()` 先把所有 cmsg 中已安装的
  fd 收集到有界数组，再校验消息；任何 `MSG_CTRUNC`/`MSG_TRUNC`、缺失/多余/非法 cmsg、非 1 字节载荷、负 fd 或已
  持有锁 fd 的重复交接都会先关闭全部已接收 fd（包括内核在 `MSG_CTRUNC` 前安装的第一个 lock fd）并拒绝交接，
  不会只关 socket 而把已安装 fd 留在进程里；只有校验通过的完整两 fd（lock + pinned root）才调用
  `storage_active_root_adopt()`，失败路径不产生 active-root 残留且 `report.lock` 可立即重新取得。测试
  `report_lockfd_partial_receive_0510` 在独立子进程用 `RLIMIT_NOFILE=5` 仅留一个可用 fd 槽位，由单独 sender
  子进程发送真实 `report.lock`+root fd，触发内核安装第一个 fd 并置 `MSG_CTRUNC`（真实部分接收），断言接收端
  拒绝、已安装 fd 槽位关闭、active-root 无残留、锁可重新获取且无 fd/LSan 泄漏；另一模式发送 3 个 fd（多余 fd）
  验证全部关闭。现有完整接收截断/跳过 hook（`MTRTOOL_TEST_LOCK_FD_TRUNCATE`/`PREP_SKIP_LOCK_FD`）继续通过。
- **P2 终态诊断事件磁盘 I/O 移出 daemon 主循环**：新增短生命周期事件 helper 子进程（重置信号、stdio 重定向
  `/dev/null`、关闭包括父进程 `report.lock` 在内的全部继承 fd 后调用 `storage_event_append`）。
  `report_event`/`report_state_save_error_event`/`report_delivery_event` 在同步/CLI/子进程路径最多等待 250 ms；
  超时即杀/回收 helper 并输出本地化降级警告（`report.warn.event_dropped`），保留内存/持久化状态继续运行。daemon
  正常轮询的 durable-failure 终态改用 `report_state_save_error_event_spawn()` 分离提交，并把 pid 记入
  `report_async_t.event_pids`，在 `report_async_poll`/`maintenance`/`begin` 非阻塞回收、关停在 100 ms 有界宽限后
  杀/回收并记录降级；主循环不再因 `storage_error` 事件的尾部修复/`fsync` 阻塞。测试 hook 新增
  `MTRTOOL_TEST_EVENT_FSYNC_DELAY_MS` 与运行时可变的 `MTRTOOL_TEST_EVENT_FSYNC_DELAY_FILE`（≤30 s）。测试
  `report_event_offload_0510` 覆盖：正常轮询 durable-failure 叠加 5 s 慢事件 fsync 仍在既有预算内返回、事件
  helper 分离且关停有界回收（intent 保留、无 fd 泄漏）；独立 CLI `report --send` 叠加 5 s 慢事件 fsync 在 3 s
  内退出 1 并记录降级/staged failed；daemon 在 30 s 慢事件 fsync 下终端 `storage_error` helper 阻塞期间采样历史
  持续增长、SIGTERM <1.5 s 退出 0、记录降级并释放锁；现有事件/告警队列/持久化测试保持通过。
- **P2 日期记录读错不再被确认成持久化完成**：`report_record_transition_failed_impl()` 与
  `report_record_transition_unknown_impl()` 严格区分 `OK`/`CORRUPT`（确定损坏，返回 `STORAGE_ERR_CORRUPT` 并保留
  原记录，不覆盖、不重试）/`IO`（可重试读错，返回 `STORAGE_ERR_IO` 并带诊断）/更强记录（`delivered`/`unknown`/
  受保护 `intent`/更新的 attempt 语义不变）。finalizer 只有在转移真正持久化成功后才发送 stage-4；`IO` 在约
  2 s 记录预算内按 50 ms 重试，瞬时恢复后正确写出 `failed`/`unknown`，预算耗尽或确定损坏则发送
  `durable_failure`（不发送 stage-4）并在正常轮询进入保守终态、在关停返回 `STORAGE_ERR_IO`（不误报成功），
  磁盘 `intent`/证据原样保留且锁被释放。测试 hook 新增 `MTRTOOL_TEST_RECORD_READ_FAIL_COUNT`（`>0` 前 N 次、
  `<0` 永久）与 `MTRTOOL_TEST_RECORD_READ_ERRNO`。测试 `report_record_read_io_0510` 覆盖瞬时 1/3 次读错恢复为
  `failed`（含 state/backoff 与锁释放）、永久读错在预算内进入正常轮询 durable-failure（保留 `intent`、不出现
  `delivered`/`failed`、无 fd/LSan 泄漏）、关停永久读错返回 `STORAGE_ERR_IO` 保留 intent、关停瞬时读错恢复并写
  `unknown`；既有 corrupt/stronger-record 语义回归通过。
- **P3 HTTP 4xx 与响应体校验优先级**：`feishu.c` 对 stdout 维护独立的 16 字节滚动尾部（不受 4095 字节 body
  捕获上限影响），从尾部解析完整 `\n%{http_code}` 状态尾标；curl 正常退出时的判定顺序改为：状态缺失/尾标截断/
  不可信 → `unknown`；完整有效 HTTP 4xx（408 除外）→ 确定可重试 `failed`，不再受响应体 NUL、超长或不可解析
  影响；408/1xx/3xx/5xx → 按既有规则 `unknown`；2xx 仍需无 NUL、未超捕获/解析上限且为完整合法 JSON 数值零
  `code`/`StatusCode` 才成功，完整 JSON 数值非零业务拒绝对应 `failed`。未改变 curl 参数、环境白名单或子进程
  fd 卫生。`feishu.h` 注释与文档已同步精确优先级。测试 `feishu_http4xx_priority_0510` 覆盖 HTTP 400+NUL body
  与 HTTP 400+5000 字节超长 body 均为 `failed`、HTTP 400+截断状态尾标为 `unknown`、HTTP 500+NUL body 为
  `unknown`、HTTP 200+超长/NUL body 为 `unknown`；`feishu_classification_contract_059` 既有用例不回归。
- **`make check-docs` 不依赖编译器探测**：Makefile 的 `SANITIZE` 自动探测改为惰性求值，仅在 `test`/
  `build/test_unit`/`build/mtrtool_test` 目标被请求时执行；`check-docs`、release 构建与 `clean` 不再调用
  `$(CC)` 探测，`make test` 仍自动探测 sanitizer（支持时启用，否则安全回退 plain）。在干净环境的本地
  `make check-docs` 默认调用 **未能复现** 复审报告的 `Aborted (core dumped)`（本机 gcc 13.3 探测正常）；已用会
  `kill -ABRT $$` 的假 `CC` 验证 `make check-docs` 与 `make -n all` 完全不调用编译器探测，且默认 `make -n test`
  仍会得出启用 sanitizer 的编译命令。该报告的环境相关 core dump 根因未能在本机复现，此改动从结构上消除了
  `check-docs` 对编译器的依赖触发路径。
- **版本/文档**：版本号升级 0.5.10（`common.h`/`i18n.c help.about`/README/README.zh-CN/CHANGELOG/测试断言）；
  `docs/implementation.md`、`docs/testing.md` 同步新行为与测试；修正前文关于 HTTP 失败分类的绝对化表述并补充
  4xx 优先条件；`docs/known-issues.md` 增加本节；README 预算与 `make check-docs` 保持通过；`docs/architecture*.md`
  未改。

### 14.2 本地验证（最终候选提交、干净工作区）

- `make clean && make`：零警告（`-Wall -Wextra -Werror`），仅链接 `-lncursesw -lcrypto -lm`；发布二进制
  **334,240 B**（≤350,000 B；release-only LTO）。
- `ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 make test`：129 tests、382,045 checks 全过、
  0 failures、无 sanitizer/LSan 报告（含新增 4 组 0.5.10 回归测试）。
- `make check-docs` 默认调用通过（README.md 150 行/11995 B/单行≤160，README.zh-CN.md 148 行/12097 B/单行≤160；
  使用 aborting `CC` 包装脚本同样通过）；`git diff --check` 通过；`docs/architecture*.md` 未改；无真实密钥；
  工作区干净；正常 push 更新 PR #16，等待 GitHub Actions 新 run `build-test` SUCCESS（run id/URL 记录在 PR 正文）。

### 14.3 残余风险与未验证项（如实记录）

- **真实 Feishu/网络仍只由 fake curl 验证**：4xx 优先/超长/NUL/截断尾标与既有 408/3xx/5xx/业务码/curl exit
  分类仅由 fake curl 与自定义 shell 脚本验证；真实飞书网关/代理/TLS/重定向与真实响应体异常组合未实测，真实
  发送结果不确定时仍按保守 `unknown` 处理并需人工核实。
- **事件 helper 与持久化故障注入仍非内核级验证**：慢事件 fsync/锁通过 hook/文件延迟与 flock 注入；未在维护者
  主机做真实慢盘/只读挂载/掉电/内核级 I/O 错误验证。诊断事件在 250 ms 同步预算或关停 100 ms 宽限内未完成时会
  被丢弃并记录降级警告（关键持久化状态/证据仍按既有事务路径保留，不保证诊断事件必达）；最终状态在预算耗尽时
  仍为保守失败，不保证自动恢复或自动重发。
- **`make check-docs` core dump 未能复现**：复审环境中默认 `make check-docs` 的 `Aborted (core dumped)` 在本机
  干净环境与 aborting-CC 验证下均未复现；已消除该目标对编译器探测的依赖，但若异常来自环境/工具链其他路径，
  仍需在复现环境确认。
- **真实 GPU、7d 留存、真实 TTY/systemd 关停时序仍未实测**：与第 12.3/13.3 节一致；`SCM_RIGHTS` 部分接收用
  真实内核 `RLIMIT_NOFILE` 触发验证，但未在维护者主机做真实 systemd 停止/低 fd 上限组合验证。
- **0.5.9 复审修复未做独立外审**：按要求不做 GPT/codex 审查；本批修复与测试由实现者自检完成，结论仅代表本地
  sanitizer/CI 证据，最终放行建议由维护者复核。

## 15. v0.5.11（第十批）日报状态机简化锁交接/有界终态重设计 + 0.5.10 终审发现修复

以下为分支 `ottolsq/mtrtool-rereview-fixes` 在 `9293311636d1d7d40f31922de2ff536018069d6a`（0.5.10）基础上追加的
修复；来源包括维护者选择的方案 ②（`report_async` 状态机“父进程全程持锁 + 有界终态”小范围重设计）与 GPT 只读终审
0.5.10 报告（`/home/ubuntu/.orca/bots/bot-architect/temp/codex-rereview-0.5.10-report.md`）。**未做 GPT/codex 审查**；
`docs/architecture*.md` 保持逐字未改；版本号 0.5.11。

### 15.1 设计变更与已修复项

- **锁所有权重设计（A：父进程全程持有 `report.lock` 与 pinned storage root）**：
  - `report_async_begin()` 由同一次 attempt 的父进程（daemon 主循环/CLI）在启动 prep 前直接
    `storage_report_lock_acquire()`（daemon 非阻塞有界尝试；手动 `report --send` 仍等待至多 5 s），并由
    active-root 注册同时持有验证过的 pinned root dirfd（dev/ino 与 lock 所在 root 一致），直到日期记录到达确定
    终态（delivered/unknown/failed durable proof 或明确 durable-failure）才释放；失败/超时/关停路径全部释放。
  - 取消整个 `SCM_RIGHTS` lock/root fd 交接骨架：删除 socketpair、`report_send_lock_fd()`、
    `report_collect_cmsg_fds()`、`report_try_recv_lock_fd()`、`report_prep_ensure_lock()`、prep control pipe/
    lock-holder 路径、`report_test_recv_lock_fd()` 以及 `MTRTOOL_TEST_LOCK_FD_TRUNCATE`/`PREP_SKIP_LOCK_FD`/
    `PREP_LOCK_FD_DELAY_MS` hook。prep/finalize 子进程不再接收或回传锁 fd/root fd，只继承一份 pinned root dirfd
    （fd 4），其余继承 fd（含父进程 lock fd）在子进程 sanitize 中关闭；`PR_SET_PDEATHSIG` + 父进程崩溃/子进程异常
    退出时内核随 fd 关闭释放锁，不遗留持锁。
  - prep 子进程使用继承的 pinned root 执行 `storage_state_load_at()`、`report_reconcile_locked_at()`（receipt/事件
    扫描/state save 均用 `storage_read_event_lines_at()`/`storage_state_save_at()`）、
    `report_legacy_backfill_proofs_at()`、`report_record_decide_at()`、`report_archive_write_at()`、
    `report_record_write_at()`；finalize 子进程使用 pinned root 执行 record/receipt/state 读写，**失败分支兼容
    `state` 也改为 `storage_state_save_at()`**（修复 0.5.10 终审失败分支按路径重解析导致 `state_save_failed` 的
    问题）；手动 `report --send` 同样使用 pinned rootfd。prep 不再等待父进程 control pipe，写出有界结果管道
    后即退出（简单无锁 fd 协议，CLOEXEC/关闭/失败路径清理，无泄漏）。
  - 关键回归：并发手动 `report --send` 在异步报告持锁期间被串行化（等待后看到 delivered 拒绝重复，curl 仅一次，
    `report_prep_handoff_lock_race`）；root 在 attempt 期间被 rename/symlink 替换时日期记录/归档/兼容 state 仍写入
    原 pinned root（覆盖 generate 后成功分支与 prep intent 后 HTTP 400 失败分支，`report_pinned_root_and_http400_0511`）；
    低 `RLIMIT_NOFILE`/fd 不足不再导致无锁写入或锁泄漏（`report_lock_ownership_low_fd_0511`）；父进程 SIGKILL 后
    锁可重新获取（既有 daemon 测试 28）与子进程异常退出终态/无泄漏（既有 finalize 测试）。
- **有界终态与异步诊断事件（B）**：
  - prep 增加运行期预算（默认 5 s，测试可注入 `MTRTOOL_TEST_PREP_BUDGET_MS`）：超时由父进程 SIGKILL 并回收，
    随后在有界 finalizer 子进程中以 `REPORT_FINALIZE_PREP_CANCELLED` 执行匹配 token 的 intent 回滚（恢复上次
    failed/删除本次 intent），父进程主循环不做同步记录磁盘 I/O；超时终态 `attempted=1/sent=0`、释放锁与
    in-flight。finalize 沿用/收紧既有预算：记录持久化 ~2 s（50 ms 间隔）、launch ~3 s、子进程退出重启 max 8 /
    ~3 s、整个 finalize ~5 s、关停持久化等待 ~3 s，达到 stage-4 后仅给 ~1 s tail 宽限即退出；持久失败进入
    `durable_failure`，保留已有 intent/更强证据、不伪报 delivered/成功、释放锁与 in-flight，后续新日期/手动发送
    仍可进入。
  - 终态诊断事件改由 `report_async_t` 内有界异步队列（容量 8，`REPORT_EVENT_QUEUE_MAX`）提交：fork 前检查容量，
    满载时丢弃新诊断事件、递增 `ctx->event_dropped` 并输出本地化降级警告（非静默）；每个 helper 有共享运行期
    截止 `REPORT_EVENT_HELPER_BUDGET_MS`（250 ms，与 CLI 同步 helper 等待一致；CLI 回收宽限
    `REPORT_EVENT_REAP_GRACE_MS` 200 ms、关停宽限 `REPORT_EVENT_SHUTDOWN_GRACE_MS` 100 ms）。超时/取消时
    SIGKILL、仅告警一次并**保留 PID 直到 `waitpid` 真正回收**（不丢 PID）；helper 非零退出同样计入丢弃/降级并
    告警；helper 关闭全部继承 fd。report poll/daemon 主循环/关停关键路径不再同步 append/尾部修复/fsync。
    新增 `MTRTOOL_TEST_EVENT_APPEND_FAIL` 与 `report_test_event_submit/reap` 测试 hook；`report_event_queue_0511`
    覆盖满载拒绝、慢 fsync 超时终止与 PID 保留/回收、helper 失败退出、取消宽限与 fd/LSan 无泄漏；既有
    `report_event_offload_0510`（5 s/30 s 慢事件 fsync）继续通过。
  - 记录读取错误语义：`report_record_read_at()` 将 `fstat`/`read`/`close` 等系统调用错误归为可重试
    `REPORT_REC_IO`；只有类型/`nlink`/属主/权限/size/严格格式校验失败才是 `REPORT_REC_CORRUPT`；`report-state`
    入口为非目录或 no-follow 符号链接（`ENOTDIR`/`ELOOP`）属确定性 CORRUPT。`report_record_scan_at()` 区分
    `io_error` 与 `corrupt`；prep/CLI decide 对 `REPORT_REC_IO` 做有界重试（~2 s）后进入保守 durable-failure，
    不发送、不把 intent 当已迁移；finalize 在 ~2 s 预算内重试读错，耗尽或 CORRUPT 时发送 `durable_failure` 而不
    确认 stage-4/成功。新增 `MTRTOOL_TEST_RECORD_FSTAT_FAIL_COUNT/ERRNO` hook；`report_fstat_io_0511` 覆盖
    `fstat` EIO 瞬时恢复（prep scan 与 finalize failed 转移）、永久读错进入正常轮询 durable-failure、prep 永久
    读错保留既有证据且不发送；既有 `report_record_read_io_0510` 读错测试保持通过。
- **HTTP 状态与响应体解耦（C.1）**：`feishu.c` curl 参数改为响应体输出到专用继承 fd/pipe（`-o /dev/fd/4`），
  stdout 只输出 `-w %{http_code}` 状态；父进程将 body/status/stderr 三个管道在每轮非阻塞读预算内跨轮排空至 EOF
  后再分类（body 捕获上限 4095 B、超限丢弃但继续 drain 防死锁、退出后有 2 s 有界排空截止），不再用 16 KiB 尾标
  猜测。状态 stdout 须为完整 3 位 1xx–5xx。精确分类：curl 退出 0 时，状态缺失/不完整/畸形 → `unknown`；完整有效
  HTTP 4xx（除 408）→ 确定 `failed`，不受响应体 NUL/超长/积压/伪 `\n400` 尾部/格式错误影响；1xx/3xx/408/5xx →
  `unknown`；2xx 需无 NUL、未超捕获/未截断且为完整合法业务 JSON 数值 0 `code`/`StatusCode` 才成功，完整 JSON 数值
  非零业务拒绝 → `failed`，空响应体 → `unknown`；curl 退出码 6/7/60 等连接前明确失败 → `failed`，56/80/超时 →
  `unknown`。测试 fake curl 脚本同步改写为 body 写 `>&4`、状态写 stdout（并断言新 curl 参数）；新增
  `feishu_http_priority_0511` 覆盖 >64 KiB ASCII/NUL 积压 body、伪 `\n400` 尾部、截断状态、HTTP 400/500/200 等
  组合；`feishu_classification_contract_059` 增加 exit 7/80/空响应 case；既有 400/NUL/超长/截断用例保持通过。
- **其余文档/一致性修复（C.2–C.5）**：失败分支兼容 `state` 使用 pinned root（见 A 项与
  `report_pinned_root_and_http400_0511`）；失败分类注释/测试/CHANGELOG/implementation/known-issues 统一为上述精确
  口径并删除与新实现不符的绝对化表述；`make check-docs`/`SANITIZE` 惰性探测保持有效；版本升 0.5.11 并更新
  README/README.zh-CN（预算内）、CHANGELOG.md、docs/implementation.md、docs/testing.md；`docs/architecture*.md` 未改。
- **被取代的旧内部描述（0.5.8–0.5.10）**：旧节中 prep 自行取锁并 `SCM_RIGHTS` 交接 lock/root fd、等待父进程
  control pipe 释放锁、`report_prep_ensure_lock()` 重取锁、`MTRTOOL_TEST_LOCK_FD_TRUNCATE`/`PREP_SKIP_LOCK_FD`/
  `PREP_LOCK_FD_DELAY_MS`、curl stdout 16 字节滚动尾标解析 HTTP 状态、4 槽 detached 事件 PID 轮询策略等内部实现
  均已由 0.5.11 取代；对外 CLI/配置/记录与事件/receipt/state 格式及既有可观测行为保持兼容。

### 15.2 本地验证（最终候选提交、干净工作区）

- `make clean && make`：零警告（`-Wall -Wextra -Werror`），仅链接 `-lncursesw -lcrypto -lm`；发布二进制
  **334,240 B**（≤350,000 B；release-only LTO）。
- `ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 make test`：133 tests、
  387,238 checks 全过、0 failures、无 sanitizer/LSan 报告（含新增 0.5.11 回归
  `report_pinned_root_and_http400_0511`、`report_fstat_io_0511`、`report_event_queue_0511`、
  `feishu_http_priority_0511`、`report_lock_ownership_low_fd_0511` 及改写后的既有测试）。
- `make check-docs` 通过；`git diff --check` 通过；`docs/architecture*.md` 未改；无真实密钥；工作区干净；正常 push
  更新 PR #16，GitHub Actions 新 run `build-test` SUCCESS（run id/URL 记录在 PR #16 正文）。

### 15.3 残余风险与未验证项（如实记录）

- **真实 Feishu/网络/TLS 仍只由 fake curl 验证**：HTTP 4xx 优先、3xx/5xx/1xx、连接前 exit 6/7/60、exit 56/80、
  超时、空响应、业务码以及 >64 KiB 积压/NUL/伪尾标组合仅由 fake curl 与自定义 shell 脚本验证；真实飞书网关/
  代理/TLS shutdown/重定向/真实响应体异常组合未实测。真实发送结果不确定时仍保守记 `unknown` 并需人工核实。
- **真实慢盘/掉电/内核 I/O 错误未实测**：prep/发送/finalize/事件队列预算与有界终态由故障注入 hook（慢 fsync、
  EIO/ENOTDIR、只读目录、事件 flock/append 失败、launch/child 失败、慢事件延迟）与注入时钟验证，未在维护者
  主机做真实 EIO/只读挂载/掉电/内核级慢 fsync 故障注入。真实磁盘慢于预算时可能保守进入 `unknown` 或
  durable-failure（保留已有证据、需人工处理），不保证自动恢复或自动重发。
- **诊断事件可能降级/丢弃（有告警与计数）**：事件队列满载或 helper 超时/非零退出/取消时会丢弃该诊断事件、
  递增 `event_dropped` 并输出本地化警告；关键持久化日期记录/state/receipt 与终态语义不依赖诊断事件必达，但
  诊断事件本身不保证必达（这是有界非阻塞主循环与关停预算的取舍）。
- **真实 GPU、7d 留存、真实 TTY/systemd 关停时序仍未实测**：与第 12.3/13.3/14.3 节一致；`report.lock` 低 fd /
  父进程持锁场景由 `RLIMIT_NOFILE` 子进程与并发 CLI 测试覆盖，但未在维护者主机做真实 systemd 停止/低 fd 上限
  组合验证。
- **0.5.10 终审修复与 0.5.11 重设计未做独立外审**：按要求不做 GPT/codex 审查；本批修复与测试由实现者自检完成，
  结论仅代表本地 sanitizer/CI 证据，最终放行建议由维护者复核。
