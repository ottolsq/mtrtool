# mtrtool

[English](README.md)

极轻量、零第三方运行时依赖的 Ubuntu 单机终端运维工具（C11 + ncursesw，中英双语，Braille 折线图，飞书 Webhook 告警）。

- 架构文档：[`docs/architecture.md`](docs/architecture.md)（v0.2/v0.3）与 [`docs/architecture-v0.4.md`](docs/architecture-v0.4.md)（v0.4a 数据底座 + v0.4b TUI 规划；已确认设计原文逐字副本）
- 许可证：MIT（见 [`LICENSE`](LICENSE)）

## 项目简介与当前状态

`mtrtool` 面向 2 vCPU / 3.6 GiB RAM 的 Ubuntu 24.04 单机场景，提供低开销的终端仪表盘，展示 CPU、内存/Swap、GPU（如有）、公网/内网出带宽、磁盘使用与 IO、服务资源表，并计划支持阈值告警与飞书通知。

**当前阶段：v0.4a —— 数据底座。** 新增常驻 `mtrtool daemon`（`watch` 为兼容别名）、定长二进制历史存储、JSONL 事件日志、按本地日期保留清理、单实例锁、每日 24h 体检报告（默认本机 10:00，飞书发送 + 30 天归档）、`mtrtool export` CSV、`mtrtool report`，以及新的 `[storage]`、`[report]`、`[ui]` 配置节。现有 v0.2/v0.3 三页 TUI 未改动，仍使用实时采集器/环形缓冲；5 页 TUI 改版属于 v0.4b。TUI 保持只读；`daemon`/`watch` 发送告警与每日报告，`report --send` 用于手动补发。

已经可用：

- `Makefile`：`make` 构建仓库根目录的 `mtrtool`（`build/obj/*.o`），`-std=c11 -O2 -Wall -Wextra -Werror` 零警告；`make test` 在工具链支持时使用 ASan + UBSan 构建并运行单元测试；`make clean`。
- CLI 解析：`--help`/`-h`、`--version`（输出 `mtrtool 0.4.0`）、`--lang zh|en`、`--config <path>`、子命令 `tui`（默认）/`daemon`/`watch`（`daemon` 别名）/`export`/`report`/`test-feishu`；`export` 选项 `--range 1h|24h|7d`、`--from`、`--to`、`--type host|disk|mount|service`、`--name`、`--out <file.csv>`；`report` 选项 `--send`。帮助与版本不需要 TTY，退出码 0；错误提示双语。显式 `--lang` 覆盖运行时 `cfg.language`，TUI、daemon/watch 日志/事件/载荷、报告文本、export 错误与 `test-feishu` 输出/消息都会跟随该语言（即使配置文件写了其他语言）。
- 配置解析：`src/config.c` 实现 INI 解析（`[section]`、`key = value`、`#`/`;` 整行注释与安全行尾注释、空白裁剪、成对单/双引号、行号错误、未知键/未知段警告）、默认值、范围校验、`MTRTOOL_FEISHU_WEBHOOK`/`MTRTOOL_FEISHU_SECRET`/`MTRTOOL_STORAGE_DIR` 覆盖，以及含密钥配置文件权限过宽的警告（仅提示，不自动改权限）。v0.4a 新键的范围、绝对路径、`daily_time`、`default_range` 校验均带行号。
- 双语字符串表：`src/i18n.c`（`i18n_set_lang` / `i18n_get`，默认 zh，未知 key 返回 key 本身）；CLI、TUI 标签、帮助、占位、状态、错误提示、事件消息、export 错误与每日报告文本均为双语。
- 基础工具：UTF-8 显示宽度与按宽度安全截断（`wcwidth`，CJK=2，非法字节安全处理）；`format_bytes` / `format_rate` / `format_ms`。
- Braille 画布与折线图：`src/charts.c` 提供 2×4 子像素 Braille 画布与 `braille_chart_render`，自动缩放、空/单点/平线/NaN 安全处理。
- 指标数据结构与辅助：`src/metrics.h/.c` 定义带采集组更新位掩码与分组采样时间戳的快照、逐盘 IO 记录、带完整 `mount_key` 身份（显示标签独立截断）的磁盘使用、服务记录、固定大小的环形缓冲 `metric_ring_*`、`metric_ring_window` / `metric_ring_window_timed`、按最小正采集周期计算容量的 `metrics_store_t`（`metrics_store_capacity_for_history`，即使快采间隔 10 s 仍完整保留 15 分钟 GPU/磁盘使用窗口）、仅在某采集组实际更新时按其自身时间戳追加样本、逐挂载 `updated` + 捕获时间戳字段（交错完成时只给真正变化的挂载按其完成时间追加历史）、计数器 `counter_delta`，以及服务排序（CPU / 内存 / IO / 名称，按 cgroup 身份打破平局）。
- 采集器（`src/collectors.c/.h`，直读 `/proc`、`/sys`、`statvfs`、cgroup v2；1 s 热路径无阻塞 subprocess；异步探测/GPU helper 子进程均非阻塞）：
  - CPU 利用率：`/proc/stat` 首行（`busy = total - idle - iowait`）。
  - 内存与 Swap：`/proc/meminfo` 的已用 MB / 百分比（`MemTotal - MemAvailable`、`SwapTotal - SwapFree`）。
  - 网络出带宽 Mbps：完整扫描 `/proc/net/dev`（无固定接口数量上限），按配置的逗号分隔公网/内网接口列表累加；忽略 `lo`，接口缺失显示 `--`，概览标签显示配置的接口名。
  - 磁盘使用：`getline` 读取完整 `/proc/mounts`，仅本地文件系统白名单（ext2/3/4、xfs、btrfs、vfat/fat/msdos、exfat、ntfs/ntfs3、f2fs、jfs、reiserfs/4、nilfs2、minix、ufs、hfs/hfsplus、iso9660、udf、squashfs、erofs、zfs）；完整反转义路径存入 `mount_key`（仅显示标签截断），解码超 `PATH_MAX` 直接跳过。**路径探测在独立 helper 子进程中执行（`fork`/`exec <exe> --mount-probe-helper <path> <fstype> <device>`）**，按挂载槽位有界管理（候选/槽位各 128，每个挂载同一时刻最多一个在途 helper）；helper 只打开路径一次，用同一 fd 的 `fstat`/`fstatvfs`/`fstatfs`（含 `O_PATH` 回退，任一失败即不可用）取得身份/容量/文件系统类型并校验 magic 与记录 fstype 匹配（overmount 到 ext4 路径上的 NFS/FUSE 会被拒绝并标记陈旧/不可用）。回复按读取长度截断并 NUL 终止（第二次响应更短不会残留旧尾部）；管道 `F_GETFL`/`F_SETFL` 设非阻塞失败时直接终止 launch 并显示不可用/陈旧，绝不从阻塞管道读取。父进程非阻塞读取且每轮有界；超时/取消发送 `SIGKILL` 并由 `waitpid(WNOHANG)` 非阻塞回收、不 join/不等待，即使 helper 卡在不可中断内核等待主进程也可立即 `endwin()` 退出（孤儿由 init 处理，不阻塞 shell）。健康挂载独立发布；超时/失败/拒绝成为可见陈旧项（`-- [陈旧]`，数值 NAN），健康项保持新值；同一路径的 device/fstype 变化时旧缓存立即失效为陈旧，只有新验证 probe 结果才发布。先扫描全部候选并按观测 `st_dev` 去重，再应用 16 挂载显示上限（20 个别名 + 新挂载仍可见），helper 并发保持有界；`/`/重置时槽位在子进程被回收前保持占用。每个挂载观测自带完成/采样时间戳（暂停期间完成按捕获时间保存，恢复时不会重盖成恢复时间），store 只给 `updated=1` 的挂载按该时间戳追加历史、消失挂载补显式 NAN gap。路径覆盖：`MTRTOOL_PROC_MOUNTS`、`MTRTOOL_MOUNT_PROBE_HELPER`。使用率按 df 一致的 `used/(used+f_bavail)`。
  - 磁盘 IO：`/proc/diskstats` 仅统计整块物理盘：通过 `/sys/class/block/<dev>/partition` 加名称规则跳过分区；跳过 loop/ram/sr/zram/fd、`dm-*`、`md*`、`nbd`、`rbd`、`drbd`、`bcache`、`mtdblock`、`zd*` 等虚拟/堆叠设备；当 sysfs 条目存在时按拓扑校验（要求存在 `device` 链接且解析路径不在 `/virtual/` 下，可排除 ZFS zvol 等即使没有 `slaves/` 的虚拟盘），并跳过 sysfs `slaves/` 非空的设备。指标为读/写 KB/s、await ms、svctm ms、busy%；磁盘速率/busy 基线使用读取 `/proc/diskstats` 时的真实单调时间戳（测试可注入时钟），busy% 在概览与页 3 均限制在 0-100。最多跟踪 256 块物理盘基线并全部计入概览聚合，页 3 详情最多列 16 块；概览 IO 繁忙为全部物理盘中 busy% 的最大值（0-100）。分母为 0 显示 `--`；数值解析严格校验完整无符号十进制 token。
  - 服务资源：cgroup v2（`/sys/fs/cgroup`），仅活跃 cgroup（`pids.current > 0`）；systemd 系统/用户 `.service`、`.scope` 与 Docker scope；排除 `.slice`/`init.scope`/非服务/普通非单元目录。列：Tasks、%CPU、Memory、Input/s、Output/s。dirfd `openat`/`fdopendir` 遍历、同 fd `fstat` 身份与读取、完整路径滚动哈希保持深层/重建路径稳定。基线行按路径身份建哈希索引（`path_hash` -> 状态槽位）加空闲链表与 dev/inode 重建校验，刷新查找/分配均摊 O(1)（定期 O(N) 重建索引），不再为每个服务线性扫描 baseline 表。候选采用**按 CPU/内存/IO 三个排序键各自维护有界流式 top-K 最小堆（K=512，O(n log K)、固定候选内存）**，全部活跃候选计算后按 cgroup 身份（`path_hash`/`dev`/`ino`，不是显示名）去重合并写入有界快照数组（`3*K=1536`）并 qsort 排序；不同 slice 下同名服务保持为两项，位置在 512 之后的高内存/高 IO/低 CPU 服务也能进入对应 `m`/`i` 排序结果并排第一。`io.stat` 用 `getline` 逐行流式读取并有界累加；缺失/不可读/格式错误重置基线；可读空 `io.stat` 零流量。
  - GPU：启动时探测 NVIDIA（`/dev/nvidia*`+可执行 `nvidia-smi`）或 AMD sysfs。NVIDIA 查询跨事件循环异步：管道设非阻塞失败即终止 launch（不会阻塞读取或遗留子进程），非阻塞管道读取且**每轮 poll 读取量有界（最多 8×1024 字节后让出事件循环）**、`waitpid(WNOHANG)`、500 ms 超时、`SIGKILL`+延迟非阻塞回收、50 ms 轮询。首行 CSV 保存在有界缓冲，多 GPU 后续行用有界 scratch 排空；逐字段解析（`[N/A]` 仅该字段 `--`），显存 used/total 两端独立格式化。暂停期间 UI 继续轮询/回收/超时 NVIDIA 与挂载 helper 槽位但不采样不发布；暂停期间完成的 GPU 结果保存**完成时刻单调时间戳**（`pending_gpu_timestamp`），恢复时按该时间戳入环，不会把暂停前旧读数打上恢复时间戳。无 GPU 不产生子进程并显示本地化提示。
  - 所有速率使用单调时钟真实 `Δt`；首样本与计数器回退丢弃样本并重建基线；缺失/不可读/格式错误数据降级为 `--`，不会崩溃。
