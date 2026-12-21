# HBF EventLab 架构

HBF EventLab 是面向 OCP HBF v0.7.0 选定行为子集的离散事件模拟器。本文描述当前实现及所有权边界；规范依据与项目解释见[设计决策](design_decisions.md)，输入和运行方式见[使用说明](usage.md)，能力边界见[支持范围与限制](scope_and_limitations.md)。

统一配置的装配顺序为：内建默认值 → INI文件 → 显式CLI覆盖 → `resolve_configuration()`校验与派生 → 冻结配置 → 构造运行组件。`SimulationConfiguration`按device、address、host、execution、faults、run、output分组；组件接收各自的类型化子配置，不读取配置文件，也不共享一个可修改的全局参数对象。

`StaticDeviceDescription`持有几何、能力、设备选定参数、Core拓扑及容量补偿预算。`ExecutionConfiguration`组合介质时延、UCIe档位与开销、缓冲及读调度配置；Host保留自己的发送、恢复及输入限制。统一入口负责跨组校验和策略装配，合法性过滤仍由运行组件执行。具体参数与来源见[参数说明](parameters.md)。

## 1. 自动运行主线

```text
workload 文件 → read_workload → GlobalRequest[]
    ↓
HostDriver：GlobalRequestSplitter + IHostInterleaver
    → 逻辑片段 / 显式完整 DLU 写事务
    → 按 channel 待发送集合 → IHostSendPolicy
    ↓ IHostPort::try_submit
DeviceDriver：请求链路 → RX → 正式接受
    ├─ WritePath → 组装 / erase / program 候选
    └─ ReadPath → Pending / 错误 / Cache / 读窗口候选
    ↓ Device 检查合法性和资源，INandSchedulingPolicy 选择可发射操作
Bank / Cache → 介质完成 → 有限 Egress → UCIe 响应仲裁与传输
    ↓ DeliveredResponse
HostDriver：结束尝试、汇总 Global 工作，或驱动恢复任务

EventQueue + SimulationRunner 推进事件并检查 Host、Device 活动
```

Host 只依赖公开的 `IHostPort`、静态地址视图和自身记录，不查询设备的 `ReplayState`、物理映射或 NAND 私有数据。文件解析位于适配器层，核心 Host 不依赖文本格式。

同一个 `HostDriver` 支持两种输入模式：离线 `load()` 完整预检后 `start()`；增量 `start_incremental()` 后多次 `submit()`。两者共用拆分、候选、重试、恢复和统计逻辑。`host_input.cpp` 负责输入批次的预检、登记与释放事件，不另建一套 Host。`WorkloadReader::next()` 提供逐条文本解析，原 `read_workload()` 仍先读取完整文件，CLI 的离线检查边界保持不变。

增量登记以逻辑块为单位维护内容版本：成功登记该块新内容的普通写后，旧版本不再接收外部普通写；旧在途工作和内部重试/replay继续。`Version::defined` 表示已登记的输入覆盖，`accepted` 表示暂定发送进度，`successful` 表示已成功的逻辑片段；这些摘要均不替代 Device 的 received bitmap。每个 Global 的全部逻辑子工作终结后，Host 可异步通知 `GlobalCompletion`，调用方可据此追加工作。

`host_storage.cpp` 负责增量输入容量和详细对象回收。`max_resident_fragments` 按尚未安全回收的 Work 计费，包含未来释放和依赖等待；burst仍按64个逻辑片段计费。容量不足整批退回，调用方保留请求，Host不建立另一份隐藏队列。Work终结且其Unit/Attempt和重试/恢复流程不再引用详细记录后，回收Work、Unit及不再使用的GlobalRequest；结果摘要、版本覆盖/成功位图和保留区独立存活。容量释放通知合并为事件，不能同步重入接收路径。该额度不等于MOCS、Pending、数据保留额度或整个进程内存上限。

