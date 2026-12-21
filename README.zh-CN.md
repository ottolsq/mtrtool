# mtrtool

[English](README.md)

极轻量、零第三方运行时依赖的 Ubuntu 单机终端运维工具（C11 + ncursesw，中英双语，Braille 折线图，飞书 Webhook 告警）。

- 架构文档：[`docs/architecture.md`](docs/architecture.md)
- 许可证：MIT（见 [`LICENSE`](LICENSE)）

## 项目简介与当前状态

`mtrtool` 面向 2 vCPU / 3.6 GiB RAM 的 Ubuntu 24.04 单机场景，提供低开销的终端仪表盘，展示 CPU、内存/Swap、GPU（如有）、公网/内网出带宽、磁盘使用与 IO、服务资源表，并计划支持阈值告警与飞书通知。

**当前阶段：v0.2 —— 全部真实采集器、内存环形缓冲、三页 ncursesw TUI 折线图与中英实时切换已实现。** `watch`、`test-feishu` 与飞书告警发送仍为占位，计划在 v0.3 实现。

已经可用：

- `Makefile`：`make` 构建仓库根目录的 `mtrtool`（`build/obj/*.o`），`-std=c11 -O2 -Wall -Wextra -Werror` 零警告；`make test` 在工具链支持时使用 ASan + UBSan 构建并运行单元测试；`make clean`。
- CLI 解析：`--help`/`-h`、`--version`（输出 `mtrtool 0.2.0`）、`--lang zh|en`、`--config <path>`、子命令 `tui`（默认）/`watch`/`test-feishu`；帮助与版本不需要 TTY，退出码 0；错误提示双语。
- 配置解析：`src/config.c` 实现 INI 解析（`[section]`、`key = value`、`#`/`;` 整行注释与安全行尾注释、空白裁剪、成对单/双引号、行号错误、未知键/未知段警告）、默认值、范围校验、`MTRTOOL_FEISHU_WEBHOOK`/`MTRTOOL_FEISHU_SECRET` 覆盖，以及含密钥配置文件权限过宽的警告（仅提示，不自动改权限）。
- 双语字符串表：`src/i18n.c`（`i18n_set_lang` / `i18n_get`，默认 zh，未知 key 返回 key 本身）；CLI、TUI 标签、帮助、占位、状态与错误提示均为双语。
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
  - 调度按最早到期采集器唤醒（异步 GPU 在途及挂载 helper 被杀后短回收窗口内每 50 ms）。挂载 helper 为独立子进程、各挂载独立发布；reset 发送 SIGTERM 不等待，超时/退出发送 SIGKILL 并 `waitpid(WNOHANG)`。环形容量按最小正采集周期计算，各采集组仅按自身时间戳追加；暂停期间完成的挂载/GPU 结果保留捕获的完成时间戳（保持 gap），不会在恢复时被重盖为新时间。顶栏/状态/底部显示主机、时间、页面、语言、窗口、运行/暂停、排序与按键提示；颜色在 `start_color()` 后初始化并退化单色。测试/容器路径覆盖环境变量：`MTRTOOL_DEV_ROOT`、`MTRTOOL_SYS_DRM_ROOT`、`MTRTOOL_NVIDIA_SMI_PATH`、`MTRTOOL_PROC_MOUNTS`、`MTRTOOL_CGROUP_ROOT`、`MTRTOOL_MOUNT_PROBE_HELPER`（未设置保持本机默认路径）。
  - 启动 curses 前检查并回退到 UTF-8 locale（`C.UTF-8`/`C.utf8`/`en_US.UTF-8`），仍非 UTF-8 时输出本地化错误并拒绝启动；使用 `newterm()` 在 terminfo 缺失时走本地化错误与清理路径。进入 alternate screen，处理 `KEY_RESIZE`，`q`/`SIGINT`/`SIGTERM` 退出时恢复终端与光标；非 TTY 或 `TERM=dumb` 输出本地化错误并非零退出。