- TUI（`src/ui.c/.h`，ncursesw）：
  - 三个页面：**1 总览**（CPU、内存使用量/利用率、Swap 使用量/利用率、GPU 逐字段独立显示或本地化提示、带配置接口名的公网/内网出带宽、磁盘使用（主挂载陈旧时显示 `-- [陈旧]`）、磁盘读/写、await、svctm、单盘最高 IO 繁忙；折线按时间戳定位/按序列间隔断档；已启用规则画中性暗色参考线，仅实际越界数据点用告警黄/红着色并在阈值交叉处切分线段；参考线与正常数据落入同一 Braille 单元格时保持正常数据色）、**2 服务**（按 CPU/内存/IO top-K 并集实时排序、选择/滚动、本地化占位）、**3 磁盘详情**（逐盘折线图、挂载点条形图含 `[陈旧]` 项、多盘滚动；挂载行阈值着色受 `[rules.disk] enabled` 控制；概览聚合覆盖全部物理盘）。
  - 按键：`1/2/3` 切页；`←/→` 时间窗口；`l` 切换中英；`p` 暂停/恢复（显示暂停标记、无假 Δt 尖峰；暂停循环仍轮询异步 GPU 工作）；`r` 清空历史并重建基线；`↑/↓` 滚动/选择；`c/m/i` 服务排序；`?` 可滚动帮助浮层（`↑/↓`、`PgUp/PgDn`、`j/k` 滚动，其他键关闭；固定提示行始终可见，换行双语说明包含完整生效公网/内网接口列表）；`q` 退出。
  - 调度按最早到期采集器唤醒（异步 GPU 在途及挂载 helper 被杀后短回收窗口内每 50 ms）。挂载 helper 为独立子进程、各挂载独立发布；reset 发送 SIGTERM 不等待，超时/退出发送 SIGKILL 并 `waitpid(WNOHANG)`。环形容量按最小正采集周期计算，各采集组仅按自身时间戳追加；暂停期间完成的挂载/GPU 结果保留捕获的完成时间戳（保持 gap），不会在恢复时被重盖为新时间。顶栏/状态/底部显示主机、时间、页面、语言、窗口、运行/暂停、排序与按键提示；颜色在 `start_color()` 后初始化并退化单色。测试/容器路径覆盖环境变量：`MTRTOOL_DEV_ROOT`、`MTRTOOL_SYS_DRM_ROOT`、`MTRTOOL_NVIDIA_SMI_PATH`、`MTRTOOL_PROC_MOUNTS`、`MTRTOOL_CGROUP_ROOT`、`MTRTOOL_MOUNT_PROBE_HELPER`、`MTRTOOL_PROC_DISKSTATS`、`MTRTOOL_SYS_BLOCK_ROOT`、`MTRTOOL_PROC_LOADAVG`（未设置保持本机默认路径）。服务状态在堆上保存完整 cgroup 路径（`collectors_ctx_service_path` 缓冲不足时返回错误而不是截断成功），`collectors_ctx_for_each_service` 向落盘层暴露全部活跃服务的完整路径与最新样本，不依赖有界 TUI top-K 快照/512 服务并集。`collectors_ctx_for_each_disk` 同样暴露采集器跟踪的全部活跃物理盘（最多 256 个基线）及其最新样本时间戳与发布墙钟 epoch，不依赖快照的 16 盘详情上限；fast 快照在采集时读取 `/proc/loadavg` 供历史重试复用。
  - 启动 curses 前检查并回退到 UTF-8 locale（`C.UTF-8`/`C.utf8`/`en_US.UTF-8`），仍非 UTF-8 时输出本地化错误并拒绝启动；使用 `newterm()` 在 terminfo 缺失时走本地化错误与清理路径。进入 alternate screen，处理 `KEY_RESIZE`，`q`/`SIGINT`/`SIGTERM` 退出时恢复终端与光标；非 TTY 或 `TERM=dumb` 输出本地化错误并非零退出。
- 单元与集成测试（`tests/test_unit.c` 与 `tests/fixtures/`）：配置/默认值/环境变量/行号错误、i18n、UTF-8/locale、格式化、GPU 显存格式化、Braille 画布与折线（空/单点/平线/NaN/缩放/时间戳/断档/阈值线与历史越界/10→100 crit=95 交叉切分、2 行图 `0→84 vs crit=95` 同格参考线分类 `ui_chart_cell_class`）、环形容量覆盖（`interval_seconds=10/history_seconds=900`）、环形缓冲与 Δ、指标存储窗口/重置/槽位回收/`mount_key`/分组掩码、服务排序、工作区临时目录 fixture 采集测试：CPU/内存/网络、磁盘 IO await/svctm/busy/读取时钟/0-100 限幅/多盘聚合/无符号增量和溢出、格式错误/回退/缺失、堆叠拓扑、远程挂载白名单、磁盘 df/长挂载/去重、**helper 子进程挂载探测**（算术/调度测试改用确定性 fixture helper 输出、不依赖宿主根文件系统类型；`/proc` 伪装 ext4 的 magic 拒绝为独立真实 helper 测试；helper 打开/参数失败；延迟成功、第二次响应更短仍新鲜、device/fstype 身份变化使旧缓存失效、20 个别名按 `st_dev` 去重后新挂载可见、逐挂载 store 更新时间戳与暂停期挂载完成时间戳、永不返回保留旧值并超时陈旧、解码溢出路径探测前跳过、健康挂载在坏挂载挂起时独立发布、reset 卡住槽位不重复启动且销毁非阻塞）、cgroup v2 openat/深层路径/>8191 字节流式 `io.stat`、**同名不同 slice 服务按 cgroup 身份保留**、700 服务重复刷新耗时、**按实际 readdir 顺序选取 513 位之后服务**、**超出 512 位置的高内存/高 IO/低 CPU 服务进入 top-K 并集排序**、NVIDIA 异步成功/多 GPU 长输出/逐字段 `[N/A]`/超时/洪泛输出有界读取/信号销毁取消/暂停超时回收/暂停完成时间戳、无 GPU、调度与环形缓冲；**v0.3 测试**：告警状态机全路径（禁用、NaN/Inf 不变、OK→PENDING 的 `>=warn` 边界、PENDING 的 `<warn` 取消、PENDING→FIRING WARN/CRIT 的 `for_seconds` 精确边界、WARN 恢复 `<=warn` 滞回、WARN→CRIT 升级绕过冷却、同级冷却内不重发/冷却后重发、CRIT→WARN 降级滞回与冷却行为、CRIT 恢复、持续时间/阈值/rule_index、init/参数校验）、`feishu_sign` 已知向量与参数/缓冲区错误、payload JSON 合法性与引号/反斜杠/换行/控制字符/UTF-8 转义、按 `cfg->language` 的中英文本（不依赖全局 i18n 语言）、无 secret 不含 `timestamp`/`sign` 与有 secret 的签名匹配 `feishu_sign`、webhook URL 校验与脱敏、fake curl（`MTRTOOL_CURL_PATH`）验证参数/头/URL/stdin JSON、成功（`code:0`/`StatusCode:0`）、非零退出、非 JSON、空响应、回显 webhook/secret 的脱敏、异步在途忙拒绝/取消/SIGKILL 超时与 pid 存活检查、`test-feishu` 与 v0.4a `daemon`/`watch` 子进程集成（本地化 stdout/stderr、初始化/存储/锁失败退出 1；旧 v0.3 watch 前置条件测试因 `watch` 现为 daemon 别名、无告警/webhook/规则也可运行而更新；SIGINT/SIGTERM/SIGHUP 优雅退出 0、告警触发、fake curl 失败后 daemon 持续运行、告警 JSON 合法、日志不含完整 webhook/secret、无残留 curl 子进程）；v0.4a 存储/历史/export/report/daemon 测试覆盖见数据底座章节；严格响应 JSON 测试（拒绝嵌套/字符串/畸形/尾随/非法 UTF-8，接受顶层数值 0）、stdout/stderr 分离与有界排空测试（仅 stderr 的 JSON 拒绝、stdout 成功且 stderr 有文本时成功、双流超长失败且不死锁）、webhook 主机/端口语法测试（主机名/IPv4/方括号 IPv6/端口 1-65535；空主机、非法字符、userinfo、畸形方括号/端口拒绝）、`--lang` 运行时覆盖集成（`test-feishu`/`watch` 日志、载荷与错误文案）、`now == 0` 的 PENDING/FIRING 持续时间边界测试，以及默认配置回退环境变量覆盖测试（纯环境变量 `test-feishu`、过长环境变量在 `watch` 加载配置阶段报错、环境变量凭据用于 `watch`）。
- 示例与配置：`config.example.ini`、`systemd/mtrtool.service`（v0.4a 系统服务示例）、`LICENSE`、`docs/architecture.md`（v0.2/v0.3 架构文档，保持不变）、`docs/architecture-v0.4.md`（已确认 v0.4 设计原文副本）。v0.4a 新增测试清单见下文数据底座章节。

告警状态机、daemon/watch 与飞书发送（v0.3 状态机 + v0.4a daemon）：

- `src/alerts.c/.h` —— 纯状态机（`alerts_init_rule`、`alerts_evaluate`）与 `watch` 守护（`alerts_watch_run`）：
  - 规则（配置顺序 `cpu`、`memory`、`swap`、`disk`、`io_busy`、`await`）：`enabled`、`warn`、`crit`、`for_seconds`、`cooldown_seconds`（配置已校验 `warn >= 0`、`warn < crit`、`for_seconds > 0`、`cooldown_seconds > 0`）。
  - 禁用规则：不产生事件、状态重置为 OK、返回 0。非有限值（NaN/Inf）：不改变状态、不产生事件、返回 0（不可用数据绝不当作恢复）。
  - OK：`value >= warn` → PENDING（`pending_since = now`，`ALERT_EVENT_PENDING`，临时 WARN/CRIT 级别与对应阈值，duration=0）。PENDING：`value < warn` → 静默回到 OK；`now - pending_since >= for_seconds`（支持 `==` 边界）→ FIRING(WARN/CRIT)（`ALERT_EVENT_FIRING`，`firing_since = last_sent_time = now`，`last_sent_level = level`，`duration = now - pending_since`，阈值按级别取 warn/crit）。
  - FIRING(WARN)：`value <= warn`（滞回）→ OK 并产生 `ALERT_EVENT_RECOVERED`（level OK、threshold warn、duration = `now - firing_since`）；`value >= crit` → FIRING(CRIT) 并产生 `ALERT_EVENT_ESCALATED`（threshold crit，绕过冷却）；否则冷却 `cooldown_seconds` 后才重发 `ALERT_EVENT_FIRING`。
  - FIRING(CRIT)：`value <= warn` → 恢复；`value <= crit` → 降级为 FIRING(WARN)（threshold warn，仅当冷却已到才发送 `ALERT_EVENT_FIRING`）；否则冷却后重发 FIRING(CRIT)。所有返回 1 的事件均完整填充 type、level、value、threshold、duration_seconds、rule_index。时间戳从 0 开始并假定单调 `now` 递增，首次触发不受冷却抑制。
  - `daemon`（及 `watch` 别名）：v0.4a 启动顺序为 加载配置 → `storage.enabled` 时确保目录可创建可写（失败：本地化错误退出 1）并获取 `flock(LOCK_EX|LOCK_NB)` 单实例锁（已被占用：本地化错误退出 1）→ 创建采集器与告警规则状态 → 写 `daemon_start` 事件 → 事件循环。告警/webhook/启用规则不再是启动前置条件：缺少或非法 webhook 打印警告并将告警记录为发送失败；告警禁用或所有规则禁用时仍正常运行（采集/落盘）。注册 SIGINT/SIGTERM/SIGHUP（async-signal-safe 停止标志），忽略 SIGPIPE，不需要 TTY/curses；使用现有 collectors 调度（`collectors_ctx_create`/`collect_at`/`next_due`/`poll_async`）。规则取值：`cpu`→`cpu_util_pct`、`memory`→`mem_util_pct`、`swap`→`swap_util_pct`、`disk`→所有非 stale 且有限的挂载 `use_pct` 最大值、`io_busy`→`io_busy_pct`、`await`→各物理盘有限 `await_ms` 最大值（无则回退 `io_await_ms`）；仅当该采集组本轮刚更新且数值有限时评估。PENDING 仅内部使用；FIRING/ESCALATED/RECOVERED 构造 `feishu_alert_t` 并写 `alert_triggered`/`alert_escalated`/`alert_recovered` 事件；事件说明为 `触发 (FIRING)`/`升级 (ESCALATED)`/`恢复 (RECOVERED)`（英文 `FIRING`/`ESCALATED`/`RECOVERED`）。
  - 发送为单在途异步 curl：在途时最多保留 1 条最新待发告警（新事件覆盖旧事件，有界不堆积），在途完成后发送。成功发送打印本地化日志并写 `alert_sent` 事件；失败打印简短脱敏 stderr 日志（规则/事件/级别/原因）并写 `alert_send_failed` 事件（不含完整 webhook/secret）。启动时同步写入 `daemon_start` 事件，若失败则打印本地化错误、释放锁并退出 1（不再宣告就绪）；运行期 daemon 事件（告警/日报/存储/清理/时钟/采样）进入有界内存队列（64 条，满时丢弃最旧并记录）由短命子 worker 落盘，因此事件锁被占或 EINTR 重试都不会阻塞采样与 SIGTERM；退出时有界尝试排空，超时杀死/回收阻塞 worker 并在 stderr 记录丢弃数量。成功启动时向 stderr 打印 `mtrtool daemon started: host=... rules=N storage=<dir|disabled> (...)`；收到 SIGINT/SIGTERM/SIGHUP 时取消/SIGKILL/回收在途 curl 与采集 helper、写 `daemon_stop`、释放锁并退出码 0。