Host 的三个派生索引由 `host_indices.cpp` 集中维护：Pending 满重试集合仅收录尚未中止版本中处于 Done 的 PendingLimit Unit，查找唤醒时间时仍重新判断资格与容量反馈；Global 驻留引用计数按普通 Unit 中每个片段的 parent 登记，只在安全回收 Unit 时递减，重试不重复计费、replay 不新增 Global 引用；读顺序分别按 `(channel, group)` 登记 Queued 读、按 `(channel, Global)` 登记尚未接受且未终结的读。后者仅在 TailBatch 模式需要，且包含将来释放的前序读。索引保存 ID 或计数，详细状态仍由原对象维护。

读前序关系保持 Unit ID 顺序：同 group 前序读在成功移交时解除发送阻塞，Batch 则等待同 Global、同 channel 前序读正式接受或终结；这些发送规则不代替 Device 的返回顺序约束。Global 最终结果与驻留引用数是独立条件，两者同时允许后才在原稳定回收边界删除详细请求记录。测试在事件结束后以全扫描核对索引与原始状态；正常模拟不运行该核对，也不为索引添加事件或 Tick。

统计仍通过同一个 `IStatisticsSink` 观察真实事件。`StatisticsCollector` 用于完整历史分析；`StatisticsEventStream` 按序列化字节阈值输出JSONL后释放缓冲，不保存历史关联表。跨flush的Global、Work、Attempt、DLU generation和Bank ticket身份保持不变；离线消费者自行维护跨记录关联。详见[统计事件流](statistics_event_stream.md)。

