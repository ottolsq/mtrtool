# mtrtool v0.4a 已知未解决 / 豁免审查问题

- 记录日期：2026-12-23
- 对应版本：v0.4a（PR #5，合并到 `main` 的提交 `1a0beb4680c67398f755f38d03487c38f9381079`）
- 来源：`/home/ubuntu/.orca/bots/bot-architect/memory/mtrtool-v0.4a-unresolved-review.md`（本地审查记录，未入库）
- 处置：以下条目在 v0.4a 合并时由维护者决定不再修复，**merge 时已接受为已知限制**，留待后续跟进。
- 影响范围：限于极端日报状态机场景（在途取消、跨日/时钟回拨、并发与关停持久化、崩溃/慢 fsync、旧存储复用）、存储
  边界（符号链接/目录身份替换、损坏或畸形记录、锁 fd 传递、大服务快照资源）与测试细节；正常采集、告警、历史读写、
  `export` 与日报主流程不在这些条目范围内。
- 行号来自对应审查快照（候选 head 见各节），后续提交可能移动代码位置；以条目描述为准，行号仅作定位参考。
- 历史说明：第 9 轮评审发现并随后修复了 5 个 P1 + 5 个新 P2；此前已记录的 1 个 P2（原 P2 #6，手动 `report --send`
  在保存失败状态前追加 `report_failed`）被第 9 轮按日期键控重构自然消除，故不计入下表。

## 汇总

| 来源 | P1 | P2 | P3 |
|---|---|---|---|
| 最终第 10 轮复审（head `bd2e0f131acde3cb386d4a234997d1a8231a3c3e`）新增未解决 | 4 | 6 | 2 |
| 更早已豁免（第 7–8 轮，扣除被重构消除的 1 个 P2） | 0 | 10 | 3 |
| **合计（merge 时已接受为已知限制）** | **4** | **16** | **5** |

即：最终未解决为第 10 轮新增的 4 P1 + 6 P2 + 2 P3，加上此前保留豁免的 10 P2 + 3 P3；合计 4 P1 + 16 P2 + 5 P3。

## 1. 最终第 10 轮未解决 P1（4 项，merge 时已接受为已知限制）

审查对象：第 9 轮日期键控状态机重构后的 head `bd2e0f131acde3cb386d4a234997d1a8231a3c3e`。以下 4 项未被后续提交修复：

1. **`src/report.c:4772-4775` — curl 超时/无可用响应被当作可重试 `failed`。** `FEISHU_ASYNC_FAILED` 在正常轮询、
   关停轮询和手动路径都按可重试失败处理；飞书可能已经接收，但重试会重复发送日报。只有确认未送达时才应记为 `failed`，
   否则应记为 `unknown`。
2. **`src/report.c:4463-4468` — 准备子进程在返回可用 header 前退出会无条件覆盖当天记录。** 父进程收到 `PREP_FAILED`
   时不知道子进程是否已经拿锁、查过凭证或建过 attempt；finalizer 随后无条件覆盖日期记录，可能把已有 `delivered`/
   `unknown` 证据改成可重试失败。
3. **`src/report.c:5053-5062` — 关停阶段锁 fd 传递竞态与 reap 循环提前退出。** 关停只在杀 prep worker 前尝试收取锁
   FD；若 worker 在此间隙发送 FD 并提交 intent，父进程因 `lock_held` 仍为 false 而跳过回滚，随后关闭 socket 释放锁，
   导致没有 curl 运行但重启后拒发该日期；20 ms reap 循环也可能在 worker 仍存活时退出。
4. **`src/report.c:2684-2687` — 复用旧 storage 时未检查旧记录。** 决策路径只读新 `report-state/`，不检查上一版本
   （`a5e9326`）使用的 `report.pending`；若旧 daemon 以 `status=attempt` 退出且飞书可能已接收，新版本会重发。需要迁移
   或对该日期拒发直到人工处理。

## 2. 第 10 轮新增 P2（6 项，merge 时已接受为已知限制）