- `src/feishu.c/.h` —— JSON、签名与 `curl` 发送：
  - `feishu_sign(timestamp, secret, out, outsz)`：`Base64(HMAC-SHA256(key=secret, msg=timestamp + "\n" + secret))`，使用 libcrypto/OpenSSL EVP；输出 NUL 结尾；空/NULL 参数或缓冲区不足返回错误。
  - 载荷：`{"msg_type":"text","content":{"text":"<转义文本>"}}`；引号/反斜杠/换行/控制字符 JSON 转义（`\u00XX`），UTF-8 原样保留；文本包含主机名、按 `cfg->language` 本地化的规则名（CPU/内存/Swap/磁盘/IO 繁忙/IO 等待 或英文）、级别（OK/WARN/CRIT 本地化）、事件/说明、当前值、阈值、持续时间、可读时间与 epoch 时间戳。`cfg->feishu_secret` 非空时 `feishu_build_payload` 附加顶层 `"timestamp"`（当前 Unix 秒）与匹配 `feishu_sign` 的 `"sign"`；无 secret 时不含这两个字段。`feishu_build_signed_payload(alert, cfg, timestamp_str, ...)` 允许指定时间戳；`feishu_build_test_payload(cfg, ...)` 构造本地化测试消息。
  - 发送前校验 webhook 与正超时：仅 `http`/`https`，无空白/控制字符，authority 必须为主机名、点分 IPv4 或方括号 IPv6 字面量并可选数字端口 `1-65535`（空 host、非法主机名标签/字符、userinfo（`@`）、不可解析 IPv6、未闭合方括号与非法/越界端口均拒绝；失败时 `daemon`/`watch` 告警、`report --send` 与 `test-feishu` 返回本地化错误）。随后 `fork`/`exec` curl（默认 `/usr/bin/curl`，仅测试/兼容可用 `MTRTOOL_CURL_PATH` 覆盖），参数 `--silent --show-error --max-time <timeout> -X POST -H 'Content-Type: application/json' --data-binary @- <webhook>`，JSON 经管道写入 stdin。**stdout（响应体）与 stderr（诊断）分别通过独立非阻塞管道捕获**，每次轮询及退出后都有界排空以避免管道写满死锁；成功判定只使用 stdout，stderr 仅用于脱敏失败诊断。子进程 exec 前关闭多余 fd 并重置信号处理。成功要求 curl 退出码 0 **且** stdout 是完整合法的 UTF-8 JSON 对象且顶层 `code` 或 `StatusCode` 为数值 `0`（字符串 `"0"`、嵌套值、畸形 JSON、非法 UTF-8/未配对 `\u` 代理项与尾随垃圾均拒绝）；stdout 为空（即使 stderr 有 JSON）、超过 4095 字节捕获上限（被截断）或包含内嵌 NUL 字节同样按失败处理。超时在 `timeout_seconds + 0.5 s` 宽限后 `SIGKILL` 并有界回收。错误诊断使用有界 stdout/stderr 片段并截断、对完整 webhook/secret 脱敏（`[redacted]`），从不输出完整 webhook。
  - `feishu_send_test` 同步发送，成功向 stdout 打印本地化成功信息并返回 0；失败通过 `errbuf` 返回本地化脱敏错误（由 main 以 `error.runtime` 打印）并退出 1。`feishu_send_alert` 启动异步发送；`feishu_has_async`/`feishu_poll_async`/`feishu_async_state`/`feishu_async_message`/`feishu_cancel_async` 为 `watch` 协调单在途子进程。

实测 `daemon` 资源（本机 2 vCPU / 3.6 GiB Ubuntu 24.04，20 s 运行，1 s 采样，5 s 原始历史写入间隔，fake curl，38 服务 cgroup fixture，期间触发并发送 1 次内存告警）：RSS 8,972 kB（VmHWM 8,972 kB），18.03 s 测量窗口内 CPU 4 jiffies = 0.04 s（约单核 0.22%；整个 20 s 约 0.20%），二进制 342,296 字节（约 334 KiB，release 链接通过 `-Wl,-s` strip）；退出后无残留 curl 子进程。实测指标满足目标：RSS < 15 MB、单核 CPU < 0.5%、二进制 < 350 KB。20 s 运行在 `storage/` 下总写入 13,813 字节（history 10,316 字节：1 个 host 文件 740 B = 5 s 间隔的 5 条记录、1 个 disk 文件 260 B、1 个 mount 文件 196 B、38 个 service 文件各 240 B；meta 2,696 字节 = 1 行 mount 36 B + 38 行 service 2,660 B；events 797 字节 = 5 行合法 JSONL 事件；report 禁用故 reports 0；另有 lock 与 report.lock 各 2 B；正常/禁用路径无残留 `report.pending`）。

## v0.4a 数据底座（已实现）

范围：配置新增项、定长二进制历史存储、历史读取/聚合/导出、JSONL 事件日志 + 状态 + 锁 + 保留清理、`mtrtool daemon`（`watch` 别名）、每日报告生成/归档/飞书发送/重试、`mtrtool report`、`mtrtool export`、i18n、systemd 系统服务示例、文档与测试。`docs/architecture.md` 保持不变；`docs/architecture-v0.4.md` 为已确认 v0.4 设计原文逐字副本。仅链接原有库 `-lncursesw -lcrypto -lm`，无新增第三方依赖；TUI 未改动。

### 存储目录与二进制格式

所有文件位于 `[storage] dir`（默认 `/var/lib/mtrtool`，必须为绝对路径；非空环境变量 `MTRTOOL_STORAGE_DIR` 覆盖）。目录按需创建为 `0700`，文件为 `0600`：

```
/var/lib/mtrtool/
├── lock                          # flock(LOCK_EX|LOCK_NB) 单实例锁（daemon）
├── report.lock                   # daemon 与手动 `report --send` 共用的报告锁
├── report.receipt                # 最近一次成功送达的持久凭证文件（对账用）
├── report.pending                # 持久发送意图/尝试记录（date/attempt_ts/attempt/status），防重复与保留退避
├── state                         # key=value：last_report_date、pending_report_date、report_fail_count、report_last_attempt_epoch
├── history/
│   ├── host-YYYYMMDD.bin         # 主机指标，每 raw_interval_seconds 一条定长记录
│   ├── disk-<dev>-YYYYMMDD.bin   # 每块物理盘 IO
│   ├── mount-<hash>-YYYYMMDD.bin # 每个挂载点使用率
│   └── svc-<hash>-YYYYMMDD.bin   # 每个活跃 cgroup 服务
├── meta/
│   ├── mounts.tsv                # hash <TAB> mount_key <TAB> mount 显示名 <TAB> device <TAB> fstype
│   └── services.tsv              # hash <TAB> cgroup 相对路径 <TAB> 显示名
├── events/events-YYYYMMDD.log    # JSONL 事件日志（默认保留 30 天）
└── reports/report-YYYYMMDD-HHMM.txt  # 每日纯文本报告归档（默认保留 30 天）
```

