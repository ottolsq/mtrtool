# mtrtool 已知问题与技术债

- 记录日期：2026-12-28
- 适用版本：0.5.4（第三批修复分支，基于 `main` `a144012a482b5378b9f8efd517e622498873df67`，0.5.3 PR #11 已合并）
- 来源：v0.4a 审查遗留取自 `/home/ubuntu/.orca/bots/bot-architect/memory/mtrtool-v0.4a-unresolved-review.md`
  （本地审查记录，未入库）；部署/运行观察与真实验证状态来自 2026-12-27 对当前维护者主机的核对；其余缺口来自代码/文档盘点与路线图取舍。
- 状态说明：本文按“已确认代码缺陷 / 运行观察 / 未验证项 / 功能与架构 backlog / 工程流程债 / PR #11 已修复项 / 0.5.4 日报状态机修复项”分区，并标注日期、适用版本与来源/状态；0.5.2/0.5.3（PR #11）见第 7 节，0.5.4 第三批修复见第 8 节，第 1/2 节对应条目已标注已修复/缓解状态，未标注条目仍未解决。
- 变更范围：PR #10 为纯文档整理（0.5.1）；PR #11（0.5.2/0.5.3）更新代码、测试、systemd unit 与文档并合并本文件；0.5.4 第三批修复 `src/report.c` 日报状态机、相关 report 边界与测试并更新文档；`docs/architecture*.md` 保持逐字未改；版本号 0.5.4。
- 安全说明：文档中不包含任何真实 webhook 或 secret；测试仅使用 fake curl、fixture 与注入时钟。

## 总览

| 分类 | 条目概况 | 性质 | 建议优先级 |
|---|---|---|---|
| 1. v0.4a 审查遗留 | 0.5.4 修复全部 4 P1、10 个 report/测试相关 P2 与 5 个 P3；剩余 4 个非 report/范围外 P2 未修 | 已确认代码缺陷（v0.4a merge 时接受为已知限制） | 中：剩余 4 项按需处理；日报状态机已加固 |
| 2. 部署与运行观察 | 6 项（2026-12-27 核对） | 运行观察/运维事项，非代码缺陷 | 中：按需升级与观察 |
| 3. 真实环境未验证项 | 已验证 2 类；仍未验证 5 类 | 环境/场景覆盖缺口 | 中：维护者择机验证 |
| 4. 功能与架构缺口 | OOM 快照、事件 TUI、GPU 历史等 | backlog/有意取舍，非缺陷 | 低到中：按路线图 |
| 5. 工程质量与流程债 | 无 CI、README 护栏、大文件等 | 工程流程债 | 中：防膨胀与回归 |

## 1. v0.4a 审查遗留（代码缺陷，最高优先）

- 记录日期：2026-12-23
- 对应版本：v0.4a（PR #5，合并到 `main` 的提交 `1a0beb4680c67398f755f38d03487c38f9381079`）
- 处置：以下条目在 v0.4a 合并时由维护者决定不再修复，**merge 时已接受为已知限制**，留待后续跟进。
- 状态（2026-12-28 核对，0.5.4 第三批更新）：第 1.2 节 4 个 P1、第 1.3 节 6 个 P2、第 1.4 节 2 个 P3、第 1.6 节 3 个测试 P3，以及 report 相关旧 P2 #1/#8/#9 已在 0.5.4 修复（见第 8 节）；第 1.5 节其余 4 项（旧 P2 #3/#4/#6/#7）仍保留未修。
- 影响范围：限于极端日报状态机场景（在途取消、跨日/时钟回拨、并发与关停持久化、崩溃/慢 fsync、旧存储复用）、存储
  边界（符号链接/目录身份替换、损坏或畸形记录、锁 fd 传递、大服务快照资源）与测试细节；正常采集、告警、历史读写、
  `export` 与日报主流程不在这些条目范围内。
