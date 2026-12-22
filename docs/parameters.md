# HBF EventLab 参数

统一入口采用单个 INI 配置文件。参数按 device、address、host、execution、faults、run、output 分组；配置在创建运行组件前解析、校验并冻结。无 INI 的 CLI 与模拟 GPU 桥接均采用 [R2](../configs/R2.ini)。这些参数属于研究模型设定，尚未经过硬件校准。

## 使用与覆盖顺序

使用 `--list-config [--kind policy]` 查看分类，`--bandwidth` 查看每通道与设备总预算。详见[带宽与测量口径](bandwidth.md)。

从仓库根目录运行，例如：

```powershell
.\build\Release\hbf_eventlab_cli.exe examples\workloads\normal.txt --config configs\functional.ini --dump-config effective.ini --stats-json statistics.json
.\build\Release\hbf_eventlab_cli.exe examples\workloads\normal.txt --config configs\functional.ini --mocs-supported 1024 --mocs 512 --set host.max_open_dlus_per_channel=4
```

Linux 使用相应构建目录中的 `hbf_eventlab_cli`；配置格式相同。

**无 INI 时使用 R2，有 INI 时使用该文件，最后应用 CLI 覆盖**。下表默认值指显式 INI 中省略字段时使用的 C++ 初值，保留旧配置的含义。R2 的各字段可用 `--list-config` 查看。R2 对完整页使用 burst4096，分片写或页内交织实验需同时设置 host.write_mode=fragment64。需要旧的紧凑模型时请传入 configs/functional.ini。`--config` 在命令行中的位置不影响此顺序；多个 `--set` 或简写选项修改同一字段时，按命令行从左到右，最后一次生效。未提供的 CLI 选项不会覆盖文件值。一个文件内重复指定同一完整键会报错。