- 每个二进制文件以 20 字节小端文件头开始：8 字节 magic（`MTRHOST1`、`MTRDISK1`、`MTRMNT01`、`MTRSVC01`）、`u32 version=1`、`u32 record_size`、`u32 reserved=0`。记录为显式小端定长缓冲（不依赖 C 结构填充/平台对齐）；IEEE-754 double 按小端存储，不可用数值以 `NAN` 编码/解码（文本/CSV 输出 `--`）。
- 记录大小与字段顺序：**host 144 B** = `i64 epoch` + 17 个 double（`cpu_pct`、`mem_used_mb`、`mem_total_mb`、`mem_util_pct`、`swap_used_mb`、`swap_total_mb`、`swap_util_pct`、`net_public_tx_mbps`、`net_internal_tx_mbps`、`disk_read_kbps`、`disk_write_kbps`、`io_await_ms`、`io_svctm_ms`、`io_busy_pct`、`load1`、`load5`、`load15`）；**disk 48 B** = epoch + 5 个 double（`read_kbps`、`write_kbps`、`await_ms`、`svctm_ms`、`busy_pct`）；**mount 44 B** = epoch + 4 个 double（`used_bytes`、`total_bytes`、`avail_bytes`、`use_pct`）+ `u32 flags`（bit 0 = stale；stale 记录数值为 NAN 且保留时间线）；**service 44 B** = epoch + `u32 tasks` + 4 个 double（`cpu_pct`、`memory_bytes`、`input_bps`、`output_bps`）。load 由 fast 采集器在采集时从 `/proc/loadavg`（可用 `MTRTOOL_PROC_LOADAVG` 覆盖路径）读入快照并带上该样本的发布墙钟 epoch，历史重试/错拍 raw tick 复用快照值而非写入时重新读取。
- 仅落盘原始样本；不落盘任何聚合结果或其他粒度（读取/导出/报告时按需聚合）。每个样本在采集发布同一时刻记录真实墙钟 epoch（host/disk 为 `fast_wall_epoch`，挂载完成时间为 `wall_epoch`，服务为 `wall_epoch`），不受后续写入循环时间或墙钟跳变影响；测试注入时钟按同一采样时间映射。host/disk 仅当快采采集器发布新样本（`snap->fast_timestamp` 前进）时写一条记录；挂载按自身完成时间戳写一条；服务按新服务采样（`sample_time`）写一条。`raw_interval_seconds` 小于采样间隔时不会重复写陈旧值；跨午夜按真实样本时间分文件。host/disk/挂载/服务各自跟踪最近成功追加的样本时间戳，部分失败（如 host 追加失败而 disk 成功）时重试不会重复写入已成功的系列，同时 host 仍会重试并保持 `sampling_gap` 基线。5 s 间隔存储估算：host ≈ 2,488,340 B/天（≈ 2.37 MiB），每块盘 ≈ 829,460 B/天（≈ 0.79 MiB），每个挂载 ≈ 760,340 B/天（≈ 0.73 MiB），每个活跃服务 ≈ 760,340 B/天（≈ 0.73 MiB）；所有活跃服务都会落盘（不只 TUI top-K 快照并集），meta 中挂载/服务路径使用完整路径（上限 4096 字节）与完整路径身份哈希。service meta upsert 以两遍流式扫描 `services.tsv`，仅对本次提交的输入行建立有界哈希索引（不物化全部 retained 行 `storage_service_meta_t` 大表、无 O(n²) 扫描），只有行新增或变化时才经原子临时文件重写；无变化的节拍不重写 `services.tsv`，daemon 通过有界缓存只提交新增/变化的身份。系列枚举（`storage_list_series`）在排序前用按实际不同名称数（而非历史文件数）定容的紧凑开放寻址哈希集去重，报告服务枚举直接推进有界 top-5/总数而不再复制全部服务哈希。`storage_state_load()` 将持久化的 `last_report_date`/`pending_report_date` 校验为真实日历 `YYYY-MM-DD` 日期；非法/损坏水位被忽略（视为未发送），使下一次 receipt/事件对账可修复。采集器跟踪的全部活跃物理盘（最多 256 个基线，不依赖 TUI 16 盘详情上限）通过 `collectors_ctx_for_each_disk` 持久化，按盘独立去重/重试并携带各自样本墙钟 epoch。daemon 每个 services tick 把服务时间戳表剪枝到当前活跃集合（churn 下有界内存）；meta 缓存删除消失身份时重建开放寻址槽位而不是直接清零，保留存活碰撞 hash 的探测链。
- 文件按**本地日期**（用 `localtime_r` 由记录 epoch 计算 `YYYYMMDD`）滚动。写入使用 `O_APPEND`/`O_CREAT`，新日期文件先写文件头，每条记录一次 `write()`，不逐条 fsync（依赖 OS 缓存）。追加前在历史文件上取 `flock(LOCK_EX)` 并校验文件头；若中断写入留下尾部不完整记录，先 `ftruncate()` 截断到最后一个完整记录边界再追加（短于文件头的文件按 corrupt 报错，绝不覆盖）。事件日志追加与报告归档写入后调用 `fsync()`。读取忽略尾部不完整记录；文件头 magic/version/record_size 错误时跳过该文件（计入 corrupt，不崩溃）；缺失文件视为无数据。墙钟回退产生的乱序 epoch 按各自本地日期文件追加，绝不覆盖已有字节；读取按 epoch 过滤/聚合，结果仍正确。
- mount/service 文件名哈希使用稳定 **FNV-1a 64 位**（offset basis 14695981039346656037，prime 1099511628211），输出 16 位小写十六进制。mount 哈希输入为完整未转义 `mount_key`；service 哈希输入为相对 cgroup v2 根的完整路径（如 `system.slice/foo.service`，绝不从截断缓冲重算）。meta 为制表符分隔，字段内 `\\`、`\t`、`\n`、`\r` 反斜杠转义；按 hash 去重更新，更新时原子重写（临时文件 + rename）。
- 子目录（`history/`、`meta/`、`events/`、`reports/`）必须是真实目录：创建/校验使用 `lstat`/`openat(..., O_NOFOLLOW|O_DIRECTORY)`/`fstat`，遇到符号链接直接拒绝而不跟随。保留清理对已打开目录 fd 用 `fdopendir()` 枚举，并只用相对该校验 dirfd 的 `unlinkat()` 删除（绝不重新解析路径删除）；校验后的 `meta/` dirfd 在引用扫描和原子元数据替换期间全程保持打开（`openat(O_NOFOLLOW)` + 临时文件 + `renameat`），因此扫描期间把 `meta/` 换成符号链接也无法改写存储根目录之外。所有追加/读取路径使用已校验 dirfd：history 与 event 追加以 `openat(O_NOFOLLOW|O_DIRECTORY)` 打开已校验子目录，最终条目用 `openat(O_NOFOLLOW|O_NONBLOCK)` 打开并经 `fstat` 校验为普通文件后再在该 fd 上 `flock(LOCK_EX)`/修复/写入（目录替换无法重定向写入；flock 失败在检查/修复 tail 前中止，history 与 event 写入均传播锁错误）。state/history/events/meta 读取与文件校验同样使用 `O_NOFOLLOW|O_NONBLOCK` 打开并用 `fstat` 要求普通文件后才 `fdopen`/读取，FIFO 与符号链接条目被拒绝且不会阻塞。state 与元数据更新使用已校验 dirfd 原子写（`openat(O_CREAT|O_EXCL|O_NOFOLLOW, 0600)` 临时名，冲突时换新唯一名重试，再 `fsync`+`renameat`+目录 fsync），不再使用可预测路径临时文件；报告归档和送达凭证遵循同样的独占临时文件/rename 规则，替换末级符号链接条目不跟随其目标。存储根路径先规范化为绝对路径，再从 `/` 起逐级以 `openat(O_DIRECTORY|O_NOFOLLOW)` 遍历；创建缺失目录时只在已校验父 dirfd 上用 `mkdirat`。获取锁时把已校验根 dirfd 与 dev/ino 注册到绑定锁生命周期的活动根表（存储锁与 report.lock 等跨锁引用计数，随锁释放，不受有界缓存淘汰）；之后每次打开根目录仍逐级校验无符号链接且核对 dev/ino，所属进程返回固定已校验根 dirfd 的 dup（fork 子进程若只继承了失效 fd 编号则重新打开并校验路径与同一身份后使用新 fd）。因此把任意祖先目录换成符号链接或另一个真实目录后，追加/读取/state/清理/报告归档与凭证都会返回 I/O 错误而不是重定向到另一棵树；daemon 启动时若路径含祖先符号链接会直接失败且不创建/触碰目标树。锁文件（`lock`、`report.lock`）相对已校验存储根用 `O_NOFOLLOW` 打开，必须是普通文件且无硬链接别名后才截断/写入 PID（符号链接/目录/FIFO 被拒绝且不触碰目标）。事件日志追加以 `flock(LOCK_EX)` 串行化，并在追加前修复尾部残行（截断到最后一个完整换行边界）。读取端在调用回调前按 `getline()` 的完整 `nread` 字节校验整行：含内嵌 NUL 或对象后多余垃圾的二进制/损坏行全部跳过，避免被截断成看似合法的送达凭证。
- 机器可读数值（JSONL 事件、CSV 导出、state/meta 数值）始终按 C 数值 locale 输出小数点为 `.`；配置与采集器数值解析同样按 C locale 规则，因此在逗号小数点 locale（如 `de_DE.UTF-8`）下配置加载、JSONL 与 CSV 仍正确。事件 JSONL 始终是合法 UTF-8/JSON：字符串（如 reason）里的非法 UTF-8 字节与截断多字节序列替换为 U+FFFD。
- 事件日志每行一个合法 JSON 对象：`{"ts":<epoch 整数>,"time":"<带数字时区偏移的本地 ISO-8601，如 2026-12-22T12:00:00+08:00>","type":"...","level":"info|warn|error","message":"..."}`，可选附加 `rule`、`alert_level`、`value`、`threshold`、`duration_seconds`、`gap_seconds`、`delta_seconds`、`reason`、`report_date`、`history_removed`/`events_removed`/`reports_removed`/`meta_removed`。`report_sent` 显式携带 `report_date`（报告所属本地日期），`ts`/`time` 仍为送达完成时间；因此跨午夜开始/送达的报告对账到开始日期，不会抑制次日报告。类型包含 `daemon_start`、`daemon_stop`、`alert_triggered`、`alert_escalated`、`alert_recovered`、`alert_sent`、`alert_send_failed`、`report_sent`、`report_failed`、`report_skipped`、`sampling_gap`、`clock_jump`、`storage_error`、`cleanup`。每次追加都 flush/fsync；磁盘写满/中断留下的残行在下一次追加前截断到最后一个完整 JSONL 行边界。读取端忽略末尾没有换行的不完整 JSONL 残片；`report_sent` 对账要求完整顶层 JSON 对象（严格解析字符串/数字/嵌套值，拒绝尾随垃圾与必填键重复），`type`/`time`/`level`/`message` 为字符串、`ts` 为非负整数，存在 `report_date` 时须为真实月份天数/闰年合法的日历日期；畸形行、含内嵌 NUL/原始垃圾的行、字段类型错误或非法日期均拒绝，避免中断/伪造行推进水位。事件对账遇到不可读日文件后继续扫描后续日期并显式返回扫描不完整；找到的更新完整送达证据仍会使用并记录 `storage_error`；若没有任何证据则对不完整扫描保守地暂不发送（300 秒冷却），绝不据此断言“未发送”。
- 保留策略按本地日历日期与当前墙钟本地日期比较：清理严格匹配 `host-YYYYMMDD.bin`、`disk-<合法设备名>-YYYYMMDD.bin`、`mount-<hash16>-YYYYMMDD.bin`、`svc-<hash16>-YYYYMMDD.bin`、`events-YYYYMMDD.log`、`report-YYYYMMDD-HHMM.txt`（合法 HH/MM），忽略其他带日期的无关文件。匹配文件日期距今**超过 retention_days 天删除（`(today - date) > N`），小于等于 N 天保留**（即 N=7 时恰好 7 天前文件保留、8 天前删除；未来日期文件保留）。默认：原始历史 7 天、事件日志 30 天、报告归档 30 天，均可配置 1–3650。daemon 启动时与之后每小时清理一次，清理数量写入 `cleanup` 事件。只有历史引用扫描完整成功时才剪枝无引用的 meta 条目；扫描不完整（打开/readdir/OOM 失败）或 meta 目录不是真实目录时跳过剪枝并报错。
- 单实例锁：打开 `<dir>/lock`（`O_RDWR|O_CREAT|O_CLOEXEC`，0600）并全程持有 `flock(LOCK_EX|LOCK_NB)`；第二个 daemon 输出本地化锁占用错误并退出 1，不干扰已运行实例；释放时不删除锁文件。`<dir>/report.lock` 单独串行化 daemon 与 `mtrtool report --send`：异步准备子进程打开/写 PID `report.lock` 后，通过 `SCM_RIGHTS` 把同一打开文件描述的锁 fd 交给 daemon 主进程，随后丢弃自己那份副本，使主进程成为唯一锁持有者直到持久送达凭证/重试状态完成后由关闭流程释放；报告辅助子进程忽略终止信号并由父进程生命周期控制。持锁后重新读取最新 state，因此手动发送会立即抑制 daemon 当日再发，并发状态写入也不会丢失。`storage.enabled=false` 时不创建任何目录/锁/事件。

### `mtrtool daemon` 与 `watch` 别名