`SimulationRunner` 负责有限离线输入；在线入口为 `SimulationSession`，它拥有同一套 EventQueue、DeviceDriver、interleaver 和 HostDriver，不复制业务状态或另建 Host。`submit()` 登记外部输入，`advance_before(T)` 处理严格早于 T 的事件，`close_input()` 封闭外部来源；完成回调内的 `submit_feedback()` 仍可生成因果后续工作。会话只暴露 Host/Device 的只读视图，避免外部绕过时间和关闭边界。见[在线会话 API](usage.md#online-session)。

会话的外部输入边界直接由 EventQueue 的当前时刻和同 Tick 执行状态派生，不维护第二份时钟。空区间使用 `advance_idle_to()` 推进时钟，不生成虚假事件、不重置累计事件数；已进入的 Tick（包括冻结但尚未执行完的 deadline 批次）不能再接受外部插入。内部反馈遵守原有同 Tick 轮次。`activity().drained()` 只描述临时活动；输入仍开放时不报告 Completed，已关闭且无事件但未排空时报告 Stalled。

`TensorAccessBridge`是独立链接的可选适配层：将固定tensor的offset/bytes转成Global子范围，通过SimulationSession复用原Host并汇总父访存结果。它只持有注册表、当前父访存、未登记偏移和已登记Global集合，不维护MOCS、DLU组装或replay副本；执行器继续拥有真实数据。`advance_compute()`还可独立推进未选择的访存间隔和末尾计算，不制造虚拟命令。CPU示例与可选[Qwen CUDA实验](../experiments/qwen_online/README.md)共用此接口，详见[tensor桥接](tensor_bridge.md)。

会话可在反馈回调中接收`request_yield()`，当前事件结束后正常暂停，尚未发生的未来事件保持待执行。一次性`resume_feedback()`将续体安排为当前Tick的后续正常事件，支持零计算间隔；普通外部输入边界保持不变。冻结deadline批次仍整体结算。`advance_until_yield()`要求调用方保证没有更早的独立外部输入；没有此保证时仍应使用有界推进。

## 2. 接口与职责边界

| 组件 | 职责与主要入口 |
|---|---|
| `StaticDeviceDescription`、`ExecutionConfiguration` | 冻结几何、能力和运行参数；保持参数校验与运行状态分离。 |
| `IHostInterleaver`、`GlobalRequestSplitter` | Global 字节地址交织与范围拆分，保留逻辑片段的 Global 归属。 |
| `TensorAccessBridge` | 固定tensor注册、Global分组和父访存汇总、严格驻留预算反馈与同步时间交接；不直接操作Device。 |
| `HostDriver` | 输入校验、合法候选、发送与反馈、内容版本、页级资源重试、Global 最终结果。 |
| `IHostSendPolicy` | 在 Host 已过滤的合法候选中选择发送优先级；内建 `fcfs`（默认）与 `fill_open`。 |
| `IHostPort` | 事务移交、异步正式接受通知、最终响应；读写响应类型分开。 |
| `DeviceDriver` | 传输、正式接受、候选管理、资源占用和完成事件的统一协调。 |
| `CommandAdmission` | 读写共用的每 channel command credit，正式接受时登记、交付时释放。 |
| `WritePath`、`WriteAssembly`、`BlockWriteOrder` | 固定写合法性、完整组装、接收/program 顺序、erase/program 生命周期。 |
| `ReadPath` | 接受侧观察、逻辑依赖、候选重查、物理绑定、结果及响应生命周期。 |
| `ReadDispatchWindow`、`IReadDispatchPolicy` | 每 channel 的读累积集合，以及 Batch、数量和 timer 释放规则。 |
| `INandSchedulingPolicy` | 从合法且资源允许的介质操作中选择优先级；内建默认 `fcfs` 和可选 `read_priority`，均不抢占、不改写同 Bank sense 顺序。 |
| `IUcieArbitrationPolicy` | 独立的传输选择接口；响应侧仲裁可传输结果，请求侧待发顺序由 Host 选择。 |
| `CapacityRetirementCoordinator` | Zone remap、备用块替换、补偿表和永久逻辑退役的一致提交入口。 |
| `RecoveryManager`、`WriteRetentionStore` | Host 恢复范围、每遍排空和预算；有限、版本化的恢复 token 保留。 |
| `EventQueue`、`AdmissionWaitRegistry` | 时间与因果顺序、取消和限额；按原因/对象的异步唤醒。 |
| `SimulationRunner` | 驱动事件并查询状态摘要，区分完成、停滞、限额和模型诊断。 |
| `SimulationSession` | 统一在线输入和时间推进，区分外部提交／事件反馈、正常暂停／安全限额及输入开放／关闭；只协调已有状态所有者。 |
| `IStatisticsSink`、`StatisticsCollector` | 接收带事件时刻的观察记录，关联Global、逻辑片段和命令尝试，提供只读统计及JSON；不参与调度。 |

overlap、写顺序、错误作用域、同组交付、同 Bank sense 顺序和所有权是固定正确性条件。策略可以改变合法候选的优先级，不能绕过这些条件。接口存在也不意味着所有替代实现均已通过验证。Core Die Channel 有独立的数据类仲裁，Cache 替换也尚无独立策略插件。

Host 将稳定发送单元身份 `SendUnitId` 与本次入队序号分开维护。FCFS 按每 channel 合法候选的入队序号选择，允许合法补片越过受阻请求；`fill_open` 先比较补齐／replay 优先级，再比较同一序号。初始入队依释放时间和输入次序登记，错误重试重新排队，`NotTaken` 保留队龄。入队序号只影响 Host 选择，不改变 Device 的接收、介质调度或 UCIe 仲裁规则。

每次发送推进先处理 Host 的恢复、重试和依赖状态，再调用 `IHostPort::channel_send_blockers()`。当前 Device 仅报告对该 channel 全部候选都成立的请求链路占用；Host 订阅返回的带版本等待条件，跳过无效队列扫描。链路释放后在同 Tick 的后续事件重新选候选，不预先固定请求、不预留资源，也不等待正式接受或最终响应。空结果只表示没有已知的统一阻塞：接收缓冲的具体容量条件仍由 `try_submit()` 最终检查，其他合法候选可以绕过受阻请求。该查询默认返回空，已有端口实现可继续仅通过 `try_submit()` 提供背压。

读统计复用真实窗口及Device状态转换：`ReadDispatchWindow`在释放时报告成员和触发原因，Device关联为稳定attempt身份；Cache pin和成功sense提交分别记录。统计接收器不管理窗口，也不产生事件。读优先只改变已就绪合法候选的选择，窗口尚未释放的读不能因优先级高而提前发射。

## 3. 地址与映射

```text
GlobalByteAddress
    ↓ IHostInterleaver：减一次 global base，并交织
ChannelAddress = channel + LocalByteAddress
    ├─ logical_view → LogicalNandAddress（逻辑 block / page / offset）
    └─ ZoneMapping → MediaAddress
                         ↓ AddressLayout::decode
                     NandSlotAddress（nominal 槽位）
                         ↓ RetiredHoleMap 命中，或 BlockReplacement
                     PhysicalNandAddress（实际目标）
```

`LocalByteAddress` 是 channel Flash 逻辑空间从零开始的字节偏移；图示的64B编号由独立类型 `LocalAddress64B` 表达。Host 顺序与恢复使用逻辑地址。备用块是额外物理容量，不增加 Host 可见地址范围。

ZoneMapping 交换 zone 的目标，不搬移用户数据；Host 必须声明涉及数据可丢弃，并完成必要排空。替换表跟随介质槽位，在 zone 映射之后生效，当前保持 channel/die/bank，只改变 block。RetiredHoleMap 保存最终目标，不形成映射链。永久逻辑退役不会因交换复活。

`inspect()` 仅供观察，实际访问用 lease 固定映射。未发射读先持逻辑内容依赖；绑定物理地址与 lease 后移到实际执行边界。

## 4. 事务边界与有限资源

| 边界 | 所有权与可观察结果 |
|---|---|
| `NotTaken` | Host 保留发送单元，订阅等待条件；没有 completion。 |
| `Taken` | Device 登记唯一移交身份、预留 RX 并开始序列化；Host 从此持续跟踪未结尝试。 |
| 到达 RX | 预留变为驻留，尚不表示占用 MOCS；资源不足时留在 RX 等待。 |
| 正式接受 | 路径接受并占用 command credit，释放 RX；异步 `AcceptedNotice` 更新 Host 接受进度。 |
| 实际发射 | 复核路径条件与物理资源，取得操作 ticket 并安排完成事件。 |
| 结果确定 | 保存结果或固定错误；物理保护与响应存储按各自生命周期释放。 |
| 响应交付 | 恰好一次释放 credit/返回槽、推进组序，再以异步反馈通知 Host。 |

Host 一次提交写 metadata 和关联 payload，二者分别持有，不拆成两条 Host 命令；这属于事务级模型，不模拟逐拍 AXI AW/W 握手。

每个物理 Bank 同时最多执行一项 read/program/erase；独立 Bank 可以重叠。没有覆盖整个 Die 的全程互斥锁，也没有完整的 Die 共享端口模型。Core Die Channel 命令和读写数据默认均为理想传输。启用 [Program 数据传输](parameters.md#program-数据传输)后，命令到达、整页数据到达、实际编程开始依次发生。写载荷可与读页共用带宽，不占 ECC 解码缓冲。两侧配置为 shared_link 后默认独立，也可按物理路由共用一条非抢占线路。命令可独立配置[固定延迟或共享占用](parameters.md#内部命令通路)。

每 channel 的请求/返回方向分别计序列化服务；服务时间与固定传播延迟分开。RX/TX 都受条目和 payload 容量限制。序列化结束可服务下一事务，在途事务的预留存储仍保持到相应边界。

## 5. 写入生命周期

```text
WritePath::submit
    → credit、字段、逻辑地址与退役检查
    → 整条 command 的覆盖/顺序预检查
    → WriteAssembly + IAssemblyStorage
         ├─ 新 page-0：等待旧依赖排空，建立 erase 准备
         └─ 完整 DLU：形成 program 候选
    → probe_erase / probe_program（查询不推进业务状态）
    → Device 取得 Bank，issue_erase / issue_program
    → finish_erase / finish_program
    → 更新介质和顺序，形成各父 command 的响应
    → response_delivered
```

received bitmap 判断片段是否收到；完整4KiB才可 program。接收游标与 program 游标分开：前页全部正式接受后可接收后页，后页 program 还须等待前页成功。完整写 burst 拆成64个片段，仍只有一个父 command、一个 credit 和一次响应。

覆盖写起点等待旧组装、操作、响应、逻辑读和物理访问排空；未接受的新起点不创建 Pending DLU。组装超时可重试同页；page-0 超时重试复用仍有效的 erase 准备，不自动扩大为整块 replay。

`ReplayState` 保存设备尚未完成的恢复义务。故障诊断区分可重用失败与物理不可用，不从 Host 的0x7直接推导“块永久损坏”。同 Bank spare 替换和永久退役由容量协调器维护。

## 6. 读取、窗口与结果所有权

```text
ReadPath::submit
    → credit、字段/地址、退役、Pending 与恢复状态
    ├─ Pending已有片段：预留结果空间并固定转发值
    ├─ Pending缺片/已知错误：固定错误响应
    └─ 普通读：登记逻辑 guard、可选组序和候选
         ├─ 当前合法 Cache hit → 安排Cache读取
         └─ 需要sense → 进入每channel窗口
              → Batch / 阈值 / 主动timer释放调度资格
              → 重查Pending、限制、组序、映射、Cache和资源
              → Sense 发射 → Sense 完成 → 数据就绪 → Cache 填充完成
    → Cache结果移交有限Egress → 响应传输 → 交付
```

Pending 可见性先于 Cache；缺失片段不能从旧 NAND 或旧 Cache 补出。空间不足而未接受的读可以重新观察，已经固定的数据或0xA不会被后来补片改写。有序 Pending 组合当前报告能力诊断，详见[限制](scope_and_limitations.md#ordered-pending)。

窗口释放资格，不形成整批完成屏障。接受有效 Batch 提示立即关闭当前集合；即使该 B 被 Pending 转发或返回0xA，也触发边界。未接受请求没有此副作用。尾 Regular 有主动 timer，不依赖后续请求到达。

普通同组读采用组头取数的保守规则；组序按 `(channel, group)` 管理，错误交付也推进组头。同组请求可以访问不同页。设备另检查同 Bank sense 顺序，高优先级受阻不应阻止其他合法 Bank 推进。

<a id="read-pipeline"></a>

### Sense、数据就绪与填充

默认每 Bank 两个 4 KiB Cache 槽。配置 `execution.bank_cache.pages_per_bank` 为其他正整数可实验不同容量，这是 OCP HBF 双槽模型之外的模拟器扩展。选择目的槽时优先无效槽，再按 LRU 选未保护、未预留的槽。默认在 Sense 发射时选槽并立即驱逐旧页。`early_reservation` 在 Sense 期间允许旧页命中，Sense 完成后关闭旧标签，等最后一个旧引用交接后才能覆盖。`late_allocation` 将选槽推迟到数据就绪，期间的命中会更新 LRU。新页按选槽时刻记录访问次序，安装动作与旧页命中不提升新页。无可用槽时，填充等待 Cache 通知并重新检查。填充后，Cache 引用保护读结果直至有限 Egress 接手。

[读流水实现](../src/runtime/read_pipeline.cpp)采用以下边界。

- 命令授权时持有地址租约并预留 Bank。命令到达且具备选槽条件后，实际启动 Sense 并采样符号内容。启用 Raw Buffer 后，每次 Sense 预订一个条目，Sense 完成起占用该条目，默认填充完成归还，启用独立 ECC 缓冲后在整页到达时归还。预订总数包含已占用条目。禁用时 Bank 自身保持一份在途结果。
- 默认在填充完成时释放 Bank。选择 Raw 移交或 ECC 缓冲移交后，Bank 分别从 Sense 完成或整页到达时起可服务另一页，但仍需满足保序和资源条件。同页未完成的填充触发重新查 Cache，不能为同一物理页并发发出重复 Sense。同 Bank 的擦除与编程须等在途填充全部结束。
- 理想或固定延迟路径在 Sense 完成后加 `transfer_ps`，零延迟直接推进。共享模式按 (Host Channel, Core Die Channel) 路由，在同轮 Completion 完成后于 Arrival 仲裁。FCFS 按就绪 Tick、ticket 排序。轮转按 (Die, Bank) 从上次获选者的后继开始，同 Bank 取最早就绪项。队列只引用已有 Bank 或 Raw 条目。完整 4 KiB 不可抢占，序列化 ps 为 ceil(4096 × 10^12 / Bps)，随后才计入不占用通路的流水延迟。
- 数据就绪（含可选解码）后首次尝试填充，等旧引用交接或晚选槽成功后才开始计算填充服务时间。完整填充后才可命中。触发读默认此时结束并释放地址租约，readback 模式等额外的 64 B 读完成。[TSV 分组](parameters.md#tsv-分组)决定物理占线范围，各 Core Die Channel 保留自己的队列。可选[读 ECC 解码](parameters.md#读-ecc-解码)位于传输流水尾之后、data-ready 之前。排队与解码不占传输线路，默认沿用原 Bank 或 Raw 条目。启用[独立 ECC 缓冲](parameters.md#ecc-独立缓冲)时，线路授权与目的缓冲预订同时完成。整页到达后由该池持有至实际填充开始或结束。更早释放物理资源不结束原页的在途填充。可选 [Bank Cache SRAM](parameters.md#bank-cache-sram) 限制命中读取与填充带宽。普通写数据传输争用仍未纳入该端口。
- [读 ECC 错误与重试](parameters.md#读-ecc-错误与重试)默认关闭。Clean 和 CECC 进入填充，UECC 和 Retry 取消填充。内部重试保留命令并重新竞争物理资源，Host 重试在收到 0x6 后重发。Host 对 0x4/0x5 默认只通知，也可[调度整块刷新](design_decisions.md#adr-loop-r07k)，经原写通路和恢复机制执行。
- `StatBankOperationFinished` 记录 Bank 释放。非默认流水通过 `DeviceTrace` 按 ticket 观察 `sense-finish`、`transfer-ready`、`transfer-start`、`transfer-finish`、可选的 `ecc-ready`、`ecc-start`、`ecc-finish`、`data-ready`、可选的 `fill-wait`、`fill-start` 与 `cache-fill`。默认配置保留原有事件序列。`DeviceStatistics` 提供预留命中、等待填充次数及累计等待 ps、每 Bank 最大预订数等。Raw 满检查次数可能重复计入同一候选。
- 模拟 GPU 的 `HBF_EVENTLAB_READ_OBSERVATIONS` 在启用分阶段读通路时也输出以上边界。记录依次为动作、Tick、Bank 操作 ticket、Channel、Die、Bank、Block 和 Page。额外的 `reserved-hit` 使用读请求的 attempt ID 代替 ticket，便于关联旧页读取。

`IReadResultStorage`/`ReadResultLease` 表示有界数据所有权，Parent 只持句柄。普通读在 issue 采样符号内容、finish 固定结果，随后释放逻辑 guard 和物理 lease；响应仍可等待链路。Pending 转发不需要介质 lease。

## 7. 状态所有权

| 所有者 | 关键状态 | 更新或释放边界 |
|---|---|---|
| 静态描述 | geometry、capability、选定参数、Core拓扑、容量预算 | 单次模拟冻结。 |
| 容量协调器及映射组件 | zone映射、替换、RetiredHoleMap、逻辑退役、内容代次、lease | 排空、失效与一致提交。 |
| `NandMediaState` | 物理页符号内容、不可用状态、擦除历史 | 介质操作完成。 |
| `CommandAdmission` / `ReadOrderTracker` | command账本与组内命令队列 | 接受／响应交付。 |
| `WritePath` / `WriteAssembly` / `IAssemblyStorage` | 准备状态、ticket、父响应、位图、deadline、PageData | 组装、操作终止及交付。 |
| `BlockWriteOrder` / `ReplayState` | 接收/program游标、活动页、恢复终点及绑定 | 收齐、program结果、合法重启或显式内容废弃。 |
| `ReadPath` / `LogicalAccessTracker` | 候选、逻辑依赖、操作、固定结果句柄 | 结果稳定/错误终结释放依赖；交付释放结果。 |
| `DeviceRuntimeState` / `BankCache` / `EgressBuffer` | Bank ticket、Cache槽及引用、有限返回存储 | 操作完成、结果交接和响应交付。 |
| `DeviceDriver` | 移交事务、RX/TX、窗口、候选索引、拥有的事件 | Taken至最终反馈。 |
| `HostDriver` | Global与片段结果、发送单元、尝试表、暂定接受bitmap、内容版本、`PageRetry`、容量反馈版本与重试timer | 响应修正发送进度；页修复、重发和逻辑最终归属；不复制设备Assembly或Pending账本。 |
| `RecoveryManager` / `WriteRetentionStore` | 恢复任务、旧尝试集合、终点、预算、固定token前缀 | 每遍排空、重发、成功或有限失败。 |
| `EventQueue` / `AdmissionWaitRegistry` | 时间、因果轮次、事件/订阅ID、通知版本 | 调度、回调、取消。 |

context generation 和操作ID防止旧事件作用于新对象，不是 block 重写epoch，也不是 PEC。显式 discard/remap 的内容代次只标识被放弃的逻辑内容；普通page-0或spare替换不借此清除未完成恢复。

## 8. Host反馈恢复

页级资源修复由 `HostDriver` 管理：`Version::accepted` 是暂定发送进度，`Version::retries` 记录当前页的 `Repairing`、`Draining` 或 `AwaitingPredecessor` 状态，`Unit` 保存该发送单元的重试原因和次数。正式接受错误命令也会置位，因此收到错误后必须修正，不能把该bitmap当作Device的数据驻留证明。

0x4仅重试失败命令，保留有效补片；0x5等待该页旧移交尝试全部终结，核验完整数据后整页重发。后继0x6/info1与前页资源错误关联，修复按最早受影响页推进。容量相关完成反馈或正时间间隔timer触发重查；无效timer会取消，活动修复状态纳入Host排空摘要。具体边界见[页级重试决策](design_decisions.md#adr-loop-h20)。

这些页级状态与 `RecoveryManager` 的program-fail任务分开；replay内的资源重试不创建新的block恢复任务。下面的block恢复屏障只用于program-fail流程，不能直接套用于仍有有效Pending片段的0x4修复。

Host从自己的命令表定位0x7失败页。先收到后继0x6/info2时等待真正根因，不把后继地址当成失败位置。每遍失败冻结同块已经移交而未处理最终反馈的有限旧集合，包含Link、RX和已接受的读写；新到普通读不持续扩大该集合。

旧集合排空且根因已知后，Host核验并固定原内容的恢复前缀，从保存的Global地址和token重新生成普通写。多响应合并一个任务；再次失败保留最远未完成终点，预算不重置。默认最多三遍，每遍首条page-0正式接受时计一次；逐页等全部成功响应后推进。

数据不足或预算耗尽结束相关逻辑工作，继续排空已移交事务，其他块可继续。不会读取NAND私有状态补数据、清空设备恢复义务或虚构容量退役。具体解释见[恢复决策](design_decisions.md#adr-loop-h11)。

## 9. 事件、通知与停止

正常事件按 `(Tick, round, phase, EventId)` 确定顺序。同刻回到相同或较早phase进入下一轮，较晚phase可在当前轮执行。所有正常轮次排空后，冻结同Tick组装deadline集合并整批结算，再处理超时反馈；窗口timer属于正常事件。

`run_next()` 可以执行整个deadline批次，`executed`按真实callback计数；限额先检查整批预算。事件/轮次限额保留现场，不增加虚构Tick或强制完成请求。回调异常消费本事件，剩余冻结批次保持优先。

等待通知按原因与对象订阅；revision复核避免漏唤醒，多原因是OR，通知只表示条件可能改变，回调必须重新检查。重复通知合并，取消包含已排队通知。物理lease析构只更新计数和dirty记录，在稳定边界调用 `publish_releases()`，避免析构重入。

Runner只查询各所有者摘要。有未来timeout、窗口或完成事件就直接跳时；无有效事件而仍有工作才报告Stalled。Completed需要Host与Device瞬态都排空，逻辑成功另报。持久NAND、映射、PEC、无活动引用的Cache和已放弃恢复留下的限制无需清零。

Host的Global完成汇总由登记和最终状态转换维护两个精确计数：未完成数、最终失败数。完成查询不遍历历史`results_`；历史摘要继续供依赖、去重和结果查询使用。尚未释放的已登记输入计入未完成，内部命令重试不计为新Global，详细对象回收不改计数。未完成数为0仍须检查完成通知、输入源状态及双方活动，见[实现决策](design_decisions.md#adr-host-efficiency-01)。

## 10. 集成与生命周期要求

正式入口见[CLI源码](../examples/minimal_loop.cpp)。构造关系为：静态描述与配置 → EventQueue → DeviceDriver → interleaver → HostDriver → SimulationRunner。端口、地址转换器和时钟必须比Host存活更久；外部EventQueue必须比Device存活更久。

低层组件测试可以显式构造路径与有界结果替身；正式闭环由Device安排完成，Host不得直接调用finish或response_delivered来代替反馈。回调异步执行，析构仅用于关闭模拟实例，不是运行时撤回已开始NAND操作的协议。

容量协调器提交前检查排空、数据可丢弃、健康资源与密度，准备候选后同步失效，再一致提交。失效回调不可重入修改或获取新pin；异常保留旧映射与quiesce，已经发生的物理损坏不回滚。附着的映射组件不能绕过协调器修改。

## 11. 统计观察边界

程序性能诊断采用独立的`RuntimeProfile`，不借用模拟事件统计或Tick。Host、Runner／Session及tensor适配器可挂接同一调用方持有的实例；默认不挂接。固定大小的区域汇总区分包含子调用和自身墙钟时间，实际扫描计数只随既有遍历更新；不保存逐调用历史、不反馈给调度、不引入事件。详见[程序性能诊断](runtime_profiling.md)。

Device与通知注册表也可挂接同一诊断实例，记录通知原因、订阅命中、实际回调和读状态检查。通知契约区分`PhysicalUsers`／`ZoneUsers`的排空进展与`PhysicalState`／`Zone`的可用性或接收／映射状态变化。已接受的普通读观察后者和逻辑块状态；仅可形成数据结果却缺少空间时额外订阅`ResultSpace`。返回缓冲按channel预算隔离，介质完成的结果所有权移交不冒充空间释放。释放通知继续遵循安全发布边界和单次订阅版本检查，不修改Bank调度、读窗口或模拟时延。详见[通知契约](design_decisions.md#adr-runtime-efficiency-01)。

Host与Device通过`IStatisticsSink`发布已经发生的生命周期事实；`StatisticsCollector`只保存观察历史及汇总，不参与发送、组装或资源调度。请求统计与Pending统计共用一个sink；默认不挂接，开启后也不添加采样事件或模拟Tick。

`WriteAssembly`仍唯一拥有Pending上下文、received bitmap和阶段。其`accept`、`queue_program`、`start_program`、`retire`在状态提交后发布只包含值的`AssemblyObservation`；`WritePath::set_statistics_sink`补上`EventQueue::now()`，`DeviceDriver`负责装配。program提交失败抛出异常时，不发布虚假的retired。析构仅释放宿主资源，不属于模拟终结事件。

统计按`(channel, local_dlu, generation)`保存上下文历史；按channel聚合Collecting、Ready/ProgramQueued、Programming及总数，输出变化点曲线和占用积分。观测记录内的命令成员只包含真正加入Assembly的命令；通过传输尝试连接Host逻辑工作。统计历史是模拟器的分析存储，不增加被模拟的组装容量。完整字段、终结原因、活动记录和曲线重建规则见[Pending统计说明](usage.md#pending曲线与dlu上下文)。

Bank状态仍由`DeviceRuntimeState`唯一维护。DeviceDriver 在实际启动介质操作与释放 Bank 时发布`StatBankOperationStarted/Finished`，复用执行ticket和事件时刻；`StatisticsCollector`保存`bank_operations`历史，供离线积分。准备失败／回滚不记发射，析构不伪造完成。统计仅保存观察事实，不能作为Scheduler判断Bank可用性的依据。容量实验工具直接消费这些记录和原有Pending／命令历史，相关口径见[实验说明](../experiments/capacity/README.md)。
