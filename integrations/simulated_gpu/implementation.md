# HBM 缓存如何接入 Accel-Sim 和 HBF-EventLab

[实验入口与参数](../../experiments/simulated_gpu/hbm_cache/README.md) · [联合模拟器构建说明](README.md)

接入的关键是把 **GPU 发出的需求** 和 **为满足这笔需求产生的存储事务** 分开。GPU 发出一笔 32 B 权重读，桥接器保留原始 `mem_fetch` 和来源。缓存控制器可以为它发起多笔 HBF 读和 HBM 写，最后只向 GPU 返回一次原请求。普通 HBM 访问继续走原生路径。

这样分工有两个原因。EventLab 知道怎样读出 HBF 数据，却看不到 GPU 的普通 HBM 流量。Accel-Sim 的 GPGPU-Sim 内存分区能让两类流量共用 DRAM 调度器，却无需理解整行填充、合并和替换策略。桥接器在两者之间翻译地址、请求身份和完成事件。

## 1. 从哪里开始读代码

下表的链接指向本仓库维护的源码。补丁中的 `src/gpgpu-sim/` 相对于构建副本的 `sim/gpu-simulator/gpgpu-sim/`。要看包含上下文的完整函数，可在副本中搜索表内符号。

| 层次 | 文件与入口 | 职责 |
| --- | --- | --- |
| 已有联合模拟接口 | [eventlab_backend.patch](accel_sim/eventlab_backend.patch) 中的 `hbf_system_t` | 选择 EventLab 后端，转发请求、回包和时钟。缓存复用这一入口 |
| 新增分区接入 | [hbm_cache.patch](accel_sim/hbm_cache.patch) 中的 `hbf_cycle()`、`dram_cycle()` | 分离原请求与物理事务的额度，在 HBM 入口仲裁，在返回队列分流 |
| 桥接器扩展 | [接口](accel_sim/hbf_eventlab_bridge.h) 和 [实现](accel_sim/hbf_eventlab_bridge.cc) | 对外保留兼容 C++11 的接口，在私有 `implementation` 中连接 C++17 控制器、EventLab 和 `mem_fetch` |
| 新增缓存策略 | [hbm_cache.hpp](include/hbf_eventlab/gpu/hbm_cache.hpp)、[hbm_cache.cpp](src/hbm_cache.cpp) | `Cache::Impl` 管理 Tag、路、在途缺失记录（MSHR）和填充。通过 `Ports` 发事务及回复，可脱离 Accel-Sim 做[单元测试](tests/hbm_cache.cpp) |
| 新增容量计算 | [hbm_config.cpp](src/hbm_config.cpp) 中的 `read_config()`、`layout()` | 校验参数，计算普通区、对齐余量、整组数据和元数据空间 |
| 新增收尾处理 | [hbm_drain.patch](accel_sim/hbm_drain.patch) 中的 `gpu-sim.cc`、`mem_latency_stat.cc` | 区分 GPU 执行结束与填充排空，避免把内部读计到某个 SM 名下 |

### 构建时怎样接上

从[实验构建脚本](../../experiments/simulated_gpu/hbm_cache/build.sh)进入。它准备独立源码副本，再调用[适配层构建脚本](accel_sim/build.sh)。后者会直接修改传入的模拟器树，因此应传入副本。脚本检查并应用原有补丁，再应用 `hbm_cache.patch` 和 `hbm_drain.patch`，将桥接器头文件和实现复制到 `src/gpgpu-sim/`，通过 `HBF_EVENTLAB_LIBRARY` 链接适配库和 EventLab 核心静态库。控制器源码由 [CMakeLists.txt](CMakeLists.txt) 编入适配库。