- 语法：`mtrtool daemon [--config <path>] [--lang zh|en]`；`mtrtool watch` 行为完全相同（v0.3 兼容别名）。不需要 TTY/curses。`SIGINT`/`SIGTERM`/`SIGHUP` 优雅退出（取消/SIGKILL/回收在途 curl 与采集 helper、写 `daemon_stop`、释放锁、退出码 0）；忽略 `SIGPIPE`。
- 事件循环：在采集器到期、历史写入节拍、日报检查之间取最早唤醒，最长睡眠 0.5 s；轮询异步 GPU/挂载探测与共用的单在途飞书任务（有异步工作时 50 ms 唤醒）。历史写入按**单调时钟**每 `raw_interval_seconds` 执行（首次采集后立即写一条，之后按间隔）。仅追加新样本并使用真实样本时间戳（host/disk 用 `fast_timestamp`，每个挂载用自身完成时间戳，服务用 `sample_time`）；raw 节拍快于采样间隔时不会重复写陈旧快照。每个节拍写 host（含 load，不可用字段 NAN）、可用磁盘、挂载（stale 写 NAN + stale 标志）及全部活跃服务记录，并 upsert mount/service meta。消失的挂载/服务停止产生记录（读取自然显示断档）；新出现的写入 meta。daemon 不在时不补采。
- 采样中断检测：距上次**成功健康**历史写入/节拍的单调间隔超过 `raw_interval_seconds * 2.5` 时写 `sampling_gap` 事件（含 `gap_seconds`）。写入失败不推进该基线，因此恢复后的下一次成功写入会报告完整间隔；没有新样本到期的节拍仍视为健康。时钟跳变检测：墙钟增量与单调增量差异超过 5 秒（或本地日期回退）时写 `clock_jump` 事件（可含 `delta_seconds`）；按日期追加写入避免覆盖已有历史。
- `[alerts] enabled=false` 会关闭规则评估、告警发送/轮询、待发告警队列及所有告警事件类型；daemon 仍继续采集、落盘历史与调度每日报告（关闭告警时不会为告警调用飞书）。启用告警时复用 v0.3 状态机/取值与单在途异步飞书发送（有界一条最新待发队列）；触发/升级/恢复/发送成功/发送失败写入事件日志，失败同时打印简短脱敏 stderr 并继续运行。存储错误写 `storage_error` 事件（限频每 60 秒一次）并继续运行；运行期事件追加（包括告警触发/发送、日报准备启动失败等）统一走有界异步队列/worker，事件锁被占也不会冻结采样或退出。启动目录/锁失败以及启动事件日志（`daemon_start`）写入失败仍打印本地化错误并退出 1。
- daemon 自动每日报告：本机时区 `daily_time`（默认 10:00）每个本地日期一次；到期时在 `report.lock` 下从磁盘重新读取最新 state，`state.last_report_date=YYYY-MM-DD` 为**非递减水位**（当日或时钟回退后的更早日期被抑制；水位绝不倒退）。手动 `report --send` 只绕过 `daily_time` 计划时刻判断，绝不绕过已发送日期水位：daemon 先发后手动同日被拒绝，两次手动同日第二次也被拒绝。若当天 `daily_time` 后首次启动且当日未处理，则补发一次；`report.enabled=false` 跳过调度；`storage.enabled=false` 时打印本地化 stderr 警告（每本地日期一次）并继续。失败重试最多 **3 次（总尝试次数）且间隔至少 300 秒**，状态持久化在 `state`（`pending_report_date`、`report_fail_count`、`report_last_attempt_epoch`）；同一日期失败 3 次后不再尝试。报告文本先归档（`reports/report-YYYYMMDD-HHMM.txt`，fsync）再发送，随后在联系飞书前原子 fsync 写入 `<dir>/report.pending`（date、attempt_ts、attempt、status=attempt）；该发送意图记录写入失败则不发送。24h 窗口无记录时跳过、写 `report_skipped` 事件且**不改 state**（不标记已发送），daemon 仅在内存中抑制该重试间隔内的再次检查，重启或有数据后的补发仍可发送一次。**报告调度在采样循环内只做廉价的本地缓存/时间判断**：未到 `daily_time` 或缓存 state 判断未到点时，`report_async_begin()` 不做任何存储 I/O（不打开 `report.lock`/不写 PID、不读/合并 state、不做 receipt/事件对账）。本地判断到点后才启动异步准备子进程：打开/写 PID `report.lock` 后通过 `SCM_RIGHTS` 把锁 fd 交给 daemon 主进程并丢弃子进程副本（主进程成为唯一锁持有者；子进程通过控制管道由父进程监督用于清理）、读取并合并 state、对账 receipt/事件、在持锁状态复核是否到点、生成/归档报告；启动对账以及送达后/失败后的 state 修复也在后台子进程运行，因此采样循环绝不扫描事件日志或 fsync state。报告 worker 子进程忽略 SIGTERM/SIGINT/SIGHUP 并由父进程控制生命周期，因此 systemd control-group 信号不会在凭证/重试状态落盘前丢掉 `report.lock` 或杀死 finalizer。准备期间 SIGTERM 及时杀死/回收子进程且不消耗尝试次数，准备/发送期间历史写入持续进行。准备/后台子进程开始工作前关闭继承的 daemon/report 锁与多余 fd，并通过 `PR_SET_PDEATHSIG` 加父 PID 检查绑定生命周期，因此外部 SIGKILL 后的孤儿不会持锁或阻塞重启。**发送前/启动时用持久凭证 `report.receipt` 与 `report_sent` 事件对账**，且对账按显式 `report_date`（`report_sent` 的 `ts` 为完成时间）：跨午夜开始/送达报告补写的是开始日期而非完成日期；凭证/事件证据在 `report.lock` 下补写 `state.last_report_date` 并可在后台修复 state。若 webhook 已送达且 receipt 凭证已落盘、仅 state 保存失败，daemon 写 `storage_error` 事件、打印本地化明确状态保存失败警告、在内存保留已送达水位，由后台子进程修复 state 且**不重发 webhook**（`report_sent` 只写一次）；后续每日日期仍可调度，重启会用 receipt/事件证据抑制重复。若 **receipt 与 state 水位均持久化失败**，不会发出 durable Stage-1：finalizer 持续重试必需持久化、父进程打印一次本地化 `report.err.persist_retry` 失败状态、主进程持有的 `report.lock` 保持锁定（不完成/不释放 in_flight、不允许并发手动发送），存储恢复后写入 durable 凭证并完成本次尝试。飞书确认后 finalizer 会把 pending 标为 `status=delivered`（该写入也失败则保留 `status=attempt`）；若到有界关停重试预算耗尽仍无法写入必需凭证，daemon 退出 1 **并保留持久 `report.pending` 记录**（不再只靠内存）。存储恢复后，同日 daemon 重启与手动 `report --send` 都会看到 pending 并以本地化未确认送达/`report.pending` 提示拒绝重发（daemon 跳过并有界复查，手动退出 1）；需人工核实飞书后手动移除 `<dir>/report.pending` 才允许新发送。日期为今天或更晚的 pending 保守阻止发送；无法读取/损坏的 pending 同样保守阻止；早于今天的旧 pending 视为过期并在新尝试时覆盖。失败收尾同理：只有在失败次数/待重试日期/最近尝试 epoch 真正持久化成功后才宣布 durable 完成；若 state 保存失败则持锁重试并写入/更新 pending `status=failed`（保留 date/attempt/attempt_ts）。若重试预算先耗尽，daemon 退出 1 并留下该失败尝试 pending 记录；恢复后重启会把它合并进 `state`（持久化失败次数/最近尝试 epoch 并清除 pending）并继续遵守 300 秒退避/3 次上限，而手动发送在 pending/state 退避内或达到上限时也会以本地化退避错误拒绝；正常凭证/状态持久化路径会清除 pending，不留下残留记录。单在途飞书 curl 任务由启动者拥有：报告仅处于准备阶段时若告警 curl 启动，daemon 继续轮询/完成该告警，报告准备完成后等待飞书空闲再启动发送，不会因短暂 `busy` 消耗报告尝试次数。发送阶段异步；**所有完成路径——成功、发送/准备失败、无数据跳过、缺 webhook/curl 启动失败，以及 finalizer fork/pipe 启动失败——都把持久化排队到异步收尾 worker（或保存在内存中由 `report_async_poll()` 重试启动），父进程保留 `report.lock` 并以有界非阻塞 read/`waitpid(WNOHANG)` 轮询**；daemon 采样循环不执行任何阻塞的报告完成事件/状态 flock 或 fsync。成功收尾先把 **receipt -> state 水位** 作为持久阶段写入并通知父进程，之后才尝试可能阻塞的 **`report_sent`** 事件追加（诊断错误事件随后）；失败收尾同样先持久化失败次数/退避/最近尝试时间再追加 `report_failed`。因此 `report_sent` 事件锁被占或收尾期间收到 SIGTERM 都不会丢失凭证或重试计数，重启对账后不重发/继续遵守 300 秒退避；事件追加失败本身也不会丢弃已落盘凭证/状态。取消/关闭时先等待该持久阶段完成（凭证/必要状态尚未落盘前绝不杀 finalizer 或释放 `report.lock`）；若子进程报告持久化失败或在 durable 阶段前死亡，父进程在保留主进程锁的前提下有界同步重试必需持久化。只有在 durable 凭证/退避状态确实落盘后才给待追加诊断事件一个有界宽限时间并放弃/杀死该事件追加；若到截止时间仍无法持久化，shutdown 返回/打印 `report.err.cancel_state`、保留 finalizer/锁状态而不是静默丢弃凭证，daemon 以本地化错误退出 1。事件锁被占、存储缓慢（含 receipt 写入超过 250 ms）时采样与 SIGTERM 仍保持响应。关闭/取消前先 poll 已完成但尚未 poll 的发送，再以**当前墙钟时间**作为完成事件时间戳启动/推进收尾（`report_date` 仍为调度日期，跨午夜收尾归入新一天事件文件）；`daemon_stop` 事件也由有界子进程写入，事件锁被占也不阻塞退出。投递成功与状态保存失败分开报告：已送达但状态保存失败才打印 delivered 状态失败警告；发送失败且状态保存失败打印发送失败加状态保存失败，绝不声称已送达。`report --send` 发送前对账凭证/`report_sent` 事件与 `report.pending`，遇到未确认送达或失败退避/次数上限时以本地化错误拒绝并退出 1；送达成功但 state 保存失败时打印本地化“已发送但保存状态失败”错误并退出 1，后续仍可对账补齐。
- 挂载同比要求当前与前一日 24h 窗口完整，并按**有效持久化挂载周期** `max(raw_interval_seconds, disk_usage_seconds)` 检查内部覆盖：探测可按 `disk_usage_seconds` 运行，但历史每个 raw tick 最多落一条挂载记录，因此期望样本数、边界容差与最大间隔使用较大周期（例如 raw=300/disk=5 按 300 s 周期判定）。样本数达到期望约 90%、相邻样本最大间隔不超过 3 倍有效周期、两端边界附近有样本覆盖；窗口中部大片缺失或前一日历史稀疏时显示“无对比”。
- 测试专用时钟注入：`MTRTOOL_TEST_NOW_EPOCH=<非负 epoch 秒>` 使 daemon 以该 epoch 为墙钟基准随单调时钟前进，并使 `export`/`report` 把它当作当前时间。**生产环境切勿设置**，仅用于可重复的日报/导出/报告测试。`MTRTOOL_CURL_PATH`（fake curl）同样仅测试用。

### `mtrtool export`

```
mtrtool export [--config <path>] [--lang zh|en] --range 1h|24h|7d \
  [--from <epoch|'YYYY-MM-DD HH:MM:SS'>] [--to <epoch|'YYYY-MM-DD HH:MM:SS'>] \
  --type host|disk|mount|service [--name <dev|mount_key|hash|cgroup_path>] --out <file.csv>
```

- 范围：单独 `--range` 以当前时间为结束、`end - range` 为开始；`--from`/`--to` 覆盖边界，支持非负 epoch 秒或本地 `YYYY-MM-DD HH:MM:SS` / `YYYY-MM-DDTHH:MM:SS`；只给 `--from`/`--to` 之一且无 `--range`、时间非法或 `start >= end` 为用法错误。`--range 1h|24h|7d` 与自定义起止都支持；导出写入 `[start,end]` 内的**原始存储记录**（非聚合行）。
- 类型与 CSV 表头（ASCII；本地时间列 `YYYY-MM-DD HH:MM:SS`；非有限数值写 `--`）：
  - `host`：`epoch,time,cpu_pct,mem_used_mb,mem_total_mb,mem_util_pct,swap_used_mb,swap_total_mb,swap_util_pct,net_public_tx_mbps,net_internal_tx_mbps,disk_read_kbps,disk_write_kbps,io_await_ms,io_svctm_ms,io_busy_pct,load1,load5,load15`
  - `disk`：`epoch,time,disk,read_kbps,write_kbps,await_ms,svctm_ms,busy_pct`
  - `mount`：`epoch,time,hash,key,mount,used_bytes,total_bytes,avail_bytes,use_pct,stale`（`stale` 为 `1`/`0`）
  - `service`：`epoch,time,hash,path,name,tasks,cpu_pct,memory_bytes,input_bps,output_bps`
- `--name`：`disk` 为设备名（如 `vda`）；`mount` 为 `mount_key`（经 FNV-1a 64 哈希）或 16 位十六进制 hash；`service` 为 cgroup 相对路径或 16 位 hash；`host` 拒绝 `--name`。省略 `--name` 时，该类型**全部序列**按序列名升序写入**同一个 `--out` CSV**，每行带标识列（`disk`、`hash/key`、`hash/path/name`）。meta 缺失时回退到传入的 key/哈希。
- `--name` 的 service 路径契约支持完整 cgroup 相对路径（最长 4095 字节，与持久化/meta 一致）或 16 位哈希；mount 同理。含逗号、双引号、CR/LF 的字段按 CSV 规则加引号并双写引号（含特殊字符的 mount_key/显示名与 service 路径/名称均正确转义）；数值格式化与 locale 无关（即使逗号小数点 locale 也用 `.`）。导出在校验别名前先打开并持有实际输出父目录 dirfd，且不再把该 fd 转回路径字符串检查：直接把持有的父目录 `fstat` dev/ino 与存储根及存储树内逐目录 dirfd 遍历（`openat(..., O_NOFOLLOW)`）比较，用 `fstatat(pfd, basename, ..., AT_SYMLINK_NOFOLLOW)`（及 `O_PATH`+`fstat` 解引用目标）校验目的条目/目标是否匹配存储内普通文件、目录或符号链接目标 inode，随后相对同一 dirfd 用 `openat(O_CREAT|O_EXCL|O_NOFOLLOW, 0600)` 创建私有临时文件（尊重 umask、绝不放宽权限）、`renameat` 原子提交、失败用 `unlinkat` 清理；因此读取/写入/打开失败都会保留已有输出文件，目录身份在打开/检查间被换到存储路径或父目录路径被替换都无法把临时文件/rename 重定向到存储或替换内部条目；若 `--out` 路径别名指向历史存储文件（直接、相对路径、符号链接/realpath 目标、硬链接、历史文件本身是符号链接时的目录项与解引用目标）均以退出码 1 拒绝且不触碰该文件。无数据/无序列时不 rename、不创建/不修改任何输出文件（保留已有 CSV），向 stderr 打印本地化提示并返回可区分的“无数据”结果（退出码 **1**，与 I/O 错误区分）。退出码：`0` 成功且至少有一行数据（损坏文件跳过并在 stderr 警告）；`1` 运行错误（配置加载、输出别名/打开/写入失败、读取 I/O）或无数据；`2` 用法错误（非法 range/time/type/name、缺少 `--out`、选项用于错误子命令）。错误提示本地双语并输出到 stderr。
- 历史库 API（`src/storage.c/.h`、`src/history.c/.h`）：仅打开与 `[start,end]` 本地日期相交的日期文件流式读取（不读范围外文件）；聚合按 epoch 整桶对齐 `bucket_start = floor(epoch / B) * B`，预设 `1h→10s`、`24h→60s`、`7d→300s`（也支持自定义起止/B），每桶输出 `record_count` 与每指标 `avg/min/max/count`；缺失桶保持 gap（`record_count=0`、`avg/min/max=NAN`、`count=0`，绝不伪造 0）。

### `mtrtool report`

- `mtrtool report [--config <path>] [--lang zh|en]` 从存储计算过去 24h 报告并仅打印到 stdout：不归档、不改 state、不写事件；无数据或存储禁用打印本地化错误并退出 1。`mtrtool report --send` 获取 `report.lock`、重新读取最新 state、对账送达凭证/`report_sent` 事件，即使手动绕过每日时刻也拒绝同日重复发送（退出 1，本地化“已发送”提示），先通过已校验 dirfd 原子写入 `reports/report-YYYYMMDD-HHMM.txt`（0600，fsync）再经飞书发送，按 receipt -> state 水位 -> `report_sent` 事件顺序持久化送达凭证（事件追加失败不丢 receipt/state 凭证），成功更新 `state.last_report_date` 水位，写 `report_sent`/`report_failed`/`report_skipped` 事件，成功打印本地化提示（退出 0），失败打印脱敏错误（退出 1）。若已送达但 state 保存失败，会写 `report_sent` + receipt + `storage_error`，内存中保留水位（同进程不重发），打印本地化明确错误后退出 1；后续发送/重启通过对账补齐 state 并继续拒绝重发。手动 `--send` 忽略 `report.enabled`（显式用户请求），失败会记录重试状态供 daemon 使用；daemon 日报与 `report` 共用 `report_generate()`。无数据跳过只写 `report_skipped`、不改 state 并退出 1。
- 窗口：`[now - 24h, now]` 含边界；若窗口内最早 host 记录比请求起点晚超过 2 个有效 host 采样间隔，则按实际范围统计并在报告注明不足 24 小时；有效 host 采样间隔为 `max(raw_interval_seconds, interval_seconds)`（fast 样本每个采集周期最多落盘一条），期望记录数 = `floor((now - 生效起点) / 有效采样间隔) + 1`。采样覆盖率 = 实际/期望，采样中断次数统计窗口内 `sampling_gap` 事件。
- 报告内容（纯文本，按 language 中英，缺失/空数据项显示 `--`/"无数据"）：标题、主机、本地时间、窗口、运行时长与 load（host 记录中保存的 load；uptime 读 `/proc/uptime`）、CPU 平均/峰值、内存平均/峰值（MB/% 与总量）、Swap 平均/峰值、各挂载当前使用率（used/total）、24h 峰值、与前一日 24h 峰值变化（百分点；当前窗口不足 24h，或当前/前一 24h 窗口在两端没有足够样本覆盖时显示“无对比”，单个前一窗口样本或部分窗口绝不计算对比；stale 标记）、磁盘 IO 读/写均峰、await 峰值、busy 峰值、公网/内网出带宽均峰 Mbps、按 24h 内存峰值排序的 Top 5 服务（名称、内存峰值、CPU 峰值；生成时直接从系列枚举推进有界 top-5 与总数，不复制全量服务哈希列表、不保存每服务 4 KiB 路径，且只为选中的 top ≤5 流式查询 `services.tsv` 名称）、读事件日志统计的告警摘要（触发/升级/恢复/发送失败次数）、采样完整性（记录/期望/覆盖率/中断次数）。

