# HBF EventLab 统计事件流

`StatisticsEventStream`是`IStatisticsSink`的一种实现，逐条观察现有Host/Device事件，按序列化字节阈值写出JSON Lines。它不重复维护组装逻辑、不新增模拟事件，也不把flush当作请求完成。完整快照分析仍可使用`StatisticsCollector`和`--stats-json`；两者格式不同。

## 使用与生命周期

```powershell
./build/Debug/hbf_eventlab_cli.exe examples/workloads/normal.txt --stats-events events.jsonl --set output.statistics_buffer_bytes=65536
```

CLI正常取得运行报告后写入`StreamEnd`并flush，包括运行限额或逻辑失败；检查进程退出码和最后一条记录，不能把存在输出文件当作成功。路径不能覆盖输入、有效配置或完整统计JSON文件。输出文件按新运行创建，不支持重启进程后续写同一会话。

C++在线使用示例：

```cpp
std::ofstream output("events.jsonl", std::ios::binary);
StatisticsEventStream statistics(output, 65536);
SimulationSession session(resolve_configuration(config), &statistics);
// 登记输入并推进；暂停后可执行 statistics.flush()。
// 需要继续同一会话时只flush，不调用finish。
session.close_input();
auto report = session.run_to_completion();
statistics.finish(session.now(), to_string(report.run.status));
```

头文件为[statistics/event_stream.hpp](../include/hbf_eventlab/statistics/event_stream.hpp)。ostream及sink必须比生产者存活更久。API不自动解释output配置中的文件路径，由调用方创建输出。最后不足阈值的内容须显式`flush()`或`finish()`；析构不隐式吞掉写出错误。`finish()`在成功后幂等，并禁止继续观察；若计划从LimitReached继续，只flush，等最终停止再finish。

写入或flush失败立即抛异常并将sink标记为失败，保留未确认写出的缓冲供诊断；不能继续重试写入而声称文件无重复，因为底层输出可能已写出部分字节。当前没有落盘fsync、崩溃恢复、压缩、文件轮转或后台I/O线程。文件I/O消耗程序墙钟时间，不增加模拟Tick。

## 格式与关联

每行是完整JSON对象，含`schema_version:1`、从1递增的`sequence`和`type`。sequence是观察次序，不是额外事件、模拟Tick或跨运行ID；同Tick严格保序。定义类记录可包含未来的`release`，不能把所有时间字段直接排序后替代观察顺序。没有发生的里程碑不会被补造；可选字段为null。