1. **手动 `report --send` 退避起点取错。** 使用调用开始时间而非失败完成时间，慢失败后冷却期被提前。
2. **关停兜底时间戳取错。** 写入 later shutdown time，而不是已捕获的失败完成时刻。
3. **storage 根未重新 fsync。** 目录已存在时重试没有重新 fsync storage 根（`mkdir` 后掉电风险）。
4. **legacy 证明回填分支不触发。** legacy `state`/`report.receipt`/事件证明存在、但日期记录缺失时，回填分支因
   `REPORT_REC_NONE` 不触发。
5. **`unknown`/`intent` 抑制范围过宽。** 按墙钟 deadline 全局应用而非仅针对该日期；时钟回拨可长期抑制 daemon 日报
   （手动路径不受影响）。
6. **损坏扫描报错文件名错误。** 报错显示今天的文件名，而非真正失败的条目。

## 3. 第 10 轮新增 P3（2 项，merge 时已接受为已知限制）

1. **数据记录解析拒绝非规范十进制字段**（如 `version=01` 或补零字段）。
2. **新回归测试 wait 时长缺陷**（多处使用以秒计的差点，可达约 83 分钟），应限制等待时间。

## 4. 更早已豁免 P2（10 项，merge 时已接受为已知限制）

以下条目来自第 7–8 轮评审（PR #5 合并前记录的 11 个 P2 中，原 P2 #6 已被第 9 轮重构消除，剩余 10 项）：

1. **（原 P2 #1）`src/report.c:3350-3356`** — 正常运行时 `report_finalize_step()` 在 durable state 已确认后仍等待诊断
   事件 append 完成才释放 in_flight/`report.lock`；事件锁长期被占时后续日报无法开始、手动发送等锁超时。建议把诊断
   事件 append 与 report lock 解耦（独立重试或丢弃）。
2. **（原 P2 #2）`src/daemon.c:1336-1345`** — 启动当天事件日志已被锁时，同步启动事件 append 在 `flock(LOCK_EX)` 等待
   且 `storage_event_append()` 对 EINTR 重试，stop 信号无法中断启动等待并持有实例锁；应保留启动失败检查但限定/可中断
   锁等待，让显式停止能干净退出。
3. **（原 P2 #3）`src/history.c:736-739`** — 导出别名检查先固定输出父目录，之后才打开配置的 storage 路径；若 storage
   根在此期间被替换，检查比对错误根而读取来自新根，可能覆盖原目录存储文件。应把检查与历史读取绑定到同一已验证 storage
   身份并覆盖根替换测试。
4. **（原 P2 #4）`src/storage.c:2711-2721`** — 事件读取用 `nread` 拒绝内嵌 NUL，但合法 JSON 对象后跟非 NUL 垃圾后缀的
   换行终止行仍会交给 `event_line_cb()`（`src/report.c:497` 只抽 ts/type），畸形 alert/sampling_gap 行仍影响日报统计；
   应校验完整 JSON 对象后再计数并加无 NUL 垃圾后缀测试。
5. **（原 P2 #5）`src/storage.c:2809-2818`** — `storage_state_load()` 丢弃 `nread`，按 C 字符串解析状态行；含合法日期
   后接 NUL 的损坏水位可通过日历检查并持续抑制日报。应在解析前拒绝内嵌 NUL 并加二进制 state 回归测试。
6. **（原 P2 #7）`src/daemon.c:1516-1524`** — 当 `interval_seconds=30`、`raw_interval_seconds=5` 时，20 秒停顿可能在
   下一次采集到期前结束；该历史 tick 走 no-new-sample 分支并重置 `last_healthy_mono`，不检查超时，停顿未报
   `sampling_gap`；空 tick 推进健康基线前也要检查循环停顿。
7. **（原 P2 #8）`src/daemon.c:892-905`** — 启动/服务大变动时每个变化身份暂存到 `storage_service_meta_t` 数组（每条
   内嵌 4096B path）；4096 个活跃服务时仅批次就 >16MB，daemon 超过 15MB RSS 目标；应暂存紧凑字符串或流式 upsert，
   并测量初始大服务快照峰值 RSS。
8. **（原 P2 #9）`src/report.c:3476-3483`** — daemon 在 `recvmsg` 时若 fd 上限触发 `MSG_CTRUNC`，锁 FD 被丢弃但分支仍
   信 `pm->lock_held`，可能无 `report.lock` 启动 curl，并发 `report --send` 可重复投递；需确认收到锁 fd 后才继续。