- 单元测试（`tests/test_unit.c` 与 `tests/fixtures/`）：配置/默认值/环境变量/行号错误、i18n、UTF-8/locale、格式化、GPU 显存格式化、Braille 画布与折线（空/单点/平线/NaN/缩放/时间戳/断档/阈值线与历史越界/10→100 crit=95 交叉切分、2 行图 `0→84 vs crit=95` 同格参考线分类 `ui_chart_cell_class`）、环形容量覆盖（`interval_seconds=10/history_seconds=900`）、环形缓冲与 Δ、指标存储窗口/重置/槽位回收/`mount_key`/分组掩码、服务排序、工作区临时目录 fixture 采集测试：CPU/内存/网络、磁盘 IO await/svctm/busy/读取时钟/0-100 限幅/多盘聚合/无符号增量和溢出、格式错误/回退/缺失、堆叠拓扑、远程挂载白名单、磁盘 df/长挂载/去重、**helper 子进程挂载探测**（算术/调度测试改用确定性 fixture helper 输出、不依赖宿主根文件系统类型；`/proc` 伪装 ext4 的 magic 拒绝为独立真实 helper 测试；helper 打开/参数失败；延迟成功、第二次响应更短仍新鲜、device/fstype 身份变化使旧缓存失效、20 个别名按 `st_dev` 去重后新挂载可见、逐挂载 store 更新时间戳与暂停期挂载完成时间戳、永不返回保留旧值并超时陈旧、解码溢出路径探测前跳过、健康挂载在坏挂载挂起时独立发布、reset 卡住槽位不重复启动且销毁非阻塞）、cgroup v2 openat/深层路径/>8191 字节流式 `io.stat`、**同名不同 slice 服务按 cgroup 身份保留**、700 服务重复刷新耗时、**按实际 readdir 顺序选取 513 位之后服务**、**超出 512 位置的高内存/高 IO/低 CPU 服务进入 top-K 并集排序**、NVIDIA 异步成功/多 GPU 长输出/逐字段 `[N/A]`/超时/洪泛输出有界读取/信号销毁取消/暂停超时回收/暂停完成时间戳、无 GPU、调度与环形缓冲，以及剩余告警/飞书占位测试。
- 示例与配置：`config.example.ini`、`systemd/mtrtool.service`、`LICENSE`、`docs/architecture.md`（架构文档原文副本）。

仍为占位（调用返回 `MTRTOOL_ERR_NOT_IMPLEMENTED`；`watch` 与 `test-feishu` 向 stderr 输出本地化“尚未实现（计划于 v0.3 实现）”并以退出码 2 结束）：

- `src/alerts.c`：告警状态机与 `watch` 常驻循环。
- `src/feishu.c`：飞书 JSON 构造、HMAC 签名、`curl` 发送、`test-feishu`。

## 依赖与构建环境

- 构建工具：`gcc`（本机 13.3）、`make`。
- 头文件/库：`libncurses-dev`（Ubuntu 官方包，提供 `/usr/include/ncurses.h` 与 `-lncursesw`）、libcrypto（`libssl-dev` 已存在，链接 `-lcrypto`）。
- 运行时：使用系统已有的 `libncursesw6`、`libcrypto3` 与 `/usr/bin/curl`（未来飞书 webhook 发送用），**不新增运行时依赖**。

## 构建、测试与运行

```sh
make
make test
./mtrtool --help
./mtrtool --version
./mtrtool --lang en --help
./mtrtool                 # 启动 TUI（需要真实 TTY 且 TERM != dumb）
./mtrtool tui --lang en   # 英文界面
```

说明：`make test` 需要从仓库根目录执行（测试读取 `tests/fixtures/`）。默认子命令为 `tui`；非 TTY 输入/输出或 `TERM=dumb` 会输出本地化错误并非零退出。`watch` 与 `test-feishu` 仍为 v0.3 占位，退出码 2。

## 配置