- 行号说明：行号来自对应审查快照（候选 head 见各节），后续提交（含 v0.4b/0.5.x TUI 改动）可能移动代码位置；以条目描述为准，行号仅作定位参考，可能漂移。
- 集中度与建议：这些遗留项集中在 `src/report.c`（约 5,621 行，占 `src/*.c` 约 24.5k 行的近四分之一）的日报状态机
  （取消/未知状态、跨日、关停持久化、重试与锁 fd 传递）及存储/守护边界。建议优先简化日报状态机，再处理存储边界与测试细节。
- 历史说明：第 9 轮评审发现并随后修复了 5 个 P1 + 5 个新 P2；此前已记录的 1 个 P2（原 P2 #6，手动 `report --send`
  在保存失败状态前追加 `report_failed`）被第 9 轮按日期键控重构自然消除，故不计入下表。

### 1.1 汇总

| 来源 | P1 | P2 | P3 |
|---|---|---|---|
| 最终第 10 轮复审（head `bd2e0f131acde3cb386d4a234997d1a8231a3c3e`）新增未解决 | 4 | 6 | 2 |
| 更早已豁免（第 7–8 轮，扣除被重构消除的 1 个 P2） | 0 | 10 | 3 |
| **合计（merge 时已接受为已知限制）** | **4** | **16** | **5** |

即：0.5.4 已修复全部 4 P1 + 6 P2 + 2 P3（第 10 轮新增）与旧 P2 #1/#8/#9、旧 P3 三项；当前仍未修仅剩旧 P2 #3（导出根身份竞态）/ #4（事件 JSON 垃圾后缀）/ #6（daemon sampling gap）/ #7（大服务 meta 批量 RSS）4 项。历史合计 4 P1 + 16 P2 + 5 P3 中 4 P1 + 12 P2 + 5 P3 已处理。

### 1.2 最终第 10 轮 P1（4 项，0.5.4 已全部修复）

审查对象：第 9 轮日期键控状态机重构后的 head `bd2e0f131acde3cb386d4a234997d1a8231a3c3e`。以下 4 项未被后续提交修复：

1. **（0.5.4 已修复）`src/report.c:4772-4775` — curl 超时/无可用响应被当作可重试 `failed`。** `FEISHU_ASYNC_FAILED` 在正常轮询、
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

### 1.5 更早已豁免 P2（10 项；0.5.3 修复 3 项，0.5.4 修复 report 相关 3 项，剩余 4 项未修）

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
3. **（原 P2 #3，仍未修）`src/history.c:736-739`** — 导出别名检查先固定输出父目录，之后才打开配置的 storage 路径；若 storage
   根在此期间被替换，检查比对错误根而读取来自新根，可能覆盖原目录存储文件。应把检查与历史读取绑定到同一已验证 storage
   身份并覆盖根替换测试。
4. **（原 P2 #4，0.5.3 仅加行上限，仍未完全修复）`src/storage.c:2711-2721`** — 事件读取用 `nread` 拒绝内嵌 NUL，但合法 JSON 对象后跟非 NUL 垃圾后缀的
   换行终止行仍会交给 `event_line_cb()`（`src/report.c:497` 只抽 ts/type），畸形 alert/sampling_gap 行仍影响日报统计；
   应校验完整 JSON 对象后再计数并加无 NUL 垃圾后缀测试。0.5.3 增加了超长行整体跳过与内嵌 NUL 跳过，但垃圾后缀完整
   JSON 校验仍未实现，保留。
5. **（原 P2 #5，0.5.3 已修复）`src/storage.c:2809-2818`** — `storage_state_load()` 丢弃 `nread`，按 C 字符串解析状态行；含合法日期
   后接 NUL 的损坏水位可通过日历检查并持续抑制日报。应在解析前拒绝内嵌 NUL 并加二进制 state 回归测试。0.5.3 已在解析前
   按 `nread` 跳过内嵌 NUL/超长行，并新增二进制 state 回归测试；原始状态行身份字段保持严格校验。
6. **（原 P2 #7，仍未修）`src/daemon.c:1516-1524`** — 当 `interval_seconds=30`、`raw_interval_seconds=5` 时，20 秒停顿可能在
   下一次采集到期前结束；该历史 tick 走 no-new-sample 分支并重置 `last_healthy_mono`，不检查超时，停顿未报
   `sampling_gap`；空 tick 推进健康基线前也要检查循环停顿。