9. **（原 P2 #10）`src/report.c:3922-3925`** — 关停 3 秒时若 live finalizer 仍在写，daemon 会同步启动第二次持久化写入，
   慢 fsync 可阻塞关停超出预算；应继续只轮询 worker，把回退持久化放后台。
10. **（原 P2 #11）`systemd/mtrtool.service:34`** — `KillMode=process` 在 daemon 异常被 kill 时不清理仍在运行的 curl/
    mount probe/NVIDIA probe（未设 parent-death signal），探针可残留、in-flight POST 可在跟踪进程退出后继续；建议
    `KillMode=mixed`（主进程只收 SIGTERM，强制停止仍 cgroup-wide SIGKILL）。

## 5. 更早已豁免 P3（3 项，merge 时已接受为已知限制）

1. **（原 P3 #1）`tests/test_unit.c:15570-15576`** — 启动事件失败测试只匹配中英文片段，未断言完整本地化诊断行，错误
   前缀/额外诊断仍可通过。
2. **（原 P3 #2）`tests/test_unit.c:15390-15399`** — 慢 state 测试等待的 marker 同时会被启动对账写，可能未真正到达
   due preparation worker 的 slow state read；应使用 preparation 专用 marker 或先完成启动对账再跨过截止时间。
3. **（原 P3 #3）`tests/test_unit.c:15854-15856`** — missing-event 测试若事件日志未创建，循环等待以秒计差点 33 分钟；
   应限制为 2 秒。

## 6. 后续跟进

- 上述条目留待后续版本按优先级逐项评估；其中日报取消/未知状态与跨日状态机相关项优先级最高，存储边界与测试细节项
  次之。
- 本次文档整理未修改任何代码或测试，也未重新验证这些审查结论；验证状态以各轮审查记录和现有测试为准。
- 文档中不包含任何真实 webhook 或 secret；测试仅使用 fake curl、fixture 与注入时钟。

## 7. v0.5.3 第二批加固处理情况

以下无编号条目对应 GPT P2/P3 第二批审查，已在分支 `ottolsq/mtrtool-review-fixes`（0.5.3）处理或标注取舍：

- **已处理：** 外部名称显示清洗（TUI/日报/飞书/事件/CSV）；CSV 公式注入中和；config 内嵌 NUL/超长行拒绝与重复节/
  键后值覆盖文档化；meta/state/event/mounts/diskstats/net-dev/cgroup io.stat 行与名称上限；cgroup.procs 有界 64 KiB
  前缀最小 PID 近似语义；诊断脱敏扩展到截断 token/百分号编码/片段；history/events/meta/state/report-state 普通文件+
  单硬链接+owner+非 group/other 写检查；history/event 写锁 200 ms 有界等待（超时/EINTR 跳过写入并记录诊断，原有
  数据不变）；curl/mount helper/nvidia-smi 的 parent-death 与 FD 卫生（CLOEXEC、close_range/有界关闭、保留 curl
  fd 3）；systemd unit 加固与 `KillMode=mixed`；`MTRTOOL_TEST_*`、`MTRTOOL_CURL_PATH`、`MTRTOOL_*_PATH/ROOT` 测试
  覆盖项的编译期 `MTRTOOL_TEST_HOOKS` gating（生产二进制忽略）。
- **保留/未改：** 日报状态机（含 item 34 并发/取消/跨日状态机与锁交接）整体语义未重写；日报 `report.lock` 仍保留
  既有有界等待（超时/关停预算）语义，仅共享事件锁的 append 采用统一的 200 ms 有界等待（事件锁长期被占时诊断事件
  可能失败，但不会阻塞采样/退出，交付证明仍由 receipt/state 持久化优先保证）。第 4 节原 P2 #11（systemd
  `KillMode=process` 与子进程残留）已由本轮 `KillMode=mixed` + parent-death signal 处理，保留原记录作为历史。
- **仍需维护者真实验证：** 真实 systemd 安装/启动/停止/`systemctl status`/`journalctl` 与沙箱限制兼容性（尤其
  `ProtectSystem=strict`/`ProtectHome`/`ProtectControlGroups`/`MemoryDenyWriteExecute` 对挂载探测与 nvidia-smi 的
  影响）、真实飞书/TLS 投递、真实 GPU 硬件、真实 7 天数据量与长时间 TUI 运行。