| 记录类型 | 关键内容与用途 |
|---|---|
| `GlobalDefined / GlobalReleased / GlobalFinished` | Global id、op、bytes、预定release、实际释放/结果时刻；success和reason是逻辑工作结果。 |
| `InputRegistered` | 仅显式提供offered_at时输出；含id、offered、registered。计算外部输入等待，不改变原有延迟口径。 |
| `WorkDefined / WorkFinished` | 稳定Work id、parent Global、channel/local_byte/content和最终结果；每个Work代表64B原始逻辑工作。 |
| `AttemptStarted / AttemptLinked` | 尝试id、command、地址、大小、op、读提示/组、unit、入队时刻、unit_attempt、replay_pass和原Work关联。 |
| `AttemptAdvanced / AttemptDelivered / AttemptAssessed` | RX/正式接受、响应交付、Host核验；保留op与status，读写相同数值状态不等价。 |
| `PendingInitialized` | channel的Pending上限和观察起点；纯读运行也有零占用基线。 |
| `DluObserved` | 真实Assembly change、channel/dlu/generation、phase、received_fragments、first_arrival、deadline，以及可选command/status和additional_info。 |
| `TSVGrant` | grouped 下的[物理授权](#tsv-授权)。 |
| `CoreLinkGrant` | 仅共线模式下的非零占线授权，详见[共享线路授权](#共享线路授权)。 |
| `ProgramData` | [写数据传输与读写干扰](#program-数据事件)。 |
| `CoreCommand` | 非理想模式下的内部命令阶段，详见[内部命令事件](#内部命令事件)。 |
| `BankOperationStarted / BankOperationFinished` | 稳定ticket、物理channel/die/bank/block/page/byte_offset、kind和实际起止时间。 |
| `ReadWindowEntered / Removed / Released` | 尝试身份、成员、channel、释放原因、窗口first_arrival/deadline和实际释放时刻。 |
| `ReadServed` | Cache或sense的实际服务时刻，sense可关联bank_ticket。 |
| `StreamEnd` | 导出结束时刻at和stop_reason；结束文件不等于所有请求成功或所有活动排空。 |

数值枚举属于schema 1：op为Read=0、Write=1；AttemptAdvanced.stage为RxArrival=0、Accepted=1；read_hint为Regular=0、Batch=1；WritePhase为Collecting=0、Ready=1、ProgramQueued=2、Programming=3；AssemblyChange为Opened=0、Progress=1、PhaseChanged=2、Retired=3；Bank kind为Read/sense=0、Program=1、Erase=2；ReadServiceKind为Cache=0、Sense=1；窗口reason为Batch=0、Timer=1、Threshold=2、Immediate=3、Policy=4。更改这些语义必须调整schema或保持明确兼容关系。

普通AttemptLinked直接给出原Work IDs；replay的work可为空，消费者按AttemptStarted的channel/local range和AttemptLinked的content查回原写Work。replay不创造新的逻辑统计分母。DLU用`(channel,dlu,generation)`关联，Bank用ticket关联，不能因文件flush或同地址复用而重新编号。

## 离线重建与内存边界

消费者按sequence读取并跨flush保留未完成关联：

- Pending曲线从初始化零值开始，Opened加一，phase变化在分区之间转移，Retired减一；Ready和ProgramQueued均计入ready_waiting。始终满足total=collecting+ready_waiting+programming。
- 阶段时间用真实Opened/Ready/Programming/Retired事件计算；收到StreamEnd时仍活跃的上下文只积分到观察终点，不虚构Retired。
- 请求延迟用同一Global/Work/Attempt的起止记录计算；汇总多个文件片段不能直接平均各片段的P99。
- Bank占用从每个ticket的起止事件重建；中断时仍在途的操作保留开放尾段。

[CLI验证](../tests/check_event_stream.py)把97字节与65536字节阈值的输出逐字节比较，并与完整Collector快照对照：普通运行、replay及运行限额场景的尝试关联、Global结果、Pending积分和Bank区间一致。它是验证消费者，不是通用JSONL到完整统计报告转换器；现有实验脚本仍读取schema 2完整JSON。

默认阈值65536字节是工程选择，与硬件缓冲无关。阈值限制的是待输出的序列化缓冲；单条超过阈值的记录完整直写，临时内存至少需要容纳这一条记录，底层ostream也可有自己的缓冲。`buffered_bytes()`、`peak_buffered_bytes()`和`records()`用于诊断该sink，不代表进程总内存。文件总大小随记录数增长。

长期运行可只启用事件流。`StatisticsFanout`允许同时连接事件流和Collector，适合交叉验证；它不拥有子sink，同时启用Collector仍会保存完整历史。Host的Global结果、内容覆盖/身份和恢复记账也是独立的正确性状态，不随统计flush清空。

## Core Die Channel 读通路

启用分阶段读模型后，JSONL 增加 `ReadStage`，完整统计 JSON 增加可选数组 `read_stages`。按 `ticket` 连接 Bank 操作的物理地址，按 `(channel, core_channel)` 区分通路。时间戳 `at` 单位为 ps。默认理想解码、理想立即驱逐且无 Raw 和额外填充时间时保留原事件序列。

- `sense-finish`、`transfer-ready`、`transfer-start`、`transfer-finish`、`data-ready`、可选 `fill-wait`、`fill-start`、`cache-fill` 分别记录 Sense 完成、传输排队、授权、发送结束、到达、等槽、实际写入开始和新页完成。零延迟时可同 Tick。固定延迟模式用 start 到 finish 表示独立传输时延。
- 共享模式在 transfer-start 的 `candidates` 给出含胜者的待传输页操作数，同 Bank 可有多个条目。解码授权另见下文。总等待为 transfer-start 减 transfer-ready，扣除下述 buffer_wait_ps 后为线路等待，占用为 transfer-finish 减 transfer-start。流水尾延迟为 ecc-ready 减 transfer-finish，理想解码时以 data-ready 代替 ecc-ready。BankOperationFinished 始终表示 Bank 释放，可早于传输。
- `DeviceStatistics::core_links` 为每条使用过的共享通路累计读序列化完成页数、有效字节和占用 ps，授权时累计等待 ps、最大等待和多条目授权次数，入队时更新峰值。暂停时在途序列化尚未计入完整服务总量。统计区间利用率可按传输区间与观察窗口的交集求和再除以窗口长度。全局 `fill_service_ps` 按完成页累计，不含等槽。活动快照另列 queued_transfers、serializing、propagating、active_fills。

## 读 ECC 解码

非 ideal 模式增加三个按 ticket 关联的 ReadStage，完整 JSON 与 JSONL 使用相同字段。

- `ecc-ready` 在传输流水尾结束时产生。`ecc-start` 减 `ecc-ready` 是排队时间。
- `ecc-start` 在共享模式下带有 Host Channel 内的 `ecc_pool`、池内 `engine`、含胜者的 `candidates`、`wait_ps`、`latency_ps`、`initiation_interval_ps`。fixed_delay 的 candidates 为 0，无池字段。
- `ecc-finish` 与 `data-ready` 同拍，后者仍可能等槽。ideal 不插入事件。

DeviceActivity 的 ecc_waiting、ecc_decoding 分别表示待授权和解码中页数。DeviceStatistics 的 ecc_decodes、ecc_service_ps 在解码完成时累计。ecc_pools 按 (Host Channel, 池号) 记录 starts、completed、wait_ps、max_wait_ps、peak_pending、contested（授权时存在多个候选）、peak_inflight、service_ps 与 issue_busy_ps。service_ps 为完成页延迟之和，流水重叠时可能大于经过时间。issue_busy_ps 在启动时累计完整 II。跨观察边界计算启动资源利用率时，将每次启动后的 II 区间裁剪到观测窗口，求和后除以引擎数及窗口时长。

## ECC 独立缓冲

仅独立模式增加下列 ReadStage，按物理读 ticket 关联。JSON 和 JSONL 都携带 Host Channel 内的 `buffer_pool`、`buffer_capacity`（0 表示不限）、事件后的 `buffer_reserved`（含已到达）、`buffer_occupied` 和 `buffer_wait_ps`。

- `ecc-buffer-blocked` 表示一段满池等待开始。一页可遇到多段，允许同拍解除。仅 `ecc-buffer-reserved` 在传输授权时报告本页累计 buffer_wait_ps。若满池与忙线重叠，重叠时间归满池，core_links.wait_ps 只计有缓冲资格时的线路等待。
- `ecc-buffer-arrived` 表示完整页经过流水尾，随后有 Raw 条目时记录 `raw-buffer-released`。解码完成后仍可能等槽。`ecc-buffer-released` 在配置指定的实际填充边界记录。
- DeviceActivity 给出 raw_reserved、raw_occupied、ecc_reserved、ecc_occupied。DeviceStatistics.downstream_hold_ps 累计各次实际 Sense 完成至 Bank 释放的时间，多个 Bank 可重叠。
- DeviceStatistics.ecc_buffers 以 (Host Channel, 缓冲池号) 索引。reserved、occupied 及各自 peak 反映容量压力。reserved_page_ps、occupied_page_ps 为页数积分，full_time_ps 为池满时长。暂停时用 snapshot(now) 补齐当前区间，mean_reserved(now)、mean_occupied(now) 从 Tick 0 起算。分段统计需对两端积分作差。
- buffer_wait_pages 只在授权时计一次有正等待的页操作。buffer_wait_ps 和 max_wait_ps 统计累计及最大单页等待。released 计归还，holding_time_ps 累计已归还票据的预订至归还时间，排空时等于 reserved_page_ps。以上聚合量由 C++ 接口提供，事件流可按 ticket 重建。

## 读 ECC 结果与重试

- 物理尝试按 `read_stages` 的 `ecc-finish` 计。开启故障输入后，`StatReadStage::decode` 导出 `attempt`、`internal_retries`、`retry_stage`、`decode_status`、`additional_info`。用 ticket 区分各次物理服务，`read_paths.bank_ticket` 仍指向首笔。内部 6 表示本轮需要重试，只有 Host 管理模式才会交付 0x6。既有未写页错误另计。
- 命令按 `attempts` 计。命令阶段 `retry_stage` 和读响应 `additional_info` 在非零时写入 JSON 和事件流。设备内重试可由一个 attempt 对应多个 ticket，Host 重发由多个 attempt 关联同一逻辑工作。0x5 仍需核验内容，0x6 计入失败尝试但允许逻辑读最终成功。
- `DeviceStatistics` 的 `ecc_clean`、`ecc_corrected_warnings`、`ecc_retry_required`、`ecc_refresh_required` 按解码结果计，预算耗尽另计 `device_retry_exhausted`。`retry_senses`、`retry_transfer_bytes`、`retry_ecc_service_ps` 反映额外介质工作。`failed_fill_cancellations` 计实际撤销的槽位，`preserved_victims` 计幸存旧页。
- `HostStatistics` 的 `read_retry_responses`、`read_retry_commands`、`read_retry_exhausted` 分别计 0x6、实际重发和 Host 预算耗尽。`corrected_warnings` 计 0x5，`refresh_notices` 计每条 0x4/0x5，即使没有注册回调也累计。通知数不代表已刷新块数。

## 同页等待保护

启用时，`StatReadStage::protection` 复用原失败物理读取的 ticket。JSON 和 JSONL 增加 `expected_stage`、`elapsed_ps`（从本轮建立起算）及 `attempt`。开始、超时、Credit 退出和失效记录原命令，等待记录被暂停的命令，交接或旁路记录获得授权的命令。`candidates` 在这些记录中表示本轮累计不同等待命令数。

- `protection-open` 和 `protection-wait` 分别对应 `DeviceStatistics::protection_opens` 和 `protection_waiters`。每轮内按命令去重，同一命令跨轮可多计。
- 每次建立最终对应一次 `protection-handoff`、`protection-timeout`、`protection-credit`、`protection-bypass` 或 `protection-invalidate`。对应计数为 `protection_handoffs`、`protection_timeouts`、`protection_credit_exits`、`protection_bypasses` 和 `protection_invalidations`。Credit 按解除的页记录计数。
- `protection_duration_ps` 为已关闭记录的持续时间总和，多个页可重叠，不含交接后填充服务。`protection_group_skips` 仅计因有序组跳过建表的故障。CLI 启用时打印 `PROTECTION` 行。

## TSV 授权

JSONL 的 `TSVGrant` 对应完整 JSON 的 `tsv_grants` 与 `StatisticsCollector::tsv_grants()`。仅 grouped 下产生。data_only 记录读页及启用共享传输的写页，command_and_data 还记录有正占用的命令。每条物理授权含 at、ticket、channel、core_channel、tsv_group、selected_class、shared、scheduler、eligible_channels、wire_ps。shared 指类别是否共线，scheduler 是来源策略，eligible_channels 是获选类别中可选来源数。按 (ticket, selected_class) 关联同一笔逻辑授权。与 CoreLinkGrant、CoreCommand、ReadStage 的占线时间不可重复相加。

own_command_ps、own_data_ps、other_command_ps、other_data_ps 按占线类别和是否来自同一 Core Die Channel 拆分连续就绪到授权的等待。四者之和为本次排队时间，按命令、数据两种获选类别汇总即八种等待。已失去资格的候选段不计入获选等待。占线区间为 [at, at + wire_ps)，暂停快照的利用率需截断到当前时间。

`DeviceStatistics::tsv_groups` 以 (Host Channel, TSV Group) 为键，command 和 data 各自提供 grants、busy_ps（已完成占线）、contested（同类多来源授权）、peak_channels、max_consecutive（同一来源连续赢得该类的最大次数）、max_wait_ps 及四类等待总和。data_bytes 按来源累计授权页字节。separate 应分别计两条线路的利用率，shared 才可相加。grouped 下 CoreLinkGrant 的候选数和类别历史反映整个物理组，core_channel 指实际赢家。

## 共享线路授权

JSONL 的 `CoreLinkGrant` 对应完整 JSON 的可选 `core_link_grants`。每条记录包含授权时间 at、channel、core_channel、ticket、selected_class、previous_class（首次为 none）、arbitration_policy、command_candidates、data_candidates、wire_ps、wait_command_ps 和 wait_data_ps。命令候选数只计当前合法、需要占线的命令，数据候选数按页计，均包含赢家。用 ticket 和类别区分同一次读的两个授权。

- 两个候选数均非零时才算跨类竞争。占线区间为 [at, at + wire_ps)，计算限时快照时应截到观察时刻。
- 两个 wait 字段分别统计本次连续就绪期间与命令、数据占线区间的交集，单位 ps。按获选类别分组即得到四种等待。合计为授权时刻减去命令 eligible 或读页 transfer-ready，读页另扣 buffer_wait_ps。多个请求可以同时等待，不可直接将其相加作为运行时间。
- `DeviceStatistics::shared_wires` 按 (channel, core_channel) 汇总。command、data 分别提供 grants、busy_ps（已结束占线）、mixed_wins、max_consecutive（含单边授权）、wait_command_ps、wait_data_ps、max_wait_ps。失去资格的命令等待段另计 interrupted、interrupted_command_ps、interrupted_data_ps，不计入获选等待。中断计数包括零时长段。

## 内部命令事件

非理想命令通路按 ticket 记录 `command-grant`、`command-serialized` 和 `command-arrived`。JSONL 类型为 `CoreCommand`，完整 JSON 可选数组为 `core_commands`。每条包含 stage、at、eligible、ticket、kind、channel、core_channel、die、bank、block、page。kind 在流中沿用 Bank 数值枚举，完整 JSON 使用 sense/program/erase。时间单位为 ps。默认 ideal 不添加记录，限额中止只记录实际经过的阶段。

- eligible 为最后一段连续满足其他资格条件的首次观察时间。grant 减 eligible 统计获选命令的等待，资格丢失后重新计时。未发射的候选不计入。
- serialized 减 grant 为线路占用。fixed_delay 下两者同刻，arrived 减 serialized 为固定延迟；shared_link 下后者为流水延迟。
- Bank 从 grant 预留，实际介质服务从同 ticket 的 BankOperationStarted 开始。若到达时所有可选槽位都受保护，差值是等槽时间。Program 在途期间计入 Pending 的 ready_waiting。
- `DeviceStatistics::command_links` 按 (channel, core_channel) 和操作类型提供 grants、arrivals、busy_ps（已结束序列化）、wait_ps 与 max_wait_ps。`DeviceActivity` 的 command_serializing、command_propagating、command_slot_waiters 参与排空检查。

## Host 刷新事件与维护成本

发生维护事件时，统计 JSON 的 `refresh_events` 与 JSONL 的 `type=Refresh` 按任务 `task` 关联。`summary.refresh` 汇总动作数及 `write_bytes`。无事件时省略新增区段。

- `queued` 为新任务，`merge` 为重复通知，`upgrade` 为严重度升级，同一通知可同时产生后两者。按 `channel/die/bank/block/content` 确认目标版本。
- `backup_ready`、`drain`、`start` 依次表示副本就绪、开始阻止新读并排空、启动整块重写。`write` 的 `attempt` 与命令记录关联。刷新写已计入 replay 流量，`page_complete` 为页完成，`restart` 记录写失败后重启，统计字节包含重发。
- `completed`、`failed`、`unavailable`、`stale` 分别为成功、执行失败、无可用副本或身份、过期取消。未通过身份检查可能直接结束。刷新不重复完成原始 Global。
- `HostStatistics.refresh_wait_ps` 累加排队至启动的时长，`refresh_exclusive_ps` 累加栅栏持有时间，多个 Die 可重叠。`refresh_read_overlaps` 及 `refresh_read_overlap_ps` 在解锁时统计仍排队的同 Die 读与栅栏的重叠次数及总时长，其他依赖也可能同时阻塞这些读。比较前台和维护开销时分别取最后一次 `GlobalFinished`、维护终态及最终排空时间。

## Bank Cache SRAM 授权

有限模式每次真实占用端口产生一条 `SramGrant`。JSON `sram_grants`、JSONL 和 `StatisticsCollector::sram_grants()` 提供同一授权序列。无授权时 JSON 省略该数组和 `summary.sram`。默认 ideal 不产生新事件。

- 用 `attempt` 关联读尝试，用 `ticket` 关联 Sense，普通命中为 0。`write` 表示 Cache Fill 段，`readback` 表示触发读的额外读回。`offset` 为页内字节偏移，完整页的写段偏移从 0 递增。
- `channel` 与 `pool` 唯一确定资源池。bank 池编号为 die × banks_per_die + bank，die 和 core_channel 使用各自编号，host_channel 为 0。`port` 从 0 编号，separate 的两方向分别编号。`[at, at + busy_ps)` 是独占区间。`at - ready` 为本次排队，`depth` 是该方向出队前队长。`contested` 为共享端口双向竞争；`forced` 为连续授权限制触发的让行。
- `StatisticsSummary::sram` 和 `summary.sram` 汇总真实授权次数、读写字节、读回次数、等待 ps、观测窗口内的端口占用 ps、双向争用和强制让行。字节按授权计，忙碌时间截断至快照。并行端口时间可以重叠。利用率须除以观测时长和相应端口数量。读尾延迟不占端口，Cache Hit 的服务分类仍取命中时刻。
- `DeviceStatistics::sram_pools` 分池记录两方向的累计值、最大等待和队长峰值。`delayed_segments` 计首段以后重新排队且发生等待的段。首次获选却因槽位或旧引用不可写的次数及此前排队时间单列为 `blocked_selections`、`blocked_selection_wait_ps`，不计入有效授权。随后等待 CacheSpace 计入 `fill_wait_ps`。`fill_service_ps` 从首段实际写入到整页可见，包含段间等待和尾延迟。
- `DeviceActivity` 中的 `sram_pending`、`sram_busy`、`sram_tail` 分别为排队段及读、占用端口、等待额外访问延迟的读。写尾阶段仍计入 active_fills。Device trace 提供 sram-read-ready、sram-write-ready、sram-fill-grant、sram-read-grant、sram-write-grant、sram-segment-complete、sram-read-complete，标识为 attempt。sram-fill-grant 是首次段的候选授权，须结合 fill-start 判断是否真正取得可写槽。

## Program 数据事件

JSONL 类型 `ProgramData`，完整 JSON 的 `program_data_events`，C++ 的 `program_data_events()`。默认 ideal 无额外记录。按 ticket 关联命令及 Bank 事件。每条包括 at、ticket、channel、core_channel、die、bank、block、page、stage 和下列以 ps 计的时间。

| stage | 含义 |
|---|---|
| program-data-ready | 命令到达后载荷就绪。 |
| program-data-grant | 仅共享模式。wait_ps 是写排队，busy_ps 是计划占线，opposite_ps 是其中受读传输阻塞的时间。 |
| program-data-serialized | 仅共享模式。释放物理线路。 |
| program-data-arrived | 整页交付，随即启动 Program。固定模式仅产生 ready 和 arrived。 |
| read-wait-program-data | 仅当读授权前存在写占线干扰才发出。ticket 属于读，wait_ps 为排除 ECC 满池后的等线时长，opposite_ps 为其中写占线部分。 |

`summary.program_data` 按实际事件累计 ready、grants、pages（已到达）、bytes、wait_ps、observed_busy_ps（授权区间裁剪到观察时刻）、read_wait_write_ps 和 write_wait_read_ps。反方向干扰是排队时间的子集，多个请求可同时等待。program_queued_ps 从 ProgramQueued 到实际启动，含命令和载荷阶段，只汇总已开始的 DLU。上下文同时给出 program_queued_at 和 program_queued_ps，未完成区间为 null。后两项需要 Pending 观测。

`DeviceStatistics::program_links` 按通路统计写入，busy_ps 在序列化结束累计，pages、bytes 在到达时累计。core_links 保留读口径，peak_pending 为该类入队时共用队列深度，contested_grants 按有资格的读写总数判断。TSVGrant、CoreLinkGrant 的 data 类已含共享写页，不能再与 ProgramData 重复累加。活动快照 pending_program_data 统计就绪到到达的在途写，和既有排队、占线及流水尾可能重叠。

## Base Die clock observations

With clocking enabled, `ClockBoundary` records channel, phase_ps, stage, ready, edge, wait_ps and count. For acceptance and nand, at=ready identifies the first off-edge observation per channel, stage and target edge. Count is the queue or candidate snapshot. For timer, at=edge records a realized timer release, ready is nominal expiry and count is batch size. The JSON summary.clock reports edge counts and wait sums. Coalesced reservations can overlap resource waits or lose eligibility. Do not sum them as request latency or link busy time.

ReadWindowEntered optionally includes nominal_due, sample_edge and previous_timer. Samples cover members joining an open positive timer and the first member after a timer release. The latter references the previous expiry. The summary reports margin_samples, same_edge_arrivals (exact tick match, independent of causal round), and cumulative absolute nominal margins within 100 ps, 500 ps, 1 ns, 5 ns and 10 ns. A zero-sample summary may be absent. ReadWindowReleased.deadline includes duration quantization, while at records the actual release.

## Sense variation

`DeviceStatistics` 中 `senses` 为启动次数，`sense_service_ps` 为已启动 Sense 的计划服务时长之和，`sense_min_ps` 和 `sense_max_ps` 为极值。没有 Sense 时三者为零。并行 Bank 的时长分别累计。

仅在 uniform 半宽非零时，JSONL `BankOperationStarted` 和 JSON `bank_operations` 中的 Sense 增加 `sense_service_ps`、`sense_ordinal`。后者在 per_page 为 0，在 per_operation 为该物理页从 1 起的实际 Sense 序号。按 ticket 关联完成记录。汇总延迟键 `read.sense.service` 统计已启动样本，包括尚未完成的计划时长。中途截断时查阅 `observed_busy_ticks` 获取已观察的 Bank 占用，该值也可能包含下游等待。固定和零半宽沿用旧输出格式。