7. **（原 P2 #8，仍未修）`src/daemon.c:892-905`** — 启动/服务大变动时每个变化身份暂存到 `storage_service_meta_t` 数组（每条
   内嵌 4096B path）；4096 个活跃服务时仅批次就 >16MB，daemon 超过 15MB RSS 目标；应暂存紧凑字符串或流式 upsert，
   并测量初始大服务快照峰值 RSS。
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

## 2. 部署与运行观察（2026-12-27 核对，非代码缺陷）

来源：2026-12-27 对维护者主机部署、systemd 日志与 `/var/lib/mtrtool` 的只读核对；状态均为运行观察/运维建议，不是新代码缺陷。

1. **运行版本落后于仓库：已安装二进制与 systemd daemon 仍为 0.4.0。**
   - 现状：`/usr/local/bin/mtrtool --version` 为 0.4.0（安装时间 2026-12-23 13:39），systemd daemon 自 2026-12-23 13:42 起运行；
     本地/远端仓库 `main` 已到 0.5.3（PR #11 已合并），当前第三批修复分支为 0.5.4。
   - 建议：需要时由维护者手动安装并重启（本次文档任务不执行）：
     ```sh
     make
     sudo install -m 0755 mtrtool /usr/local/bin/mtrtool
     sudo systemctl restart mtrtool.service
     /usr/local/bin/mtrtool --version   # 合并 0.5.4 后期望 0.5.4
     ```
2. **`systemd/mtrtool.service` 的 `KillMode=process`（对应第 1.5 节第 10 条；0.5.3 已修改 unit，待重装验证）。**
   - 现状：unit 仍为 `KillMode=process`。daemon 异常被 kill 时可能残留 curl、挂载探测与 `nvidia-smi` 子进程（未设 parent-death signal），
     极端情况下 in-flight POST 仍可能继续。0.5.3 分支已将 unit 改为 `KillMode=mixed`，并增加 `NoNewPrivileges` 等沙箱项；
     curl/mount helper/nvidia-smi 已增加 `PR_SET_PDEATHSIG` 与 FD 卫生，但主机上部署的旧 unit 尚未替换。
   - 建议：维护者重装新 unit 并 `daemon-reload` 后，实测正常 stop 与强制 stop 下的日报/告警数据一致性与沙箱兼容性。
3. **`MemoryMax=64M` 已接近/触顶。**
   - 现状：2026-12-27 核对 cgroup `MemoryCurrent≈30.7MB`、`MemoryPeak=64MB`（进程 RSS≈6.7MB；差额主要是 cgroup 计入的 page cache）；
     `MemoryPeak` 已触及 64M 限额，高负载或大目录缓存下可能触发回收/限额。
   - 建议：继续观察内存峰值与 journal 中的 OOM/回收迹象，按实际稳态占用评估上调限额或保持现状。
4. **飞书限频真实发生，重试机制有效。**
   - 现状：2026-12-26 10:00 首次发送返回 `code=11232 frequency limited`（记录为 `report_failed`，`report-state` 中该日 `attempt=2`）；
     10:05 自动重试成功并归档 `reports/report-20261226-1005.txt`，状态 `delivered`。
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

## 3. 真实环境未验证项

### 3.1 已真实验证（2026-12-27 更新）

- **systemd 服务安装/启停/日志**：2026-12-23 起以 `/usr/local/bin/mtrtool daemon --config /etc/mtrtool/config.ini` 运行；
  systemd 状态 active，journal 中可见启动、清理与日报日志，历史/事件/报告持续落盘。
- **每日 10:00 报告真实飞书投递**：2026-12-23～12-27 每日报告均成功投递（12-23 为启动后补发，12-24～12-27 为 10:00；12-26 限频后 10:05 重试成功），
  `report-state/` 均为 `delivered`，归档文件存在。
- **仍未发生**：真实告警（WARN/CRIT）触发并投递尚未发生；告警路径目前仍仅由自动化测试（fake curl/注入时钟）覆盖。
- README 同步：旧版 README 曾把真实 systemd 安装与飞书投递列为“未验证”，PR #10 已按本节核对结果更新；PR #11 合并后保留该
  已验证表述，同时注明 0.5.3 新 systemd 沙箱项需重装后实机验证、真实告警/GPU/TTY/7d 留存仍待验证。