- 默认路径：`~/.config/mtrtool/config.ini`，可用 `--config <path>` 覆盖；示例见 [`config.example.ini`](config.example.ini)。
- 优先级：命令行 > 环境变量 > 配置文件 > 内置默认值。
- 环境变量：`MTRTOOL_FEISHU_WEBHOOK`、`MTRTOOL_FEISHU_SECRET`（非空时覆盖配置文件中的 `webhook` / `secret`）。测试/容器路径覆盖：`MTRTOOL_DEV_ROOT`、`MTRTOOL_SYS_DRM_ROOT`、`MTRTOOL_NVIDIA_SMI_PATH`、`MTRTOOL_PROC_MOUNTS`、`MTRTOOL_CGROUP_ROOT`、`MTRTOOL_MOUNT_PROBE_HELPER`（未设置或为空时保持本机默认路径）。
- **切勿把真实 webhook 或 secret 提交到仓库。** 推荐用环境变量或权限为 `0600` 的配置文件；若配置文件含非空 webhook/secret 且对 group/other 可读，程序只打印风险警告，不自动修改权限。
- 默认配置文件不存在时回退到内置默认值；显式传入的 `--config` 文件不存在或解析失败会报错并退出非零。
- 配置项覆盖：`[general] language`；`[sampling]` 的 `interval_seconds`、`history_seconds`（每个序列的历史点数与图表最大窗口）、`disk_usage_seconds`、`services_seconds`；`[network]` 公网/内网接口列表（逗号分隔，默认 `eth0` / `tailscale0`）；`[alerts] enabled`；`[alerts.feishu]` 的 `webhook`/`secret`/`timeout_seconds`；六条规则 `[rules.cpu]`、`[rules.memory]`、`[rules.swap]`、`[rules.disk]`、`[rules.io_busy]`、`[rules.await]` 的 `enabled/warn/crit/for_seconds/cooldown_seconds`（阈值同时用于 TUI 着色；规则判定本身在 v0.3 实现）。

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

## 飞书告警与 `watch` 概述（计划于 v0.3 实现）

- 告警规则：`enabled`、`warn`、`crit`、`for_seconds`（持续越线后触发）、`cooldown_seconds`（同级冷却）、滞回恢复（`value <= warn` 恢复；CRIT 降回 WARN 用 `value <= crit`）、级别升级、恢复通知。
- 由 `mtrtool watch` 常驻进程负责采集、判定与发送；TUI 默认只读，不重复发告警。
- 飞书自定义机器人 webhook：JSON `msg_type: "text"`，消息含主机名、规则名（按语言）、级别、当前值、阈值、持续时长、时间戳；可选签名按 `timestamp + "\n" + secret` 做 HMAC-SHA256 后 Base64，附 `timestamp`/`sign`；通过 `fork` + `exec /usr/bin/curl` 发送，不链接 libcurl。`mtrtool test-feishu` 发送测试消息并打印结果（v0.3 实现）。

`mtrtool watch` 与 `systemd/mtrtool.service` 使用步骤（v0.3 起可用）：

1. 构建并安装二进制：`make && install -m 0755 mtrtool ~/.local/bin/mtrtool`。
2. 准备配置：`mkdir -p ~/.config/mtrtool && cp config.example.ini ~/.config/mtrtool/config.ini`，按需编辑；设置 `language`、阈值，以及（可选）`alerts.enabled = true`。
3. 注入密钥（推荐）：创建权限 `0600` 的 `~/.config/mtrtool/feishu.env`，内容为 `MTRTOOL_FEISHU_WEBHOOK=...` 与可选的 `MTRTOOL_FEISHU_SECRET=...`，不要提交到仓库。
4. 安装用户服务：`mkdir -p ~/.config/systemd/user && cp systemd/mtrtool.service ~/.config/systemd/user/mtrtool.service`；如使用 `feishu.env`，取消该单元中 `EnvironmentFile=%h/.config/mtrtool/feishu.env` 的注释。
5. 启动并设开机自启：`systemctl --user daemon-reload && systemctl --user enable --now mtrtool.service`。
6. 查看状态与日志：`systemctl --user status mtrtool.service`、`journalctl --user -u mtrtool.service -f`。

## 路线图

- **v0.1**：架构文档 + 仓库骨架（Makefile、配置示例、systemd 单元、README、LICENSE、CLI/i18n/配置解析/Braille 画布/环形缓冲与单元测试）。
- **v0.2（当前）**：全部采集器 + `metrics` 环形缓冲接入 + TUI 三页折线图 + 中英实时切换 + 扩充 fixture/单元测试与 PTY 集成验证。
- **v0.3**：告警状态机 + 飞书发送/签名 + `watch` + `test-feishu` + systemd 用户服务实测。
- **后续**：事件日志持久化、Docker 容器名映射、nftables/云监控带宽口径、多机支持、Web UI（另行设计）。

## 许可证

MIT License，见 [`LICENSE`](LICENSE)（`Copyright (c) 2026 ottolsq`）。