### 配置新增项

| 节/键 | 默认值 | 校验 |
|---|---|---|
| `[storage] enabled` | `true` | 布尔；`false` 时 daemon 只采集+告警，不建目录/事件/历史/报告（也不取锁） |
| `[storage] dir` | `/var/lib/mtrtool` | 非空绝对路径；非空环境变量 `MTRTOOL_STORAGE_DIR` 以相同规则覆盖 |
| `[storage] raw_interval_seconds` | `5` | 整数 1–300 |
| `[storage] raw_retention_days` | `7` | 整数 1–3650 |
| `[storage] event_retention_days` | `30` | 整数 1–3650 |
| `[storage] report_retention_days` | `30` | 整数 1–3650 |
| `[report] enabled` | `true` | 布尔 |
| `[report] daily_time` | `10:00` | 严格本地 `HH:MM` 00:00–23:59 |
| `[ui] default_range` | `1h` | `1h`/`24h`/`7d`（预留给 v0.4b TUI） |

既有配置键、默认值、校验、错误行号、未知键/段警告与权限提示全部保持兼容；`[alerts] enabled` 仍默认 `false`。新增校验细节（`raw_interval_seconds`/保留天数/范围、`storage.dir`、`storage.enabled`/`report.enabled` 布尔值、`daily_time`、`ui.default_range`、存储环境变量覆盖）按 `--lang zh|en` 本地化并保留 `path:line`；配置与机器输出（含 `/proc/loadavg` 与 `/proc/uptime`）的数值解析/格式化使用 C locale（小数点为 `.`），逗号小数点 locale 不会破坏配置加载、load average、JSONL 或 CSV。由于默认 `storage.enabled=true` 且 `dir=/var/lib/mtrtool`，未配置可写目录时直接运行 `daemon`/`watch` 会输出本地化错误并退出 1（测试/一次性运行请设置临时 `[storage] dir` 或 `enabled = false`）。默认配置文件不存在回退内置默认值时同样应用 `MTRTOOL_FEISHU_WEBHOOK`、`MTRTOOL_FEISHU_SECRET`、`MTRTOOL_STORAGE_DIR`。

### systemd 系统服务（示例；由维护者手工安装）

`systemd/mtrtool.service` 已更新为设计文档 §6 的系统服务示例（`User=ubuntu`、`Group=ubuntu`、`ExecStart=/usr/local/bin/mtrtool daemon --config /etc/mtrtool/config.ini`、`Restart=always`、`StateDirectory=mtrtool`、`Nice=10`、`MemoryMax=64M`、`EnvironmentFile=-/etc/mtrtool/feishu.env`）并设置 `KillMode=process`：`systemctl stop` 只向主 daemon 发送信号，由主进程监督报告/curl/probe 子进程，并在送达凭证/重试状态落盘后才释放主进程持有的 `report.lock`（即便实际收到的是进程组 SIGTERM，报告 worker 也忽略终止信号，锁/finalizer 不会被提前杀死）。`StateDirectory=mtrtool` 创建归属 `ubuntu` 的 `/var/lib/mtrtool`；`/etc/mtrtool` 必须为 `root:ubuntu 0750`，配置文件为 `root:ubuntu 0640`（或 `ubuntu:ubuntu 0600`），确保 `User=ubuntu` 可读且不对其他用户开放；密钥放 `/etc/mtrtool/feishu.env`（`root:root 0600`），systemd 以 root 读取 `EnvironmentFile` 后再降权，服务用户无需访问密钥文件。**本阶段 agent 未安装/启用服务，也未写 `/etc` 或 `/var/lib`。** 维护者安装命令：

```sh
sudo install -m 0755 mtrtool /usr/local/bin/mtrtool
sudo install -d -o root -g ubuntu -m 0750 /etc/mtrtool
sudo install -o root -g ubuntu -m 0640 config.ini /etc/mtrtool/config.ini   # 先编辑 [storage]/[report]/阈值
# 可选密钥文件，root 0600：
sudo sh -c 'umask 077; printf "MTRTOOL_FEISHU_WEBHOOK=...\nMTRTOOL_FEISHU_SECRET=...\n" > /etc/mtrtool/feishu.env'
sudo chown root:root /etc/mtrtool/feishu.env
sudo chmod 0600 /etc/mtrtool/feishu.env
sudo install -m 0644 systemd/mtrtool.service /etc/systemd/system/mtrtool.service
sudo systemctl daemon-reload
sudo systemctl enable --now mtrtool.service
sudo systemctl status mtrtool.service
journalctl -u mtrtool.service -f
```

本机 `systemd-analyze verify systemd/mtrtool.service` 仅报告预期的 `Command /usr/local/bin/mtrtool is not executable: No such file or directory`（开发机未安装二进制）以及与本项目无关的宿主单元 `/etc/systemd/system/tat_agent.service` 警告；`mtrtool.service` 未报告语法错误。

### 测试与验证

- `make clean && make` 在 `-std=c11 -O2 -Wall -Wextra -Werror` 下零警告，仅链接 `-lncursesw -lcrypto -lm`。`ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 make test` 以 ASan+UBSan 构建并运行 `build/test_unit`（全部通过且无 sanitizer 报告）。
- 测试只使用工作区临时目录（`build/test_tmp/mtrtool_XXXXXX`）、`MTRTOOL_CURL_PATH` 指向的 fake curl、注入时钟（`MTRTOOL_TEST_NOW_EPOCH`）与 fixture 文件；不写 `/var/lib` 或 `/etc`、不安装服务、不访问真实飞书/网络。旧 v0.3 `watch` 测试已按 v0.4a daemon 行为更新，并在生成配置中禁用存储。
- v0.4a 新增覆盖：配置新键默认/边界/错误行号/`daily_time`/`default_range`/`MTRTOOL_STORAGE_DIR`/默认配置回退及中英本地化校验细节与 `path:line`；记录编解码大小/小端/NaN/文件头 magic/version/size；追加/按范围读取/跨日期/损坏跳过/尾部截断/中断尾部修复（截断再追加并解码）/meta TSV 转义与去重/事件 JSONL/state/单实例锁/乱序追加不覆盖/事件非法 UTF-8 清洗；符号链接子目录在 ensure/读取/列表/清理中被拒绝且外部文件不受影响、历史扫描不完整时保留 meta；严格保留文件名匹配（删除合法旧 disk 文件，保留无关/非法带日期文件）、7/30/30 天边界与 meta 清理；10/60/300 秒聚合桶/对齐/gap/NAN/跨天/不读范围外文件与 `start=0,end=INT64_MAX,bucket=1` 溢出安全；export CLI 全类型/转义/`--name`/无数据退出 1/不可写/用法错误、历史别名拒绝（直接/相对/符号链接/硬链接）、临时文件+原子 rename 失败保留原输出、逗号 locale（`de_DE.UTF-8`）下 CSV/JSONL/配置数值稳定；报告生成中英内容/数值/24h 窗口/不足 24h/前窗覆盖不足/无对比/挂载峰值与对比/stale/服务 Top5/事件统计/采样完整性/空数据；报告调度（daily_time、同日一次、catch-up、最多 3 次 300 秒重试、时钟回退后非递减水位、无数据跳过不改 state、storage 禁用）与 CLI 打印/`--send`/失败/无数据/后有数据补发/state 保存失败退出 1/报告锁等待；daemon 子进程集成改用隔离 cgroup/mount/disk fixtures（不依赖宿主 `/`/cgroup）：5 s 原始记录、disk/mount/service 文件与 meta、事件 JSONL、告警发送与签名、告警禁用门控（规则启用也不调用 curl/不写告警事件）、事件/日志不泄漏密钥、SIGTERM/SIGINT 退出 0 及慢 curl 在途时报告中取消/回收、无残留 curl、异步报告不阻塞历史写入、重启追加不覆盖、SIGSTOP/SIGCONT 与历史写入失败恢复后的采样中断、单实例冲突退出 1、不可写/非法存储目录退出 1、storage 禁用仍告警并警告日报、日报 catch-up/跨 daily_time 触发/禁用/发送失败重试状态、daemon 运行时手动 `report --send` 抑制同日 daemon 重发、已送达但 state 保存失败重试保存且不重发 webhook 与重启不再重发、raw<sampling 样本时间戳对齐（无重复）与跨午夜滚动、无数据跳过不标记日期后重启补发、>512 服务与 >255 字节 cgroup 路径落盘 meta/历史并通过 export `--name` 导出。
- 第二轮审查新增覆盖：手动同日重发拒绝（daemon→手动、手动→手动）；送达凭证 + 仅 `report_sent` 事件对账与 state 损坏/修复、重启/关机/手动补写水位；报告准备子进程期间历史持续写入与 SIGTERM 及时退出且不消耗尝试/不调用 curl；分数秒/23:59:59→跨午夜真实样本墙钟 epoch（collector 与 daemon）；>1024 字节完整 service 路径导出（最长 4095 契约）；历史文件本身为符号链接时目录项与目标别名保护；无数据导出不触碰已有输出且不创建新文件；取消前 finalize 已完成但未 poll 的成功发送；当前/前一挂载窗口内部缺口与覆盖测试；host 失败/disk 成功去重与重试；800 服务哈希 upsert/无变化重复 tick 不重写文件/daemon meta inode+mtime 稳定；逗号 locale 下 daemon loadavg 有限；`storage.enabled`/`report.enabled` 中英本地化布尔校验；清理期间 meta 目录符号链接替换不影响外部元数据；锁文件符号链接/目录/硬链接拒绝；归档条目符号链接原子替换不触碰目标；umask 下导出保持 0600；事件 JSONL 残尾修复。
- 第三轮审查新增覆盖：跨午夜异步送达的 `report_sent` 带显式 `report_date` 与完成时间 `ts`，凭证/对账保留开始日期且允许次日报告；约 40 MB 多行事件历史下 `report_async_begin` 延迟远低于同步扫描预算（准备子进程及时取消）；报告准备期间触发告警时继续 poll/完成告警，报告等待后只发送一次且不因 `report_busy` 消耗重试；state/meta 旧可预测临时路径符号链接与最终符号链接均无法截断外部目标；state 不可写但已有 durable 凭证时释放 `report.lock`、仍允许次日报告并由后台维护修复 state；发送失败且 state 不可写时 finalizer 保持重试状态与 `report.lock` 而不会提前完成，待 state 恢复后持久化待重试日期/失败次数/退避/最大尝试（第七轮 P1-2）；history/events 追加拒绝被替换的子目录符号链接且外部目录不受影响，state/history/events/meta/validate 读取拒绝 FIFO/符号链接不阻塞；事件 flock 失败传播且不触碰已有日志；挂载覆盖 raw=300/disk=5；>16 盘（20 盘）通过 all-disk 迭代器落盘且快照仍限 16；64 服务多代 churn 的 meta 唯一性/内存行为；loadavg 快照捕获并在重试/错拍 tick 复用（fixture 改值不泄漏）；5 s 报告准备期间 SIGKILL 后子进程死亡、两把锁均空闲且新 daemon 可正常发送一次；确定性 meta dirfd barrier 测试使用绝对路径符号链接并验证原目录清理/外部文件不变。
- 第四轮审查新增覆盖：事件日志 flock 被占时异步报告收尾子进程不阻塞 daemon 历史采样，成功与失败收尾在 SIGTERM 下均 <1.5 s 退出；daemon 启动/运行期间祖先目录符号链接替换、路径含祖先符号链接启动、祖先目录被另一真实目录替换均被拒绝且目标树不受影响；截断/字段不全的 `report_sent` 残行不推进水位；旧事件日志不可读仍能找到更新 `report_sent` 证据且不重发，不完整扫描无证据时保守不发送并记录 `storage_error`；export 拒绝 `lock`/`report.lock`/`state`/`report.receipt`/history/events/meta/reports 的直接、相对、符号链接父目录/目标、硬链接别名且不改动原文件；sampling=30 s/raw=5 s 下 host 期望记录数 2881 正确；2500 retained + 50 stale service meta 清理流式原子重写，耗时/RSS 有界；跨午夜取消收尾把投递事件写入新一天文件且保留 `report_date`；发送失败+状态不可写时打印本地化重试持久化失败状态并保留锁/重试状态直到恢复（由第七轮 P1-2 更新）且不出现 delivered；确定性 append dirfd 替换 barrier 证明 history/events 写入旧目录；强制首个原子临时候选碰撞后重试新名且绝对 sentinel 未被触碰；碰撞的活跃幸存服务在跨代 churn 后仍可缓存查找且活表有界。
- 第五轮审查新增覆盖：所有异步报告完成路径（成功、失败、无数据跳过、缺 webhook/curl 启动失败，以及强制首次 finalizer fork 失败后的排队重试）在事件日志被锁时仍让采样/历史持续写入且 SIGTERM <1.5 s 退出；成功收尾先写 receipt + state 水位再写被阻塞的 `report_sent` 事件，等锁期间 SIGTERM 留下的持久凭证使重启不重发；严格顶层 JSON/字段类型/日历日期校验拒绝畸形、尾随垃圾、类型错误、必填键重复及非法月份/闰年日期（合法闰日接受）；存储活动根绑定跨 64 次获取/释放锁的 cache churn 不被淘汰，路径/祖先替换被拒绝且目标树不受影响；导出在别名检查后保持输出父目录 dirfd，父目录路径被换后 `openat`/`renameat`/`unlinkat` 只写原目录，内部 state 不被替换；4000 retained 服务流式 meta upsert 耗时/内存有界且原地更新与流式查询正确；4096 服务报告生成保持 top-5 内存/时间有界且只为 top 查询名称；当天事件日志不可写时 daemon 启动打印本地化错误、释放锁并退出 1；barrier 同步的阻塞收尾测试在 finalize 进入后、事件锁仍被占期间断言新的历史/磁盘样本继续写入。
- 第六轮审查新增覆盖：收尾协议分阶段——成功时 receipt/state 水位先落盘并通知父进程，失败时失败次数/退避/最近尝试时间先落盘，所有可能阻塞的诊断事件追加都排在其后；receipt 写入 >250 ms + SIGTERM 会等待凭证并保证同日重启不重发，持续 finalizer launch 失败则走同步凭证回退后再释放锁；失败 finalize 在 `report_failed` 事件锁被占时被 SIGTERM 终止仍保留状态，重启遵守 300 秒退避；缺 curl/不可执行 fake curl 且事件锁被占时持久化失败状态、采样继续、SIGTERM <1.5 s；运行期告警事件在事件锁被占时异步排队不阻塞采样、SIGTERM <1.5 s 且关闭时记录丢弃数量；日报调度未到点只用本地缓存（慢 state/barrier 证明不访问 lock/state，`report_async_begin` <0.15 s），到点慢 state 准备期间采样/SIGTERM 仍响应；导出别名检查改用 fd/inode 遍历与 `fstatat`（打开后把持有父目录移动到存储路径也会被拒绝且不写文件）；内嵌 NUL/二进制事件行在回调前跳过；非法 `YYYY-MM-DD` state 水位视为未发送并由有效事件证据恢复，合法闰日仍接受；12000 文件系列枚举 <1.5 s 且内存有界，报告服务枚举直接推进 top-5/总数；daemon 启动事件日志路径为目录（不依赖权限）时精确退出 1 并输出中/英本地化错误且释放锁。
- 第七轮审查新增覆盖：`systemd/mtrtool.service` 声明 `KillMode=process`；报告 worker 子进程忽略终止信号，daemon 主进程通过 `SCM_RIGHTS` 持有 `report.lock` fd 贯穿发送/收尾；慢 receipt 写入期间模拟进程组 SIGTERM（`kill(-pgid, SIGTERM)`）时 daemon 保持存活/锁不释放，先持久化 receipt+state 凭证，并发手动 `report --send` 等锁后以已发送拒绝且 curl 总请求仍为 1；receipt 与水位均失败且事件锁被占 + SIGTERM 时保持锁/重试，事件锁释放且存储恢复后凭证落盘、退出 0、同日重启零 curl；失败退避状态保存失败且事件锁被占 + SIGTERM 时同样保持锁/重试，恢复后写 state 与 `report_failed`、退出 0、300 秒内重启零 curl；仅 receipt 失败而水位成功时凭证有效并抑制同日重启重发。
- 第八轮审查新增覆盖：送达凭证持久化失败（receipt+水位均失败）超过关停重试预算时 daemon 退出 1 并留下 `report.pending` `status=delivered`；存储恢复后同日 daemon 重启与手动 `report --send` 都以本地化 `report.pending` 提示拒绝重发且零 curl；失败尝试状态持久化失败超过预算时退出 1 并留下 `report.pending` `status=failed`；退避内手动发送被拒绝（退出 1）且不产生额外 curl；恢复后同日重启把 pending 失败信息合并到 `state`（失败次数/最近尝试 epoch）并立即零 curl，仅在 300 秒后尝试第 2/3 次，达到 3 次上限后不再尝试；正常成功路径清除 `report.pending`。