### 3.2 仍未验证

- **真实 GPU 硬件（NVIDIA/AMD）与 GPU 历史**：尚未在真实 GPU 主机验证采集/展示；且 v0.4a 存储格式无 GPU 字段，GPU 图仅显示本次运行的实时数据。
- **真实物理终端/SSH 下的 TUI 最终观感**：PTY 集成测试使用合成终端输出，尚未记录维护者在真实 TTY/SSH 客户端下的最终视觉验收。
- **真实 7 天留存清理与长时间 7d 历史**：留存清理尚未到点（见第 2 节），也尚无长时间真实 7d 历史数据量与 TUI 7d 视图观感验证。
- **Ubuntu 26 / 新内核兼容性**：当前构建与运行验证基于 Ubuntu 24.04（gcc 13.3、内核/库为当前主机版本），更高版本系统未验证。
- **其他硬件/文件系统/容器环境**：多磁盘/网络文件系统/容器 cgroup 差异、其他主机配置下的行为未验证。
- **真实主机时钟回拨/极端跨日场景**：跨午夜正常运行已发生，但时钟回拨与在途取消/跨日状态机极端场景仍仅由注入时钟测试覆盖。
- **0.5.3 systemd 沙箱与 KillMode=mixed**：离线 `systemd-analyze verify` 已通过（仅既有无关 `tat_agent` 提示），但新 unit 的
  `ProtectSystem=strict`/`ProtectHome`/`PrivateTmp`/`ProtectControlGroups`/`MemoryDenyWriteExecute` 等限制与强制停止清理仍需
  维护者实机安装验证；PR #11 的 Feishu/curl/GPU 路径仍只用 fake curl/fixtures/注入时钟验证。
- **0.5.4 日报状态机修复**：失败分类（`unknown`/`failed`）、prep/关停锁 fd/intent 竞态、旧 `report.pending` 迁移、按日期抑制、
  事件锁解耦、关停预算与时间戳等仅由 fake curl/fixtures/注入时钟与故障注入测试验证；真实主机时钟回拨/极端跨日、真实 Feishu
  端点超时/限频/断网与真实 systemd 关停时序仍待维护者实机复核。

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

- **无 CI**：仓库无 `.github/workflows`，仅有本地 `make test`；改动依赖维护者/agent 手工执行，缺少自动化的跨提交回归与文档检查。
- **README 无长度/格式护栏**：README 已两次膨胀、两次精简，说明缺少硬约束；建议增加 `make check-docs` 或测试断言，限制 README 行数/字节数与最大行宽，并检查文档链接。
- **大文件维护成本**：`src/` 约 24.5k 行（`src/*.c` 实测 24,512 行，另有头文件约 2.6k 行），其中 `report.c` 5,621、`storage.c` 3,455、`collectors.c` 3,283、`ui.c` 2,332；
  测试约 19.5k 行（`tests/test_unit.c` 实测 19,463 行）。状态机与存储/UI 逻辑集中，评审与修改成本高，后续可考虑按职责拆分（尤其是 `report.c`）。
- **架构文档未覆盖 0.5.x TUI 细节**：`docs/architecture.md` 与 `docs/architecture-v0.4.md` 按约定保持逐字不变，因此未描述 v0.4b/0.5.x 五页 TUI 细节；
  当前实现细节记录在 `docs/implementation.md`，测试说明在 `docs/testing.md`。
- **README 旧表述历史**：旧版 README 中的“真实 systemd／飞书投递未验证”等表述已按第 3 节与本次同步更新；历史 PR 或文档片段如仍出现，以第 3 节为准。

## 6. 后续跟进与优先级建议

- **剩余代码缺陷（中优先）**：0.5.4 已修复日报状态机 4 个 P1、第 10 轮 6 个 P2/2 个 P3 与 report 相关旧 P2 #1/#8/#9/测试 P3；
  剩余 4 项为旧 P2 #3（history 导出根身份竞态）、#4（事件 JSON 垃圾后缀完整校验）、#6（daemon sampling gap）、#7（大服务 meta 批量 RSS），
  按需处理；`report.c` 拆分仍为后续工程任务。