`--set section.key=value` 可以覆盖本文列出的全部输入字段。既有 `--channels`、`--mocs`、`--open` 等是同一字段的简写，见 [CLI 用法](usage.md#cli参数)。`--help` 打印用法。

```ini
[device.capabilities]
mocs_supported = 1024

[device.selected]
mocs_selected = 512

[execution.read_dispatch]
policy = window
wait_ps = 20000
threshold = 16
```

INI 支持空行、以 `#` 或 `;` 开头的整行注释、`[section]` 和 `key=value`。也可以不写小节，直接写完整的点分键。数值支持无符号十进制和 `0x` 十六进制；不支持负数、浮点数或隐含单位后缀。布尔值必须为 `true` / `false`；列表使用 `[0, 1]`。字符串可不加引号，也可使用双引号；引号内的双引号和反斜杠需用反斜杠转义。Windows 路径推荐用 `/`，或使用不带引号的原始路径值。仅支持单行值，不支持行尾注释、文件包含、环境变量展开或表达式求值。这是项目定义的 INI 子集，不是 TOML。

路径相对于**运行进程工作目录**解释，不相对于配置文件。输出目录须已经存在；统计与有效配置输出不得覆盖输入 workload、输入配置或彼此。未知字段、小节、策略，以及只读派生量被当作输入设置时，均明确报错。

## device：结构、能力与设备选定参数

### 档位与几何

| 完整配置键 | 默认值 | 含义、来源与约束 |
|---|---|---|
| `device.spec_profile` | `ocp_hbf_v0.7.0` | 当前只接受这一规范参考版本；仍仅实现规范的选定子集，不代表一致性认证。 |
| `device.ucie_speed_grade` | `1` | 选择 1/2/3，按下表派生每模块、每方向的有效带宽和结构上限。 |
| `device.geometry.host_channels` | `2` | 实际 UCIe channel／模块数，正数且不超过档位上限。 |
| `device.geometry.dies_per_channel` | `1` | 每 channel 可寻址的 Core Die 层数；当前布局接受 1/2/4/8/16，且不超过档位堆叠上限。不是 channel 数与 die 数的乘积。 |
| `device.geometry.banks_per_die` | `1` | 每 die 的 Bank 数，正数；允许小型功能几何，不表示任意数值均为产品配置。 |
| `device.geometry.pages_per_block` | `8` | 每 block 的 page 数，正数；当前功能布局的维度。 |
| `device.geometry.blocks_per_bank` | `4` | 每 bank 的可见逻辑 block 数，正数。 |
| `device.geometry.spare_blocks_per_bank` | `1` | 每 bank 额外物理备用块，0 表示没有备用块；不增加 Host 可见容量。 |

OCP HBF v0.7.0 §5.1.2.1—§5.1.2.3 给出以下档位。采用该节明确给出的有效值，不用 raw bandwidth 重新推算：

| Grade | UCIe GT/s | 有效 GB/s／模块／方向 | 最大模块数 | 最大堆叠层数 |
|---|---:|---:|---:|---:|
| 1 | 8 | 48 | 8 | 8 |
| 2 | 16 | 94 | 16 | 16 |
| 3 | 32 | 188 | 16 | 16 |

上限不强迫实际数量取最大值。选择 Grade 2、实际使用 2 个 channel 和 1 层是可接受的功能配置；Grade 1 配置 16 个 channel 会被拒绝。带宽和档位上限没有独立写入入口，避免相互矛盾的配置。各 channel 的带宽不因其他 channel 存在而被平均分摊；内部读带宽由 execution.core_data_link 单独设置。

每 channel 可见容量由 `dies × banks × blocks × pages × 4096B` 派生，总容量再乘 channel 数。算术溢出会报错。调整 Bank 数可能同时改变总容量，实验中应另行控制资源预算和 workload 覆盖公平性。

### 能力与选定值

| 完整配置键 | 默认值 | 含义、来源与约束 |
|---|---|---|
| `device.capabilities.mocs_supported` | `256` | 每 channel 支持的 command 上限；接受 1 或 256—16384 范围内的 2 的幂。 |
| `device.selected.mocs_selected` | `256` | 每 channel 本次选定上限；同上取值范围，且不超过 Supported。 |
| `device.capabilities.max_pending_write_dlus` | `8` | 每 channel Pending 写上下文上限，必须为正；默认值为模型选择。 |
| `device.capabilities.read_burst` | `false` | 当前自动 Device 路径只支持 64B 读，设为 true 会在装配前报错。 |
| `device.capabilities.write_burst` | `true` | 是否允许一条 4KiB 写事务。能力启用不表示 Host 自动使用 burst。 |
| `device.selected.assembly_timeout_ps` | `10000000` | 组装期限，单位 ps，必须为正；默认时长为功能模型假定。 |
| `device.selected.zone_size_dlus` | `auto` | 输入 auto 时取一个 block group；显式值必须为正、为 block group 的整数倍且整除 channel DLU 数。这是当前布局约束。 |

Pending 上限与组装存储仍耦合：每 channel 配置 `Pending × 4096B` 的逻辑 payload 预算，保留至上下文终结。这不是 C++ 容器实际内存占用。

**合法性不等于前进性。** MOCS=1、关闭 write burst 仍可构造设备并执行纯读。实际 workload 含 64B 写且 Selected 小于 64 时，CLI 输出 `WRITE_CREDIT_INSUFFICIENT` 警告并继续运行；超时、重试和逻辑失败由真实执行路径产生。即使 MOCS≥64，也可能因为 credit 分散到多个未收齐 DLU 而超时，诊断不保证前进。

### 拓扑与退役预算

| 完整配置键 | 默认值 | 含义、来源与约束 |
|---|---|---|
| `device.topology.core_channels_per_ucie` | `1` | 每 UCIe channel 的 Core Channel 数，1 至 dies_per_channel。shared_link 下同组 Die 的读数据共享带宽。 |
| `device.topology.tsv_groups_per_ucie` | `0` | 0 自动取 Core Die Channel 数。显式组数为 1 到该通道数。 |
| `device.topology.core_channel_to_tsv_group` | `[]` | 空列表按 Core Die Channel 编号对组数取模。显式映射每通道一项，组号从 0 开始且覆盖每组。 |
| `device.topology.die_to_core_channel` | `[]` | 每个 die 对应的 Core Channel 索引；空列表按 die%Core 数派生。显式列表长度必须等于 die 数，索引不得越界；不要求每条 Core Channel 均被使用。 |
| `device.capacity_policy.max_hole_permille` | `50` | 每 channel 补偿条目预算比例，0—1000‰。50 表示 5%；以 nominal blocks 为分母向下取整，不隐式保证至少一项。无规范数值依据；已传入运行中的协调器。 |

## address：Host Global 地址

| 完整配置键 | 默认值 | 含义与约束 |
|---|---|---|
| `address.global_base` | `0` | Global 字节地址起点，64B 对齐；映射时只减去一次。 |
| `address.interleave_bytes` | `64` | channel 交织条带字节数；当前 interleaver 要求正数、64B 整数倍且整除每 channel 容量。 |

输入 range 必须落在由 base 和派生总容量确定的区间，局部地址为 channel Flash 区域内的零起点字节偏移。配置校验也检查 base+总容量溢出。

## host：发送、重试与保留

| 完整配置键 | 默认值 | 含义、范围与零值语义 |
|---|---|---|
| `host.send_policy` | `fcfs` | `fcfs`：每 channel 当前合法候选中先入队者优先，受阻者可被越过；`fill_open`：补齐已打开 DLU 优先，其次 replay，再按入队顺序。`same_read_page` 用于读次序实验，优先发送与该 channel 最近一次成功移交的读处于同一逻辑 DLU 的合法读，其余按入队序。 |
| `host.write_mode` | `fragment64` | `fragment64` 或 `burst4096`；后者要求设备支持 write burst，且输入能覆盖完整 local DLU。不自动改变组包。 |
| `host.read_hint_mode` | `tail_batch` | `tail_batch` 或 `all_regular`；前者在每 Global、每 channel 的最后一条读使用 Batch。 |
| `host.max_open_dlus_per_channel` | `2` | 正数。Host 活跃写 DLU 数：从首条命令 Taken 到该 DLU 已移交命令全部收到响应；不是 Device Pending 数。 |
| `host.retained_fragments` | `65536` | Host 恢复保留区额度，单位为代表 64B 内容的符号片段；0 禁用。默认相当于 4MiB 逻辑内容，不等于程序实际内存。 |
| `host.max_logical_fragments` | `1048576` | 原始逻辑片段累计输入保护上限；0关闭。整个Host生命周期累计，已完成输入也计入；超限为输入契约错误。不是当前驻留量或Device MOCS。 |
| `host.max_resident_fragments` | `0` | 当前驻留逻辑片段上限；0关闭。按64B Work计费，显式4KiB burst也计64份，重试不重复计费；增量模式安全回收后归还。严格实际占用，不为未来补片预留。 |
| `host.recovery.max_replay_passes` | `3` | 每恢复任务最多 replay 遍数，初始普通写不计；0 禁止 replay。重复响应及合并任务不重置预算。 |
| `host.retry.max_pending_retries` | `3` | 每发送单元收到 0x4 后允许的额外尝试，初始发送不计；0 关闭。 |
| `host.retry.max_timeout_retries` | `3` | 同内容／页／pass 的额外整页组装轮数，初始组装不计；0 关闭。 |
| `host.retry.pending_delay_ps` | `1000000` | 0x4 后兜底等待间隔；启用 Pending 重试时必须为正，相关完成反馈可提前唤醒。 |

这些 Host 默认策略与预算是项目选择，不是 OCP 指定的 Host 算法。重试次数的三种计数单位不能互换。

`fcfs` 的“先来”由本次入队序号确定，稳定的 `SendUnitId` 只标识发送单元。普通请求按 `at` 释放时间、输入行及行内片段次序登记；显式 4KiB burst 等所有贡献片段释放后，按最后一个贡献片段的位置入队。依赖或资源等待、`NotTaken` 背压均保留原序号；错误尝试终结且满足现有重试门控后，重发单元重新排到队尾。新建 replay 单元同样取得新序号。规则不改变原逻辑工作的释放时间和统计分母，也不添加人为 Tick。详见[Host 行为](usage.md#host-send-policy)。

## execution：执行模型与策略

### 介质与链路

所有 `_ps` 字段均为整数皮秒；**1 Tick=1ps 固定不变**。下列时延和控制服务量为未校准模型假定。

| 完整配置键 | 默认值 | 约束与含义 |
|---|---|---|
| `execution.media_timing.sense_ps` | `100000` | NAND Sense 固定时长或均匀分布中心，正整数 ps。 |
| `execution.media_variation.sense_model` | `fixed` | `fixed` 或 `uniform`。 |
| `execution.media_variation.sense_scope` | `per_page` | `per_page` 固定物理页样本，`per_operation` 按物理页累计实际 Sense 次序。 |
| `execution.media_variation.sense_half_range_ps` | `0` | 半宽 h。fixed 要求 0。uniform 在 [sense_ps − h, sense_ps + h] 内按整数 ps 等概率采样，含两端。下界必须大于零，上界及组合服务时长须可表示。 |
| `execution.media_variation.seed` | `0` | 无符号 64 位种子。与 ECC、时钟初相位分别配置。见 [5D](design_decisions.md#adr-loop-sense-var)。 |
| `execution.media_timing.program_ps` | `500000` | program 服务时间，正数。 |
| `execution.media_timing.erase_ps` | `1000000` | erase 服务时间，正数。 |
| `execution.media_timing.cache_access_ps` | `100` | Cache 读取服务时间，正数。 |
| `execution.ucie.accounting` | `legacy_additive` | 保留历史额外控制当量。`effective_payload` 对有数据的传输仅计载荷，两者均计无数据包的控制服务。 |
| `execution.ucie.request_control_bytes` | `16` | 请求方向控制服务字节当量，正数，不是逐拍 AXI 或真实包头尺寸。 |
| `execution.ucie.response_control_bytes` | `16` | 返回方向控制服务字节当量，正数。 |
| `execution.ucie.request_fixed_latency_ps` | `100` | 请求序列化后附加固定延迟，允许 0；不延长链路带宽占用。 |
| `execution.ucie.response_fixed_latency_ps` | `100` | 返回序列化后附加固定延迟，允许 0。 |

序列化时间为 `ceil(按 accounting 确定的服务字节 × 1000 / 档位有效GBps)` Tick；请求、返回分别占用各自方向的链路。当前采用有效带宽计费，不另建逐拍 AXI。可表示范围内仍可能发生乘法／加法溢出，最大已支持事务的计费会在配置阶段检查；运行期间的事件时间加法也有溢出保护。

### 缓冲与调度

| 完整配置键 | 默认值 | 约束与含义 |
|---|---|---|
| `execution.buffers.ingress_entries` | `16` | 每 channel RX 条目数，正数。 |
| `execution.buffers.ingress_payload_bytes` | `16384` | 每 channel RX payload 总预算；须容纳最大声明支持的写事务：write_burst=true 时至少4096B，否则至少64B。 |
| `execution.buffers.egress_entries` | `8` | 每 channel TX 条目数，正数。 |
| `execution.buffers.egress_payload_bytes` | `512` | 每 channel TX payload 总预算，至少64B。无 payload 的响应仍占一个条目。 |
| `execution.bank_cache.allocation` | `early_eviction` | 默认在 Sense 开始时选择槽并使旧页失效。`early_reservation` 只预留槽，Sense 完成时停止旧页命中，旧结果交接后才覆盖。`late_allocation` 在数据就绪时才选槽，要求 Raw Buffer 大于零。三者均优先无效槽，再按 LRU 选无引用且未预留的槽。 |
| `execution.raw_buffer.pages_per_bank` | `0` | 每个物理 Bank 的独立中间页容量，单位为 4 KiB 页。0 表示由 Bank 直接持有。正数时在 Sense 发射前预订，默认在填充完成归还，独立 ECC 缓冲模式在整页到达时归还。 |
| `execution.read_pipeline.bank_release` | `fill_complete` | 在填充完成时释放 Bank。`raw_buffer_handoff` 在 Sense 完成并移交 Raw Buffer 时释放，要求正容量。`ecc_buffer_handoff` 在整页到达独立 ECC 缓冲时释放，允许 Raw 容量为零。同 Bank 的 program/erase 仍等全部填充结束。 |
| `execution.read_pipeline.transfer_ps` | `0` | 非负。Sense 完成到读传输结束的额外固定时延（ps）。独立于命中时延和等待槽位的时间，未模拟共享链路排队。 |
| `execution.bank_cache.allocation_timing` | `preset` | 沿用 allocation 指定的时机，或覆盖为 `sense_start`、`data_ready`（后者要求正 Raw 容量）。 |
| `execution.bank_cache.victim_hit_closure` | `preset` | 沿用 allocation 的关闭边界，或覆盖为 `allocation`、`sense_complete`、`transfer_start`、`data_ready`、`fill_start`。晚选槽只允许 allocation / fill_start。 |
| `execution.tsv.mode` | `embedded` | grouped 启用物理分组，读数据必须为 shared_link。 |
| `execution.tsv.scope` | `data_only` | command_and_data 也汇聚命令，要求命令为 shared_link。 |
| `execution.tsv.scheduler` | `round_robin` | 在获选类别的来源通道间轮转，另可选 fcfs。 |
| `execution.core_link.organization` | `separate` | `shared` 让内部命令与读数据共用同一条序列化线路，要求两侧 mode 均为 shared_link。 |
| `execution.core_link.arbitration` | `round_robin` | 类间轮转，也可选 command_first 或 data_first。separate 下此项不参与调度。 |
| `execution.core_command_link.mode` | `ideal` | 还可选 `fixed_delay`、`shared_link`。 |
| `execution.core_command_link.{sense,program,erase}_latency_ps` | `0` | 三个独立固定延迟，仅 fixed_delay 可非零。 |
| `execution.core_command_link.{sense,program,erase}_occupancy_ps` | `0` | 三个序列化占用时间，仅 shared_link 可非零，至少一项为正。零占用类型绕过忙线路。 |
| `execution.core_command_link.pipeline_latency_ps` | `0` | 仅 shared_link 可非零。所有类型在序列化后增加此延迟，不占用命令线路。 |
| `execution.core_data_link.mode` | `auto` | auto 按 transfer_ps 为零/正数解析为 `ideal` / `fixed_delay`。也可显式选择二者或 `shared_link`。ideal 和 shared_link 要求 transfer_ps=0。 |
| `execution.core_data_link.bandwidth_bytes_per_second` | `0` | 每条内部读通路的有效 B/s。shared_link 必须为正，其余模式必须为零。 |
| `execution.core_data_link.pipeline_latency_ps` | `0` | 最后一个字节发出后的额外延迟，非负，仅共享模式可非零。不占用序列化资源。 |
| `execution.core_data_link.scheduler` | `fcfs` | 共享模式还可选 `round_robin`（按物理 Die、Bank 轮转）。 |
| `execution.cache_fill.latency_ps` | `0` | 整页写入后的额外尾延迟，非负，不占 SRAM 端口。ideal 下等同原填充服务时间。 |
| `execution.bank_cache.pages_per_bank` | `2` | 每个物理 Bank 的 4 KiB Cache 槽数，正整数。默认值对应 OCP HBF 双槽模型。其他值是模拟器研究扩展。通过 INI 的 `[execution.bank_cache]` 或 CLI `--set execution.bank_cache.pages_per_bank=4` 配置。 |
| `execution.read_dispatch.policy` | `window` | 当前配置入口只提供 window 策略；API 可以注入自定义实现。 |
| `execution.read_dispatch.wait_ps` | `10000` | 窗口等待时间；0 表示不等待累积。 |
| `execution.read_dispatch.threshold` | `32` | 等待 Core sense 的窗口成员数触发阈值；0 关闭数量触发，timer 和 Batch 仍可释放。 |
| `execution.nand_scheduler.sense_order` | `ready_round` | 同 Bank 的 sense 排序模型。`accepted` 依据 Base Die 正式接受序。实验值 `ready_round` 将同一释放批次中已通过读依赖检查的 miss 归为同一轮；当时受阻的读在首次通过检查的调度轮次加入。等待 Bank 或缓存填充槽时保留轮次。NAND 策略可从本 Bank 最早一轮中任选合法候选，后轮 miss 等待，独立缓存命中仍可直接服务。 |
| `execution.nand_scheduler.policy` | `fcfs` | `fcfs`：合法候选按现有序号优先；`read_priority`：合法读优先，再按序号／ID，program与erase之间仍为FCFS。非抢占，不绕过窗口／顺序／资源限制；持续读可能使写饥饿。 |
| `execution.ucie_scheduler.policy` | `fifo` | 当前配置入口只提供返回方向 FIFO 仲裁。 |

窗口阈值高于 MOCS 不会被当作非法配置：timer／Batch 仍能推进。条目预算、payload 预算和链路服务字节分别计费，不能当作同一个硬件内存数值。

参数与策略在同一小节中指定。不支持的策略或字段明确报错，不回退为默认实现。自定义 C++ 策略由调用方负责记录其类型与参数；Device 配置视图会将相应选择标为 `custom`，这不表示窗口默认数值已应用于自定义对象。有效配置导出只描述本统一入口实际装配的内建策略。

### 读通路参考配置

旧 INI 省略新增键即保留既有时序。以下是只覆盖读通路的配置片段，数值用于验证重叠，不代表实测器件。将内容写入对应节，避免重复定义键。

```ini
[execution.bank_cache]
pages_per_bank=2
allocation=late_allocation

[execution.raw_buffer]
pages_per_bank=2

[execution.read_pipeline]
bank_release=raw_buffer_handoff
transfer_ps=150000
```

可固定容量与延迟，单独把 `bank_release` 改为 `fill_complete`。若只比较旧页可见期，保留其他默认值并切换 `allocation` 为 `early_reservation`。配置、CLI 覆盖与有效配置导出使用相同键。详见[读通路](architecture.md#read-pipeline)。

### 内部命令通路

默认 separate 下，下面两个示例二选一，可与任意读数据通路组合。数值用于控制变量对照，单位为 ps。命令与数据沿用同一物理 Die 路由表，分别使用独立资源。配置文件、CLI 覆盖和有效配置导出共用同一组键。

```ini
[execution.core_command_link]
mode=shared_link
sense_occupancy_ps=16000
program_occupancy_ps=13000
erase_occupancy_ps=11000
pipeline_latency_ps=20000
```

```ini
[execution.core_command_link]
mode=fixed_delay
sense_latency_ps=36000
program_latency_ps=33000
erase_latency_ps=31000
```

第一组同一路由的连续 Sense 命令最短间隔为 16 ns，发出到达耗时 36 ns。第二组保留相同单笔延迟，独立 Bank 可同时发射。切换模式时清零不适用的参数。普通写仍由 Device 自动发起擦除。

**让命令与数据共线**。采用上面第一组命令配置，将下列设置合入对应配置段。

```ini
[execution.core_data_link]
mode=shared_link
bandwidth_bytes_per_second=8000000000
scheduler=round_robin

[execution.core_link]
organization=shared
arbitration=round_robin
```

同一路由上，4 KiB 数据连续占线 512 ns。其间到达的正占线命令须等到整页传完，即便选 command_first 也不能抢占。两类同时可用时，command_first 优先发命令，data_first 优先传数据，round_robin 优先上次授权的另一类，首轮平局选命令。单边有工作即可授权，每次实际占线均更新上次类别。core_data_link.scheduler 只决定数据类内部选哪一页。方向切换耗时为零。

### 读 ECC 解码

下面的示例在每个 Host Channel 内共享两台流水化解码器。数值仅供实验。默认省略整个段即可沿用原时序。

```ini
[execution.ecc]
mode=engine_pool
scope=host_channel
engines=2
latency_ps=80000
initiation_interval_ps=20000
scheduler=fcfs
```

| 参数 | 默认 | 含义 |
|---|---|---|
| mode | ideal | ideal 跳过解码；fixed_delay 每页独立延迟；engine_pool 计入排队及服务。 |
| latency_ps | 0 | 单页从启动到解码完成的时长 L。ideal 必须为 0，其他模式为正。 |
| scope | host_channel | 每 Host Channel 一个池；core_channel 按其内 Core Die Channel 分池；tsv_group 按其内 TSV 组分池，要求 execution.tsv.mode=grouped。 |
| engines | 1 | 每池引擎数，正整数。 |
| initiation_interval_ps | 0 | 每台引擎连续启动的最小间隔 II。engine_pool 要求 0 < II ≤ L。II=L 表示不重叠。 |
| scheduler | fcfs | 每池先到先服务，或 round_robin 按 Die/Bank 轮转。 |

后四项只在 engine_pool 下可改。示例中每台引擎每 20 ns 可接收一页，每页 80 ns 后完成。两台合计理论上限为 100 M 页/s。数据传输的流水尾延迟先于解码，若原延迟估计已包含 ECC，请拆开计费。data_ready 及对应的旧页关闭、晚选槽均在解码后。仅计整页读解码时序，详见 [R07g](design_decisions.md#adr-loop-r07g)。

### ECC 独立缓冲

省略本段保留原时序。以下示例在整页到达 Base Die 时释放 Bank，每个 Host Channel 可为四个在途或已到达的页保留空间。参数为实验输入。

```ini
[execution.core_data_link]
mode=shared_link
bandwidth_bytes_per_second=8000000000

[execution.ecc]
mode=fixed_delay
latency_ps=512000

[execution.ecc_buffer]
mode=dedicated
scope=host_channel
pages_per_pool=4
release=fill_complete

[execution.read_pipeline]
bank_release=ecc_buffer_handoff
```

| 参数 | 默认 | 含义 |
|---|---|---|
| mode | coupled | coupled 沿用 Bank 或 Raw，其他缓冲参数保持默认。dedicated 限制容量。unlimited 仅用于消除容量上限的对照。 |
| scope | host_channel | 每 Host Channel 一个池，或在其内按 core_channel、tsv_group 分池。后者要求 grouped TSV。与解码引擎共享范围独立。 |
| pages_per_pool | 0 | dedicated 必须为正，其他模式必须为 0。单位为 4 KiB 页。 |
| release | fill_complete | fill_complete 在整页填充完成归还。fill_start 在取得可写槽并实际启动填充时归还，等槽期间继续占用。 |

两种独立模式要求 shared_link 数据通路与 fixed_delay 或 engine_pool 解码。授权传输时预订，序列化及流水尾期间就占用额度。池满时仅暂停该目的池的读数据候选，释放后重新仲裁。Bank、Raw 和 ECC 缓冲分别归还，晚选槽仍要求正 Raw 容量。详见 [R07h](design_decisions.md#adr-loop-r07h)。

### 读 ECC 错误与重试

以下为默认配置。原有 INI 可直接使用。注入与解码时序独立，ideal 模式也能在零解码时延下验证状态。

```ini
[execution.ecc_fault]
mode = none
script =
seed = 1
cecc_ppm = 0
uecc_ppm = 0
retry_ppm = 0

[execution.read_retry]
mode = device_managed
max_device_retries = 3
retry_setup_ps = 0

[host.retry]
max_read_retries = 3
read_retry_delay_ps = 0
```

- `scripted` 需指定非空 CSV，路径相对运行进程工作目录或使用绝对路径。设备构造时检查内容。每行按物理 Channel、Die、Bank、Block（含备用块）、页和阶段唯一匹配，每次匹配重复生效，未列出的组合为 clean。首行可用下列表头。初次阶段为 0，retry 的 info 为下次阶段 1–7，允许非连续或重复阶段。cecc/uecc 的 1 表示读取次数越限，2 表示块健康原因。clean 只接受 0。
- `stable_random` 可设置种子与三个非负 ppm，合计不超过 1,000,000，余量为 clean。由种子、物理页、阶段和该页本地 Sense 序号确定，序号在设备生命周期内跨重写累积。CECC/UECC 取原因 2，重试阶段在 1–7 循环。仅该模式接受非默认种子或非零 ppm。仅脚本模式可填写 script。
- `device_managed` 按每条命令计算额外 Sense 次数，准备时间从解码失败开始。`host_managed` 按每个逻辑读片段计算额外重发次数，延迟从响应交付开始。两种预算均不含首次，0 禁止额外尝试，仅所选一侧生效。参见[终止语义](design_decisions.md#adr-loop-r07i)。

```csv
channel,die,bank,block,page,stage,outcome,info
0,0,0,0,0,0,retry,5
0,0,0,0,0,5,retry,2
0,0,0,0,0,2,clean,0
```

在仓库根目录用 `--set execution.ecc_fault.mode=scripted --set execution.ecc_fault.script=tests/ecc_faults.csv --set execution.read_retry.mode=host_managed` 可复现上述阶段链。该[测试脚本](../tests/ecc_faults.csv)还包含页 1 与页 2 的 UECC 和 CECC。

### 同页等待保护

在已有 `[execution.read_retry]` 中设置下列键。缺省 `page_protection = none`，不创建保护事件。

```ini
[execution.read_retry]
mode = host_managed
page_protection = bounded_wait
protection_timeout_ps = 50000000
```

仅支持 `execution.nand_scheduler.sense_order = ready_round` 和正的保护时限。50 µs 为实验默认值，从每次独立读解码失败并要求 Host 重发开始，包含响应、Host 延迟、重发累积和授权等待。匹配授权时转交已有在途填充机制。时限过短可能重新放行普通读，过长可能推迟等待者与最终排空。该参数不会改变 Host 的重试次数和重发延迟。故障源仍按上一节独立设置。参见 [R07j](design_decisions.md#adr-loop-r07j)。

### TSV 分组

默认 embedded 保留每条 Core Die Channel 的有效传输成本，忽略 TSV 调度选项。下面是四 Die、两条逻辑通道共享一组 8 GB/s 读数据线路的例子。将设置合入相应段，确保设备每 Host Channel 有四个 Die。

```ini
[device.topology]
core_channels_per_ucie=2
die_to_core_channel=[0,0,1,1]
tsv_groups_per_ucie=1
core_channel_to_tsv_group=[0,0]

[execution.tsv]
mode=grouped
scope=data_only
scheduler=round_robin

[execution.core_data_link]
mode=shared_link
bandwidth_bytes_per_second=8000000000
scheduler=round_robin

[execution.core_link]
organization=separate
```

- 改为两组并将映射改为 [0,1] 即可恢复独立传输。空映射随组数自动生成。有效配置输出解析后的路由和按组数计算的名义读带宽上限，未扣除空闲通道和命令竞争。8 GB/s 的单页占线仍为 512 ns。
- grouped + data_only 下命令沿用每条逻辑通道原有设置。若要汇聚命令，设置 scope=command_and_data，并使用前文正占线的 shared_link 命令配置。此时 separate 表示每组各有命令和数据两条线路，shared 表示组内命令和数据共线。grouped + data_only 不支持 shared。
- 共线先按 core_link.arbitration 选择类别。tsv.scheduler 按组、按类选择来源。fcfs 比较各来源最早连续就绪时刻，平局选低编号。round_robin 从上次该类获选通道之后循环查找，首次从 0 开始。数据源内部仍按 core_data_link.scheduler 调度，命令候选仍交给 NAND 策略。
- 模型不增加页缓冲、传播延迟或第二次序列化。详见 [TSV 决策](design_decisions.md#adr-loop-r07f)。

### 有限带宽示例

独立示例，沿用默认的零 transfer_ps。下列速率与延迟仅用于检查阶段时间。若设备有四个 Die，可另设 `device.topology.core_channels_per_ucie=2` 和 `device.topology.die_to_core_channel=[0,0,1,1]`。

```ini
[execution.core_data_link]
mode=shared_link
bandwidth_bytes_per_second=16000000000
pipeline_latency_ps=20000
scheduler=fcfs

[execution.bank_cache]
allocation_timing=sense_start
victim_hit_closure=transfer_start

[execution.cache_fill]
latency_ps=40000
```

旧 allocation 是预设。early_eviction 展开为 sense_start / allocation，early_reservation 为 sense_start / sense_complete，late_allocation 为 data_ready / allocation。两个新键分别覆盖对应维度，effective.ini 注释给出最终解析值。fill_start 表示首次尝试填充时关闭旧页，再等已有引用交接。理想端口下早选槽的 data_ready 与 fill_start 同时关闭，有限端口下后者等首次写授权。晚选槽在成功选槽时关闭。所有配置均在整页填充完成后允许新命中。

## faults：故障输入

| 完整配置键 | 默认值 | 约束与含义 |
|---|---|---|
| `faults.channel` | `0` | 目标逻辑 channel，必须在几何内。 |
| `faults.die` | `0` | 目标逻辑 die，必须在几何内。 |
| `faults.bank` | `0` | 目标逻辑 bank，必须在几何内。 |
| `faults.block` | `0` | 目标逻辑 block，必须在可见几何内。 |
| `faults.fail_sequence` | `[]` | 页号列表，例如 `[2, 1]`，按序命中目标页时各注入一次 FailedReusable。 |
| `faults.persistent_page` | `none` | 指定页每次 program 均 FailedReusable；none 禁用。 |

页号不得超出 pages_per_block；sequence 和 persistent 不同时启用。原有 CLI 故障选项默认仍作用于逻辑 block 0，但现在可通过统一配置改变目标。故障注入器独立于 Host，Host 只看到正常响应接口。

## run 与 output

`output.bandwidth_begin_ps` 默认为 0，`output.bandwidth_end_ps` 默认为 none（统计到停止）。显式终点必须大于起点。启用完整统计后额外输出指定区间，详见[带宽统计](bandwidth.md)。

| 完整配置键 | 默认值 | 约束与含义 |
|---|---|---|
| `run.max_tick_ps` | `1000000000000` | 绝对模拟时间上限，默认1s；none 禁用该上限，0 仅允许推进到 Tick 0。不是宿主墙钟超时。 |
| `run.total_events` | `10000000` | 从事件引擎初始化起累计 callback 上限；0 不限制。 |
| `run.events_per_tick` | `100000` | 同 Tick callback 上限；0 不限制。 |
| `run.rounds_per_tick` | `100000` | 同 Tick 因果轮次上限；0 不限制。 |
| `output.trace` | `false` | 是否输出 Host／Device 事件日志。 |
| `output.statistics_json` | 空字符串 | 统一统计 JSON 路径（schema 2），包含请求延迟、Pending曲线、DLU上下文历史、Bank操作、读窗口与实际读服务；空字符串关闭记录。精确历史有宿主内存开销，详见[统计说明](usage.md#统一统计)。 |
| `output.statistics_events_jsonl` | 空字符串 | 追加观察事件流路径（schema 1）；CLI别名`--stats-events`。空字符串关闭。与完整JSON可同时开启，但后者仍保留完整历史。 |
| `output.statistics_buffer_bytes` | `65536` | JSONL序列化缓冲阈值，字节，必须为正；最后调用flush/finish写出不足阈值的数据。单条超大记录完整直写，详见[内存边界](statistics_event_stream.md)。 |
| `output.effective_config` | 空字符串 | 有效配置 INI 导出路径；空字符串关闭文件导出。 |
| `output.runtime_profile_json` | 空字符串 | 程序性能诊断JSON；CLI别名`--runtime-profile FILE`。默认关闭，测量程序墙钟与工作量，不影响模拟Tick；见[诊断口径](runtime_profiling.md)。 |

这些运行限额不属于设备资源。基础 EventQueue 单独使用时默认总事件数不限；统一入口使用本表 RunLimits 作为程序级默认值。

## 有效配置与扩展

在线 `SimulationSession` 复用解析后的运行配置。`advance_before(T)` 的 T 是一次正常让出执行权的排他终点，不是配置中的 `run.max_tick_ps`；后者仍是包含端点的绝对安全上限。暂停继续不重新获得事件预算。只有显式 `set_run_limits()` 才改变安全上限，累计计数不清零。长期增量输入可设 `host.max_logical_fragments=0`，并单独设置 `host.max_resident_fragments`；默认仍保留累计保护。有限CLI一次性load整个workload，若设置驻留上限，必须容纳整份输入，CLI不会自动改成流式读取。会话不解释 `output` 文件路径或创建文件，调用方负责挂接统计、导出配置与输出结果。详见[在线会话API](usage.md#online-session)。

`--dump-config` 在运行前输出已经展开默认值、zone 大小和 Core 路由的配置。派生带宽、档位上限、逻辑容量和组装预算写为只读注释，主体可以再次经 `--config` 加载。重放导出文件时，如果其中的 output.effective_config 恰好指回输入文件，请用 `--dump-config another.ini` 覆盖，避免覆盖保护报错。

每次实验建议保存 workload、有效配置、统计 JSON、程序版本和运行命令。改变配置值不必重新编译。当前没有多文件继承或运行中热修改配置。

C++ 装配流程位于 [统一配置实现](../src/configuration/simulation_configuration.cpp)。运行组件接收各自的类型化子配置，不解析 INI，也不共享可变的全局配置对象。Core 拓扑与退役预算进入 StaticDeviceDescription；ExecutionConfiguration 由介质、UCIe、缓冲和读调度子配置组合。旧扁平 ExecutionConfiguration 字段已迁移，Supported／Selected 字段分别命名为 mocs_supported／mocs_selected；外部 C++ 调用者需要按新头文件调整。

固定协议粒度64B／4KiB、每 Bank 同时一项介质操作和双 Page Cache 不通过本入口任意修改；引入新的微架构模型需要相应实现和验证。新增参数时同步维护参数定义／默认值、字段绑定、校验、本文及测试。只新增一个能解析却不被任何组件使用的字段不算完成接入。

容量交互实验的扫描轴和固定条件见[实验参数](../experiments/capacity/README.md#固定条件与扫描变量)。计划JSON是实验工具的矩阵入口，由工具生成此处定义的标准配置；未引入另一套设备参数解释。每组`effective.ini`保留全部默认值和派生值。

[交织与到达间隔实验](../experiments/interleave_arrival/README.md#固定条件与矩阵)同样生成标准配置；计划中的`delta_ps`用于生成workload的`at`，不是新增设备时延参数。固定MOCS/Pending预算，扫描交织粒度和Host端释放间隔，保留实际链路、接收与组装等待。

## tensor适配器输入选项

`TensorBridgeConfiguration::global_chunk_bytes`默认4096字节，必须为正的64B倍数，通过适配器构造函数提供。它只组织父访存的Global子范围，不是设备几何或命令窗口，因此不增加核心INI配置项。`access()`的`compute`是本次访存前的显式计算Tick数；默认0使用因果续体。`advance_compute()`独立推进相同单位的计算区间及尾段。tensor范围与content由注册表给出。详见[tensor桥接](tensor_bridge.md)。

可选Qwen实验的`--tensor/--offset/--bytes`、`--max-new`、`--compute-ps/--tail-ps`属于外部执行器/输入模型，保留在实验CLI，不加入核心INI。`--resident`覆盖既有Host预算，`--config`使用既有后端解析；具体默认值、覆盖优先级和选中范围限制见[Qwen参数表](../experiments/qwen_online/README.md#运行)。固定计算间隔不来自OCP或GPU实测，不能与链路/介质校准参数混为一谈。

## Host 整块刷新

旧配置默认 `notify_only`，保留通知回调。以下示例允许最多两个 Die 并发维护。

```ini
[host.refresh]
mode=on_status
policy=idle_die
max_active_tasks=2
max_defer_ps=0
```

- `on_status` 收到 0x5 或 0x4 后按逻辑块及内容版本合并任务。0x4 原读仍失败。重写前须有完整成功覆盖和可靠副本。按每页 64 个片段为 `[host] retained_fragments` 预留空间，或在加载前注册 `HostDriver::set_refresh_source`。外部副本同步取样，尚未模拟取回延迟。副本缺失会使运行报告失败，禁止开始破坏性重写。
- `immediate`（默认策略）在满足安全条件后尽早建立读栅栏。`idle_die` 等该 Die 无在途或当前可发前台读。`deferred` 等当前登记的 Global 全部结束，包含未来才释放的输入。增量输入不要求关闭输入源。
- `max_active_tasks` 默认为 1，必须为正，跨通道合计，从建立栅栏开始计。`max_defer_ps` 默认 0 表示无限期等待策略条件。非零时从首次排队计时，到期只放宽策略条件，仍受并发上限、副本校验、版本及在途排空限制。
- `[execution.ecc_fault] refresh_effect` 默认 `persistent`。脚本故障可选 `until_refresh`。已观察故障的物理块在后续从页 0 至末页成功完整重写后清除对应块的脚本故障，普通整块覆盖也能触发。初始化预写不会提前消除尚未观察到的故障。详见 [R07k](design_decisions.md#adr-loop-r07k)。

## Bank Cache SRAM

默认 `[execution.sram] mode=ideal`，保留原有固定延迟和事件顺序。下例在每个 Die 对应的 Cache 之间共享一个 4 GB/s 端口。数值用于实验，未校准。

```ini
[execution.sram]
mode=shared
scope=die
shared_ports=1
shared_bandwidth_bytes_per_second=4000000000
scheduler=round_robin
fill_quantum_bytes=256
miss_return=forward
```

独立端口的替代配置如下。两方向可并行，本例峰值合计为 8 GB/s。

```ini
[execution.sram]
mode=separate
scope=die
read_ports=1
write_ports=1
read_bandwidth_bytes_per_second=4000000000
write_bandwidth_bytes_per_second=4000000000
```

| 键 | 默认值 | 语义 |
|---|---|---|
| mode | ideal | ideal、separate、shared。只对当前模式的端口设置非默认值。 |
| scope | bank | bank、die、core_channel、host_channel。每个 Host Channel 独立划分，拓扑改变时重新计算资源归属。 |
| read_ports / write_ports / shared_ports | 各 1 | 正整数，每个资源池的端口数。 |
| read_bandwidth_bytes_per_second / write_bandwidth_bytes_per_second / shared_bandwidth_bytes_per_second | 各 0 | 每个有效端口须显式给出正整数 B/s。 |
| scheduler | fcfs | shared 可改为 read_first、fill_first、round_robin。FCFS 同时就绪按入队序，RR 双方有请求且此前无授权时先写。 |
| max_consecutive | 64 | 正整数，仅在 shared 优先级调度下生效。双向持续竞争时，优先方向连续获胜达到阈值后下一次让给另一方向。 |
| fill_quantum_bytes | 4096 | 64、128、256、512、1024、2048 或 4096。每页同时只发一个段，段末重新排队。 |
| miss_return | forward | forward 在完整填充后返回触发读，readback 再走一次 64 B 端口读。 |

端口占用 ps 为本段字节数乘 10¹² 除以带宽向上取整。每笔 64 B 读另加 `execution.media_timing.cache_access_ps`，每页最后一段后另加一次 `execution.cache_fill.latency_ps`。两种额外延迟均不占端口。`victim_hit_closure=fill_start` 的关闭时刻可早于 `execution.ecc_buffer.release=fill_start` 的归还时刻，后者必须实际开始写入。见 [R07l](design_decisions.md#adr-loop-r07l)。

## Program 数据传输

默认 `execution.program_data_link.mode=ideal`，命令到达后立即启动编程。配置 `fixed_delay` 时，`transfer_ps` 为非负固定延迟（默认 0），不占线。其他模式下该值须为零。写通路不接受 auto。以下示例让读写共用每条 8 GB/s 数据线路。

```ini
[execution.core_data_link]
mode=shared_link
bandwidth_bytes_per_second=8000000000
scheduler=round_robin
pipeline_latency_ps=0

[execution.program_data_link]
mode=shared_link
```

写 shared_link 要求读通路同为 shared_link，继承其路由、带宽、整页仲裁和流水尾。每次 4096 B 占线 512 ns，额外流水尾不占线。命令是否共线由 execution.core_link.organization 决定。TSV 分组只改变共享范围。读写换向、写编码和附加校验字节不另计费。对照固定延迟可改用 `mode=fixed_delay` 和 `transfer_ps=512000`。保持介质 Program 参数只表示实际编程时长，避免把数据搬运重复计入。见 [R07m](design_decisions.md#adr-loop-r07m)。

## Base Die clock

All durations use integer ps. Omit the section for the original behavior. Example for a synchronous 1 GHz Base Die model:

```ini
[execution.clock]
mode=synchronous
period_ps=1000
phase_ps=0
phase_seed=0
align_acceptance=true
align_timer=true
align_nand_issue=true
same_edge=arrival_first
timer_resolution_ps=1
```

- `ideal` (default) preserves the legacy pump and timer order. `synchronous` uses one phase in [0, period). `independent_phase` requires phase_ps=0 and derives each phase from phase_seed and channel ID. Period and timer resolution must be positive.
- The three switches control formal acceptance, positive timer expiry and NAND selection. Threshold, Batch and zero wait act on acceptance. Timer resolution rounds the configured wait upwards even in ideal mode. Then add the first arrival and optionally round expiry up to the next inclusive edge.
- In clocked mode `arrival_first` samples inputs before expiry in that causal round. `timer_first` closes first. Custom dispatch callbacks require ideal mode and 1 ps resolution.
- All fields support CLI `--set execution.clock.mode=independent_phase` and effective INI export. Clock phases start at simulation zero and persist through preload.
- The live GPU adapter separately accepts `HBF_EVENTLAB_GPU_ISSUE_CLOCK=legacy` (default) or `rational` for the GPU controller issue grid. Rational mode rounds the configured core frequency to kHz, then uses ceil(n × 10^12 / Hz) ps for absolute edge n. This leaves GPU observation timestamps and the backend clock independent.