### 未验证项 / 开放项

- 真实 systemd 系统服务安装与 7 天真实留存运行（合并后由维护者安装观察）。
- 真实飞书 webhook 告警与日报投递（测试使用 `https://example.invalid/...` 与 fake curl，未发起真实请求）。
- 真实主机时钟跳变/日期回退与午夜滚动通过纯函数/注入时间戳验证，未修改宿主时钟实测。
- daemon 不在时不补采；`[ui] default_range` 已解析校验但当前 TUI 尚未使用。
- v0.4b（5 页 TUI 改版：ANSI Shadow 启动页、黑/白/绿经典主题、固定 Y 轴上下限与单位/时间刻度、1h/24h/7d 历史范围 + 10s/1m/5m 聚合与实时拼接、断档显示、Services 加 PID/全列排序/详情、挂载 donut + `f` 手动刷新、帮助/按键更新）本阶段未实现，后续直接复用 v0.4a 存储/历史 API。

## 依赖与构建环境

- 构建工具：`gcc`（本机 13.3）、`make`。
- 头文件/库：`libncurses-dev`（Ubuntu 官方包，提供 `/usr/include/ncurses.h` 与 `-lncursesw`）、libcrypto（`libssl-dev` 已存在，链接 `-lcrypto`）。
- 运行时：使用系统已有的 `libncursesw6`、`libcrypto3` 与 `/usr/bin/curl`（飞书 webhook 发送用，仅在告警与 `test-feishu` 时调用），**不新增运行时依赖**。

## 构建、测试与运行

```sh
make
make test
./mtrtool --help
./mtrtool --version
./mtrtool --lang en --help
./mtrtool                 # 启动 TUI（需要真实 TTY 且 TERM != dumb）
./mtrtool tui --lang en   # 英文界面
./mtrtool test-feishu --config ~/.config/mtrtool/config.ini  # 发送测试消息
./mtrtool daemon --config ~/.config/mtrtool/config.ini      # 常驻守护（watch 为别名）
./mtrtool export --range 1h --type host --out host.csv      # 导出 CSV
./mtrtool report --config ~/.config/mtrtool/config.ini      # 打印过去 24h 报告
./mtrtool report --config ~/.config/mtrtool/config.ini --send  # 经飞书发送并归档
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 make test
```

说明：`make test` 需要从仓库根目录执行（测试读取 `tests/fixtures/`，临时目录位于 `build/test_tmp/`）。默认子命令为 `tui`；非 TTY 输入/输出或 `TERM=dumb` 会输出本地化错误并非零退出。`test-feishu` 确认成功退出 0、失败退出 1；`daemon`/`watch` 在初始化/存储/锁/采集器失败、启动事件日志写入失败，或收到信号优雅停止时有界重试后仍无法持久化送达凭证/重试状态（本地化 `report.err.cancel_state`；此时保留持久 `report.pending` 记录使恢复/重启后仍能保守防重发或保留失败退避）时退出 1，正常收到信号优雅停止退出 0；`export` 按上文退出 0/1/2；`report` 成功退出 0、错误/无数据退出 1。`make test` 会同时构建 `mtrtool`，因为测试包含 `daemon`/`watch`、`export`、`report` 与 `test-feishu` 的 fake curl + 注入时钟子进程集成测试。

## 配置

- 默认路径：`~/.config/mtrtool/config.ini`，可用 `--config <path>` 覆盖；示例见 [`config.example.ini`](config.example.ini)。
- 优先级：命令行 > 环境变量 > 配置文件 > 内置默认值。
- 环境变量：`MTRTOOL_FEISHU_WEBHOOK`、`MTRTOOL_FEISHU_SECRET`、`MTRTOOL_STORAGE_DIR`（非空时按相同校验规则覆盖配置文件中的 `webhook`/`secret`/`[storage] dir`；默认配置文件不存在回退到内置默认值时同样应用）。`MTRTOOL_CURL_PATH` 仅用于测试/兼容地覆盖 curl 可执行文件路径（默认 `/usr/bin/curl`；生产环境不要设置；测试指向 fake curl 脚本）。**仅测试用**墙钟注入：`MTRTOOL_TEST_NOW_EPOCH`（生产环境不要设置；用于日报/export/report 时间测试）以及报告准备延迟注入 `MTRTOOL_TEST_REPORT_PREP_DELAY_MS`（生产环境不要设置；仅用于测试异步报告准备期间的非阻塞/SIGTERM 行为）。仅测试用故障/屏障钩子：`MTRTOOL_TEST_EVENT_FLOCK_FAIL`（强制事件写入 flock 失败路径）、`MTRTOOL_TEST_CLEANUP_META_BARRIER=<dir>`（同步清理 meta dirfd 替换测试）、`MTRTOOL_TEST_APPEND_DIR_BARRIER=<dir>`（同步 history/events 追加 dirfd 替换竞争测试）、`MTRTOOL_TEST_ATOMIC_TEMP_FORCE_NAME=<name>`（强制首个原子临时候选碰撞以测试换名重试）、`MTRTOOL_TEST_DAEMON_CACHE_STATS=<path>` + `MTRTOOL_TEST_DAEMON_CACHE_LOOKUP=<hash>`（记录 daemon meta/ts 缓存计数与查找结果用于碰撞/churn 测试）、`MTRTOOL_TEST_FINALIZE_BARRIER=<dir>`（同步收尾在 receipt/state 之后、事件之前及失败事件测试）、`MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT=<n>`（强制前 n 次 finalizer fork 启动失败以测试排队重试回退）、`MTRTOOL_TEST_EXPORT_PARENT_BARRIER=<dir>`（同步导出父目录 dirfd 替换竞争测试）、`MTRTOOL_TEST_EXPORT_BEFORE_ALIAS_BARRIER=<dir>`（同步导出别名检查前目录身份变化测试）、`MTRTOOL_TEST_RECEIPT_DELAY_MS=<ms>` + `MTRTOOL_TEST_RECEIPT_BARRIER=<dir>`（延迟/标记 receipt 写入用于慢凭证取消测试）、`MTRTOOL_TEST_STATE_LOAD_DELAY_MS=<ms>` + `MTRTOOL_TEST_STATE_LOAD_BARRIER=<dir>`（延迟/标记 state 读取用于异步调度测试）；生产环境切勿设置。测试/容器路径覆盖：`MTRTOOL_DEV_ROOT`、`MTRTOOL_SYS_DRM_ROOT`、`MTRTOOL_NVIDIA_SMI_PATH`、`MTRTOOL_PROC_MOUNTS`、`MTRTOOL_CGROUP_ROOT`、`MTRTOOL_MOUNT_PROBE_HELPER`、`MTRTOOL_PROC_DISKSTATS`、`MTRTOOL_SYS_BLOCK_ROOT`、`MTRTOOL_PROC_LOADAVG`（未设置或为空时保持本机默认路径）。
- **切勿把真实 webhook 或 secret 提交到仓库。** 推荐用环境变量或权限为 `0600` 的配置文件；若配置文件含非空 webhook/secret 且对 group/other 可读，程序只打印风险警告，不自动修改权限。
- 默认配置文件不存在时回退到内置默认值；显式传入的 `--config` 文件不存在或解析失败会报错并退出非零。
- 配置项覆盖：`[general] language`；`[sampling]` 的 `interval_seconds`、`history_seconds`（每个序列的历史点数与图表最大窗口）、`disk_usage_seconds`、`services_seconds`；`[network]` 公网/内网接口列表（逗号分隔，默认 `eth0` / `tailscale0`）；`[storage]` 的 `enabled`（`true`）、`dir`（`/var/lib/mtrtool`，绝对路径）、`raw_interval_seconds`（5）、`raw_retention_days`（7）、`event_retention_days`（30）、`report_retention_days`（30）；`[report]` 的 `enabled`（`true`）、`daily_time`（`10:00`，严格 `HH:MM`）；`[ui]` 的 `default_range`（`1h`/`24h`/`7d`，预留给 v0.4b TUI）；`[alerts] enabled`（默认 `false`）；`[alerts.feishu]` 的 `webhook`/`secret`/`timeout_seconds`；六条规则 `[rules.cpu]`、`[rules.memory]`、`[rules.swap]`、`[rules.disk]`、`[rules.io_busy]`、`[rules.await]` 的 `enabled/warn/crit/for_seconds/cooldown_seconds`（默认阈值不变；阈值同时用于 TUI 着色；daemon 评估启用的规则）。启用告警步骤：设置 `[alerts] enabled = true`、配置 webhook/secret、至少保留一个规则启用；详见 `config.example.ini` 注释。注意默认启用存储（`dir=/var/lib/mtrtool`），测试/一次性 daemon 运行若无写权限须设置临时 `[storage] dir` 或 `enabled = false`。