- **运行与运维（近期可做）**：合并 0.5.4 后按需将 `/usr/local/bin/mtrtool` 与 systemd daemon 从 0.4.0 手工升级到 0.5.4，
  重装加固后的 unit 并重启；`KillMode=mixed` 与 parent-death 已实现待实机验证；持续观察 `MemoryMax=64M` 与峰值；
  将 webhook 迁移到 0600 的 `feishu.env` 或调整权限警告；
  评估发送退避加抖动/限频告警；在 2026-12-30 左右核对首次 7 天留存清理结果与稳态磁盘占用。
- **真实验证（维护者）**：真实 GPU 硬件采集；真实 WARN/CRIT 告警触发与投递；真实物理终端/SSH 下的 TUI 观感；
  长时间 7d 历史与留存；Ubuntu 26/新内核与其他文件系统/容器环境；真实主机时钟回拨/极端跨日场景。
- **Backlog（非缺陷，按需排期）**：OOM/压力现场快照、TUI 事件页/告警标记、服务页历史、GPU 历史（含存储格式版本/迁移）、
  Docker 容器名映射、精确公网/内网带宽口径、配置热加载与 `mtrtool doctor`、多告警通道、多机/Web UI（另行设计）。
- **工程质量**：为仓库引入 CI（至少 `make test` 与文档检查）；增加 README 长度/格式护栏（如 `make check-docs` 或测试断言）；
  评估拆分 `report.c` 等大文件，并在不破坏“架构文档逐字不变”约定的前提下继续把实现细节维护在 `docs/implementation.md`。
- 0.5.4 已按优先级修复日报状态机与 report 相关边界/测试条目（见第 8 节）；剩余旧 P2 #3/#4/#6/#7 留待后续版本按需处理。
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
  Feishu 签名/HTTPS/curl 路径在真实端点的复验（既有每日报告真实投递已按第 3.1 节验证）；真实告警触发、真实 GPU 硬件、
  真实 7 天留存/7d 历史、真实物理终端 TUI 与主机时钟回拨/极端跨日场景。

## 8. v0.5.4（第三批）日报状态机与 report 边界修复、取舍与验证

以下为分支 `ottolsq/mtrtool-report-p1` 在 0.5.3 基础上完成的第三批修复；未做 GPT/codex 审查。

### 8.1 已修复（逐条对应第 1 节）

- **第 1.2 节 P1（4 项）**：
  1. curl 超时/空响应/部分响应/连接中断/不可解析响应等不确定结果统一记 `unknown`（不自动重发），仅确认未送达
     （校验/启动失败、连接/URL/TLS、明确非 2xx HTTP 或完整 JSON 数值非零业务码）记可重试 `failed`；daemon 正常轮询、
     关停轮询/取消与手动 `report --send` 一致（`feishu_last_failure_definite()`）。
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
  #6（daemon sampling gap）、#7（大服务 meta 批量 RSS）；`report.c` 仍未拆分。
- **未验证（维护者实机）：** 0.5.4 的日报状态机修复仅由 fake curl、fixtures、注入时钟与并发/故障注入测试验证；
  真实主机时钟回拨/极端跨日、真实 Feishu 端点超时/限频/断网恢复、真实 systemd 关停时序仍待维护者实机复核。

### 8.3 本地验证

- `make clean && make` 零警告（仅 `-lncursesw -lcrypto -lm`）；`ASAN_OPTIONS=detect_leaks=1
  UBSAN_OPTIONS=print_stacktrace=1 make test` 全量通过、无 sanitizer 报告（含新增 round-11 失败分类、prep/关停竞态、
  旧 pending 迁移、legacy 回填、按日期抑制/损坏条目、root fsync、规范十进制、事件锁解耦、锁 FD 截断/缺失、
  时间戳/关停预算测试；关键用例重复运行 3 次）。
- `git diff --check` 通过、工作区干净、`docs/architecture*.md` 未改、README 行数/字节/行宽预算通过。