改缓存策略时编辑仓库中的 C++ 源码。改分区仲裁时维护补丁。只编辑构建副本会导致下次独立构建丢失改动。完整构建命令见[构建和运行](../../experiments/simulated_gpu/hbm_cache/README.md#构建和运行)。

### 运行时怎样选路

[replay.sh](../../experiments/simulated_gpu/hbm_cache/replay.sh) 先清理继承的后端和缓存环境变量，再根据第六个参数选择路径。

| 参数 | 开关 | 权重读路径 |
| --- | --- | --- |
| `native` | `-gpgpu_hbf_enabled 0` | 按原生 GPU 配置访问 HBM |
| `bypass` | `HBF_BACKEND=eventlab`，无缓存配置 | 既有桥接器直接向 `GpuPageController` 提交需求 |
| 缓存 INI 路径 | 额外设置 `HBF_HBM_CACHE_CONFIG` | `setup_cache()` 解析配置并计算布局。比例为零时提前返回，正比例才构造 `Cache` 并绑定两个端口 |

正比例要求详细 DRAM 模型和 EventLab 后端。普通显存需求由 [capacity.py](../../experiments/simulated_gpu/hbm_cache/capacity.py) 预检后经 `HBF_HBM_ORDINARY_BYTES` 传入。运行中 `ordinary_hbm()` 按已见的 4 KiB 普通页检查容量下界。Trace 中没有出现的分配无法由此推断。100% 缓存要求普通区需求为零。

## 2. 跟踪一笔 32 B 权重读

以 [Qwen 配置](../../experiments/simulated_gpu/hbm_cache/config/qwen.ini) 的 128 B 行、SRAM Tag、直接转发为例。假设 HBF 相对地址为 `0x1020`，所在行从 `0x1000` 开始，行内偏移是 32 B。以下是按代码推导的单笔示例，未指定实际耗时。

```mermaid
sequenceDiagram
    participant P as 来源分区 hbf_cycle
    participant B as EventLab 桥接器
    participant C as Cache
    participant F as EventLab 页控制器
    participant D as 目标分区 dram_cycle
    P->>B: push 原始 mem_fetch
    B->>C: read(id, 0x1020, 32)
    alt 首次缺失
        C->>B: hbf_read 两笔 64 B
        B->>F: enqueue 两个后端请求
        F-->>B: 各自完成
        B-->>C: 最后一笔回调触发 arrive
        C-->>B: reply 原 id
        B-->>P: pop_return_for 返回原请求
        C->>B: fill 四笔 32 B
        B->>D: 经共享仲裁进入 DRAM
        D-->>B: finish_hbm 逐笔完成
        B-->>C: 最后一笔完成后 publish
    else 已发布的行命中
        C->>B: hit 读取数据槽内偏移 32 B
        B->>D: 经共享仲裁进入 DRAM
        D-->>B: finish_hbm
        B-->>C: 数据就绪
        C-->>B: reply 原 id
        B-->>P: pop_return_for 返回原请求
    end
```

图中箭头表示依赖关系。直接转发时，原请求进入返回队列后，填充即可推进。来源分区若有背压，实际取走原请求的时刻可以晚于填充开始。

1. **接收。** 原有地址路由将 HBF 请求交给 `memory_partition_unit::hbf_cycle()`。它检查 `full()` 后调用 `hbf_system_t::push()`。桥接器用 `logical()` 取得相对地址，`admit()` 分配 ID，把原指针存入 `owned`。缓存只接收 ID、地址和长度。写入、原子操作以及未按 32 B 对齐或跨缓存行的单笔输入都会被拒绝。
2. **查 Tag。** `Cache::read()` 放入 `incoming`。`tick()` 按 `tags_per_cycle` 推入 `pipeline`，等满 `tag_cycles` 后转入 `resolved`。HBM Tag 模式还须先读回整组 Tag。此时 `resolve()` 先查 `pending`，再查有效路。
3. **首次缺失。** 预留一路并将旧行置为无效，按块号创建 `MissEntry`。`send()` 描述整行，`pump()` 拆成相对地址 `0x1000` 和 `0x1040` 的两笔 64 B 读。桥接器按 4 KiB 页调用 `map_page()`，加上页内偏移，交给原有 `GpuPageController`。大行跨页时各片分别映射。两笔提交不代表两次 NAND Sense，后端仍可合并和复用 Bank 内数据。
4. **到齐和填充。** `arrive()` 在整行到齐后触发。默认 `forward` 立即回复等待者，随后由 `fetched → fills → start_fill()` 发出四笔 32 B HBM 写。`reread` 保留等待者，等 `publish()` 后为每笔需求调用 `read_data()`，示例中多一次 32 B HBM 读。HBM Tag 模式还需在数据写完后更新一个 32 B Tag sector，完成后才能发布。
5. **同块再次访问。** 发布之前查到 `pending` 计入 `merged`。若已取到整行且允许转发，可以立即回复。发布后再查到有效路才计入 `hits`。`read_data()` 增加该路的 `readers`，等真实 HBM 读完成后释放，期间禁止替换。
6. **返回。** `Ports::reply` 通过 ID 找回原请求，`complete()` 将它放入来源子分区的 `returns`。只有来源分区调用 `pop_return_for()` 取走它时，桥接器才从 `owned` 删除对应记录。来源由原请求决定，可以与缓存槽所在的 HBM 分区不同。

## 3. 两个端口如何连接两套模拟器

[端口声明](include/hbf_eventlab/gpu/hbm_cache.hpp) 中，`issue(Transfer, Done)` 尝试提交一笔内部事务，`reply(id, hit)` 表示一笔 GPU 需求就绪。桥接器在 `setup_cache()` 绑定这两个回调。定位丢包或重复返回时，先区分三种身份。

| 记录 | 键 | 谁负责结束 |
| --- | --- | --- |
| `owned` | GPU 需求的 `GlobalRequestId` | `pop()` 交回原始 `mem_fetch` |
| `hbf_pending` | 每笔后端读新分配的 `GlobalRequestId` | EventLab 结果观察器调用 `finish()`，取出并执行回调。后端失败会抛出错误 |
| `hbm_pending` | 每笔内部 HBM 事务新建的 `mem_fetch*` | `finish_hbm()` 取出并执行回调，分区弹出并删除内部请求 |

`cache_transfer()` 返回 `false` 表示端口没有接收事务，控制器保留当前位置，下个 tick 重试。返回 `true` 后由接收方负责回调一次。`Batch::remaining` 按完成字节递减，归零才触发行级回调。因而分区间返回顺序改变也不会提前发布缓存行。

### HBM 地址和真实竞争

`data(slot) = ordinary + padding + slot × line`，其中 `slot = set × ways + way`。命中读再加行内偏移。HBM Tag 紧随所有数据槽，每路按 16 B 计，每组向上对齐至 32 B。SRAM Tag 的空间单独报告。普通请求保留原有地址映射，容量检查不承担虚拟地址重映射。

桥接器为每笔内部 32 B 事务构造 `mem_fetch`，由原生地址解码器的 `get_tlx_addr().chip` 选择分区，放入 `hbm_requests[chip]`。这些请求直接在内存分区注入，避免再次触发 L1/L2 查询或 HBF 路由。

- **入口仲裁。** `dram_cycle()` 中的 `try_cache()` 先用 `peek_hbm()` 查看队首，检查 DRAM 队列和目标子分区的 credit（在途额度），成功后才 `take_hbm()`。每分区每个 DRAM tick 最多接收一笔普通或内部事务进入 `m_dram_latency_queue`。`m_cache_turn` 在成功后把优先权交给另一方，优先方阻塞时另一方可前进。
- **防止相互等待。** 开启缓存后，`hbf_cycle()` 的原需求受桥接器和查询队列上限约束。若它先占满 DRAM credit，又必须等填充才能返回，填充就可能永远拿不到额度。因此只在实际 HBM 事务入队时借用额度。旁路仍走旧逻辑。
- **返回分流。** DRAM 返回队首若属于 `hbm_pending`，分区执行回调、归还额度并释放内部对象。其他请求沿原路径返回 L2。内部读没有合法 SM 编号，`mem_latency_stat.cc` 跳过按 SM 索引的记录，保留 Bank 总量。

这里新增了入口仲裁和返回分流。DRAM 的命令调度、Bank 时序与 EventLab 的 Flash、Bank、Die、Channel 内部时序沿用原实现。

## 4. 时钟、背压和 kernel 边界

每个 DRAM 时钟，`gpgpu_sim::cycle()` 先调用一次 `hbf_system_t::cycle_at()`。桥接器 `advance()` 将秒换算为皮秒，先用 `advance_open()` 推进 EventLab，再执行一次 `Cache::tick()`。随后依次运行各分区的 `hbf_cycle()` 和 `dram_cycle()`。因此增加分区数不会把控制器每周期预算乘以分区数。本轮刚进入 `incoming` 的请求要等下一次查询调度。

| 观察到的阻塞 | 代码中等在哪里 | 恢复条件 |
| --- | --- | --- |
| `full()` | 原请求留在来源分区 | `owned` 和查询队列都有空位 |
| `mshr_stalls`、`way_stalls` | `resolve()` 保留已查 Tag 的队首 | 有空闲 MSHR，且有未预留、无读者的可用路 |
| `fill_stalls` | 已取回的块留在 `fetched`，仍占 MSHR | 有界填充队列腾出位置 |
| `bandwidth_stalls`、`port_stalls` | `pump()` 保留尚未提交的片段 | 周期预算恢复或桥接器能接收事务 |

`set_kernel_done()` 打印 `HBM_KERNEL`，记录 GPU 执行结束。串行回放器拿到完成 UID 就可能停止推进时钟，所以 `finished_kernel()` 在桥接器仍忙时返回 0，继续推进未完成的填充和后端事件。排空后才调用 `kernel_boundary()` 并交出 UID。默认保留有效行，配置为逐 kernel 清空时才调用 `clear()`。跨 kernel 时钟重置由桥接器调整时间原点，保证 EventLab 时间单调。

## 5. 如何从实验数据核对适配

在单次回放输出中，用 `eventlab.csv` 的同一 ID 对照 `INGRESS → COMPLETED → RETURNED`。用 `cache.csv` 的 `ready_ps - arrival_ps` 看需求就绪延迟，结合 `run.log` 中的 `HBM_LAYOUT`、`HBM_CACHE`、`HBM_KERNEL` 检查布局、流量和执行周期。缓存日志中的地址是 HBF 相对地址，桥接日志中保留 GPU 原地址。按 ID 关联可避免混淆。最终排空后应满足以下关系。

- `accesses = hits + misses + merged = replies`，每个成功分配的缺失最终对应一次填充。
- `32 × hbm_completed = hit_bytes + reread_bytes + fill_bytes + tag_read_bytes + tag_write_bytes`，普通 HBM 流量单列。
- `owned`、`hbf_pending`、`hbm_pending` 均为空。单看 GPU 需求已返回，无法确认异步写入已结束。

## 6. 修改适配时的验证顺序

改替换、合并或填充时，从 `Cache::Impl` 和独立端口测试开始。改 HBM 注入和返回时，同时检查 `cache_transfer()`、`dram_cycle()` 与 `finish_hbm()` 的所有权和额度是否成对。接入新的存储后端时，需保留拒绝可重试、成功后恰好一次完成以及排空检测这三个约定。

先跑 `validate.sh quick` 检查控制器和 0% 逐事件回归，再跑 `timing` 检查物理竞争与冷热差异，最后用 `workload` 核对真实 CTA 和指令数。参数和命令见[实验指南](../../experiments/simulated_gpu/hbm_cache/README.md)。当前只模拟只读权重的时序与符号内容。`Management::hint()` 和 `write()` 预留了接口，当前调用会报错。实现软件放置或写回仍需定义一致性、脏行、写回完成与清空规则。