## 指标口径摘要（v0.2 已实现）

所有速率均用单调时钟真实间隔 `Δt` 计算；计数器回退（Δ<0）丢弃该样本并重建基线；不可用数据显示 `--`。

| 指标 | 数据源 | 口径 |
|---|---|---|
| CPU 利用率 % | `/proc/stat` 首行 `cpu` | `busy = total - idle - iowait`；`Δbusy / Δtotal × 100` |
| 内存 / Swap | `/proc/meminfo` | 内存 `used = MemTotal - MemAvailable`（MB 与 %）；Swap 单独计算 `SwapTotal - SwapFree` |
| GPU | `/dev/nvidia*` + `nvidia-smi` 或 AMD sysfs | 存在 GPU 才采集（2 s）；异步非阻塞查询且每轮读取有界（500 ms 超时、信号安全、50 ms 轮询、暂停期间回收），保留首行并排空多 GPU 长输出，逐字段 `[N/A]`、显存两端独立格式化，暂停完成保留完成时间戳；无 GPU 不产生子进程并显示本地化提示 |
| 公网 / 内网出带宽 Mbps | `/proc/net/dev`（完整扫描） | 配置接口的 `Δtx_bytes × 8 / 1_000_000 / Δt`；默认 public=`eth0`、internal=`tailscale0`；多个逗号分隔接口求和；忽略 `lo`；概览标签显示配置接口，单网卡口径误差已在架构文档标注 |
| 磁盘使用 | 逐挂载 helper 子进程（`stat`/`statvfs`/`statfs`） | 本地白名单；helper 校验 `statfs` magic 与记录 fstype（overmount NFS/FUSE 拒绝并标记陈旧）；每挂载最多一个在途 helper；超时/取消 SIGKILL+WNOHANG 不等待，D 状态 helper 不阻塞主进程退出；健康挂载独立发布、失败/超时为 `[陈旧]` NAN；`getline`/`mount_key`、解码溢出跳过；df 口径；按 `st_dev` 去重（默认 5 s） |
| 磁盘读/写 KB/s | `/proc/diskstats` | 仅整块物理盘（跳过分区与 `dm-*`/`md*`/`zd*`/虚拟拓扑/`slaves` 等；聚合覆盖全部物理盘，详情最多 16 块）：使用读取时时间戳的 `Δsectors × 512 / 1024 / Δt` |
| IO await ms | `/proc/diskstats` | `(Δms_reading + Δms_writing) / Δ(reads + writes)`（分母为 0 显示 `--`） |
| IO svctm ms | `/proc/diskstats` | `Δms_doing_IO / Δ(reads + writes)`（近似口径；分母为 0 显示 `--`） |
| IO busy % | `/proc/diskstats` | 每块物理盘：`Δms_doing_IO / Δwall_ms × 100`；概览取各盘 busy% 最大值（0-100），页 3 显示每盘各自值 |
| 服务表 | cgroup v2 | Service / Tasks / %CPU / Memory / Input/s / Output/s；覆盖活跃 systemd 系统/用户服务、`.scope` 与 Docker scope；排除 `.slice`/非服务 cgroup；dirfd openat 身份/读取 + 完整路径滚动哈希；按 CPU/内存/IO 三键各维护有界流式 top-K 最小堆（K=512），去重并集快照上限 1536 并 qsort；`io.stat` 逐行流式读取；空可读 `io.stat` 基线后零流量，缺失/格式错误 `--`；采样间隔 2 s |

## TUI 按键（v0.2 已实现）

页面：`1` 总览、`2` 服务、`3` 磁盘详情。每项折线指标显示当前值 + Braille 折线图 + Y 轴 min/max 标注；无数据显示 `--`；窗口内无数据时显示空坐标。

按键：`1/2/3` 切页；`←/→` 切换时间窗口（60s / 5min / 15min，超过 `history_seconds` 自动截断）；`↑/↓` 滚动或选择服务行；`l` 中英切换；`p` 暂停/恢复采样与显示刷新；`r` 清空历史并重建基线；`c/m/i` 服务按 %CPU / 内存 / IO 排序；`?` 可滚动帮助浮层（`↑/↓`/`PgUp`/`PgDn`/`j/k` 滚动，其他键关闭，固定提示行）；`q` 退出。

## 飞书告警、daemon/`watch`、`report` 与 `test-feishu`（v0.3 + v0.4a）

- 告警规则与状态机语义已在 `src/alerts.c` 中实现，详见上文：持续越线（`for_seconds`）、滞回恢复（`value <= warn`；CRIT 降回 WARN 用 `value <= crit`）、同级冷却、级别升级绕过冷却、恢复通知、禁用/NaN/采集组未更新时跳过，以及本地化事件说明。
- `mtrtool daemon`（及 `watch` 别名）使用现有 collectors 采样、落盘定长历史与 meta、写 JSONL 事件、对快照评估启用规则、通过单在途异步 curl 发送 FIRING/ESCALATED/RECOVERED 告警、检测采样中断/时钟跳变并运行每日报告。它不进入 curses、不需要 TTY。`mtrtool report --send` 与 daemon 日报复用同一套飞书发送/签名/脱敏/报告逻辑；TUI 保持只读。
- 飞书自定义机器人 webhook：JSON `msg_type: "text"`，含主机名、本地化规则名、级别、当前值、阈值、持续时间、可读时间与 epoch，以及事件/说明（`alert->message` 非空时作为附加说明）。可选签名：`Base64(HMAC-SHA256(key = secret, msg = timestamp + "\n" + secret))`，JSON 顶层附 `"timestamp"`（Unix 秒）与 `"sign"`；无 secret 时两者都不出现。通过 `fork` + `exec /usr/bin/curl` 发送（不链接 libcurl；`--silent --show-error --max-time <timeout> -X POST -H 'Content-Type: application/json' --data-binary @- <webhook>`，JSON 经 stdin 传入）。成功要求 curl 退出码 0 **且** 响应是完整合法的 JSON 对象，并且其**顶层** `code` 或 `StatusCode` 字段为数值 `0`（字符串 `"0"`、嵌套值如 `{"data":{"code":0}}`、畸形 JSON 与尾随垃圾均拒绝）；空响应按失败处理。失败只输出简短、截断且脱敏的原因到 stderr，从不打印完整 webhook/secret。
- `mtrtool test-feishu` 同步发送一条本地化测试消息：成功向 stdout 打印本地化成功信息并退出 0；失败经 stderr（`error.runtime`）输出本地化脱敏错误并退出 1。
- 日报投递（daemon 在 `daily_time` 或 `report --send`）：报告文本先归档到 `reports/report-YYYYMMDD-HHMM.txt`，再按相同 webhook/签名/curl/成功判定/脱敏规则以 `msg_type: "text"` 发送，并写 `report_sent`（含显式 `report_date` 与完成时间 `ts`）/`report_failed` 事件与重试状态。缺少 webhook 或 URL 非法时以本地化脱敏错误/事件失败（daemon 继续运行并有界重试；CLI 退出 1）。成功投递后的收尾持久化按 receipt -> state 水位 -> `report_sent` 事件顺序执行，失败收尾先持久化失败次数/退避再追加 `report_failed`，避免事件锁阻塞时丢失凭证或重试计数。
- **切勿把真实 webhook 或 secret 提交到仓库。** 推荐使用 `MTRTOOL_FEISHU_WEBHOOK`/`MTRTOOL_FEISHU_SECRET` 或权限 `0600` 的配置文件；若配置文件含非空 webhook/secret 且对 group/other 可读，程序只打印警告，不自动改权限。测试仅使用 `https://example.invalid/...` 与 `MTRTOOL_CURL_PATH` 指向的 fake curl 脚本，不发送任何真实飞书请求。

`mtrtool daemon` 与 v0.4a **systemd 系统服务**使用步骤（`systemd/mtrtool.service` 仅为示例，未在开发机安装；由维护者执行）：

1. 构建并安装二进制：`make && sudo install -m 0755 mtrtool /usr/local/bin/mtrtool`。
2. 准备配置：`sudo install -d -o root -g ubuntu -m 0750 /etc/mtrtool && sudo install -o root -g ubuntu -m 0640 config.example.ini /etc/mtrtool/config.ini`（或 `0600 ubuntu:ubuntu`），编辑 `language`、阈值、`[storage]`（默认 `dir=/var/lib/mtrtool`）、`[report]`、`[alerts]`，需要告警时至少保留一个 `[rules.*] enabled = true`。
3. 注入密钥（推荐）：创建 root 所有、`root:root 0600` 的 `/etc/mtrtool/feishu.env`（如用 `umask 077` 并显式 `chown`/`chmod`），内容为 `MTRTOOL_FEISHU_WEBHOOK=...` 与可选 `MTRTOOL_FEISHU_SECRET=...`；systemd 以 root 读取后再降到 `User=ubuntu`；不要提交到仓库。
4. 先验证发送：`mtrtool test-feishu --config /etc/mtrtool/config.ini --lang zh`（或 `en`）。
5. 安装单元：`sudo install -m 0644 systemd/mtrtool.service /etc/systemd/system/mtrtool.service`；`StateDirectory=mtrtool` 会创建归属 `ubuntu:ubuntu` 的 `/var/lib/mtrtool`。
6. 启动并设开机自启：`sudo systemctl daemon-reload && sudo systemctl enable --now mtrtool.service`。
7. 查看状态与日志：`sudo systemctl status mtrtool.service`、`journalctl -u mtrtool.service -f`。启动日志为 `mtrtool daemon started: host=... rules=N storage=<dir>` 并写 `daemon_start` 事件；`SIGINT`/`SIGTERM`/`SIGHUP` 优雅停止并退出码 0。

## 路线图

- **v0.1**：架构文档 + 仓库骨架（Makefile、配置示例、systemd 单元、README、LICENSE、CLI/i18n/配置解析/Braille 画布/环形缓冲与单元测试）。
- **v0.2**：全部采集器 + `metrics` 环形缓冲接入 + TUI 三页折线图 + 中英实时切换 + 扩充 fixture/单元测试与 PTY 集成验证。
- **v0.3**：告警状态机 + 飞书发送/签名 + `watch` + `test-feishu` + fake curl 与子进程集成测试 + 资源测量。
- **v0.4a（当前）**：数据底座 —— 配置新增项、定长二进制历史存储/meta/事件/状态/锁/保留清理、历史读取/聚合/导出、daemon（`watch` 别名）、每日 24h 报告归档/发送/重试、`mtrtool report`、`mtrtool export`、systemd 系统服务示例、i18n/文档/测试/性能测量；真实 systemd 系统服务安装、7 天真实留存与真实飞书 webhook 投递需由维护者验证。
- **v0.4b（下一阶段）**：5 页 TUI 改版，直接复用 v0.4a 存储/历史 API（ANSI Shadow 启动页、黑/白/绿经典终端主题、固定 Y 轴上下限与单位/时间刻度、1h/24h/7d 历史范围 + 10s/1m/5m 聚合与实时拼接、断档显示、Services 加 PID/全列升降序/选中行详情、每挂载 donut + `f` 手动刷新、帮助/按键更新）。
- **后续**：Docker 容器名映射、nftables/云监控带宽口径、多机支持、Web UI（另行设计）。

## 许可证

MIT License，见 [`LICENSE`](LICENSE)（`Copyright (c) 2026 ottolsq`）。
