# HBM 作为 HBF 只读缓存

这一实验在 Accel-Sim 的 HBF 地址路由后增加一个跨 kernel 保留的硬件缓存。只读权重来自 EventLab。普通数据、缓存数据、填充以及可选的 HBM Tag 使用同一个 Accel-Sim DRAM 调度器。未提供缓存配置或比例为零时走原有路径。

[Accel-Sim 适配与代码详解](../../../integrations/simulated_gpu/implementation.md)

## 从回放结果生成图表

运行 `validate.sh all` 后，[charts.py](charts.py) 会根据验证目录中的 `timing.json` 和 `audit.json` 生成 SVG 和单页矢量 PDF。绘图需要支持 PDF 的 Pycairo 和中文字体。Ubuntu 系统 Python 对应的软件包为 `python3-cairo` 和 `fonts-noto-cjk`。仅运行 quick 无需这些依赖。

如需单独重绘，将 `$results` 设为包含上述任一 JSON 文件的目录，在仓库根目录执行以下命令。使用独立输出目录可保留原校验记录。

```bash
out=$(mktemp -d)
python3 experiments/simulated_gpu/hbm_cache/charts.py "$results" --out "$out"
echo "$out"
```

## 构建和运行

从仓库根目录执行。需要 Linux、Bash、Python 3.10 以上、CMake 3.20 以上、支持 C++17 的编译器、GNU Make、tar、xz、Git、Bison、Flex、makedepend 和 CUDA Toolkit。回放阶段使用 CPU。上游准备步骤见[联合模拟器说明](../../../integrations/simulated_gpu/README.md)。

- SIM_SOURCE 默认为 .local-hbf-sim，指向完成 bootstrap 的独立源码树，需保留两级 .git 目录。上游 HBF-Sim 固定为 3415a3171d9312fac6a835bc1aa188f7aab685c0，GPGPU-Sim 固定为 6c3cf4ff32110908386d605a7034fc67666a92de。
- 需要 shared-replay-20261126 原始包，包括 short、qwen 和 capture。将其解压到仓库根目录。首次可在包目录执行 sha256sum -c SHA256SUMS。
- timing 和 all 还需要 [latency_validation](../latency_validation/README.md) 的 results/{default,no_compute}/{serial,parallel}/replay。两组各 16 步，计算迭代数分别为 8192、0。保留 manifest.json、kernelslist.g、image-pages.txt 和压缩 trace，脚本逐一校验。采集物和构建产物由 Git 忽略。

```bash
exp=experiments/simulated_gpu/hbm_cache
export CUDA_INSTALL_PATH=/usr/local/cuda
export SIM_SOURCE="$PWD/.local-hbf-sim"
parent=$(mktemp -d "$PWD/build-hbm-run-XXXXXXXX")
export HBM_BUILD="$parent/joint" HBM_RESULTS="$parent/results"
JOBS=8 bash "$exp/build.sh" "$HBM_BUILD"
bash "$exp/validate.sh" quick
bash "$exp/validate.sh" timing
bash "$exp/validate.sh" workload
bash "$exp/validate.sh" all
```

也可以只执行其中一条 validate.sh 命令。未指定 HBM_BUILD 时每次在新目录中自动构建。要续跑，保留同一 HBM_BUILD 和 HBM_RESULTS。指定 HBM_TEST_BUILD 可单独选择构建最新单元测试的 CMake 目录。系统缺少编译工具时可将 HBM_BUILD_TOOLS 指向解包后的工具目录，脚本使用其中的 usr/bin 和 usr/share/bison。本机默认查找 build-hbm-cache-base/tools。

build.sh 创建全新目录，复制上游源码并排除已有可执行文件和库目录，在副本应用补丁。已有目标目录将被拒绝。编译输出见 build.log。禁止对原始采集目录运行写入或清理操作。

| 命令 | 执行内容 | 验收证据 |
| --- | --- | --- |
| quick | 控制器测试、容量和日志解析、7 组短回放 | quick.json、run.log、eventlab.csv、cache.csv |
| timing | 59 组联合回放及机理对照，计算冷热两轮统计 | timing.json、timing.csv、figures |
| workload | 先验证 quick，再依次运行 1 CTA、4 CTA 和原始网格 | workload.json、audit.json、workload.csv、figures |
| all | 按顺序验证以上各阶段，汇总数据和中文报告 | validation-*/status.json、report.md、figures |

每次调用打印独立的 validation 目录。status.json 记录阶段位置、版本、平台和最终状态。进程异常、输入缺失、未通过校验、超时均返回非零。阶段复用要比对输入、库、二进制、配置、校验脚本和输出摘要。Qwen 在相同运行环境下可复用已完成的单项回放。断点粒度为已完成的实验，进程内的模拟状态不做快照。独立输出根目录采用互斥锁，防止并发覆盖。

快速回放默认每项 120 秒，微基准每项 180 秒，Qwen 每项 172800 秒。QUICK_TIMEOUT、TIMING_TIMEOUT、QWEN_TIMEOUT 可覆盖这些秒数。TIMING_WORKERS 默认 6，WORKLOAD_WORKERS 默认 8。根据内存、CPU 和磁盘余量调整并发。Qwen 每 15 秒记录进程、CPU tick、驻留页、输出字节和距离上次输出的秒数。QWEN_STALL_SECONDS 默认 3600 秒，无输出超时后保留现场。长时间无输出只能作为异常线索，需结合 CPU 计数、事件时间、在途事务和日志缓冲判断。真实 HBF 延迟可能超过默认指令进度探测窗口，因此长回放按参考包关闭该探测，保留外部监控、完整性及排空检查。超时结果不计入验收。

## 结构和时序

```mermaid
flowchart TD
    A[SM 和 L1] --> B[原生 L2 子分区和地址路由]
    B -->|普通数据| C[原生 DRAM 仲裁]
    B -->|HBF 地址| D[只读缓存控制器]
    D --> T[SRAM Tag 或 HBM Tag]
    T -->|HBM Tag 事务| C
    T -->|命中| C
    T -->|首次缺失| E[MSHR 和 EventLab 页控制器]
    T -->|同块在途| E
    E --> F[Host 和 Device 及 Bank]
    F --> G[整行就绪]
    G -->|异步填充| C
    G -->|直接转发| H[原请求所属子分区返回队列]
    C --> I[原生 HBM 分区和 DRAM 时序]
    I -->|命中或填充后重读| H
    H --> B
```

- **请求入口**。memory_partition_unit::hbf_cycle 保留原始 mem_fetch，通过桥接器投递请求。既有 HBF L2 策略 0 在 L2 子分区绕过 L2 数据缓存。普通路径保持原生 L1/L2。HBF 权重输入以只读方式预装，运行时拒绝缓存地址写入和原子操作。每个 GPU 请求应为对齐的 32 B sector 或同一缓存行内连续的多个 sector。
- **Tag 查询**。每个 DRAM tick 发起和解析最多 tags_per_cycle 次查询。查询管线延迟 tag_cycles。SRAM 用独立端口计数，HBM 模式还要读取该组全部 Tag，受数据端口和 DRAM 共同限制。组相联查询在完成时依据模拟的标签状态判定。查询到同一未完成块时并入 MSHR。统计中的 hit、miss、merged 互斥。
- **命中**。锁定该路，按缓存数据槽偏移生成 HBM 读取。每个 32 B 事务完成后释放对应资源，整笔请求就绪后送回原请求所属子分区。被读取的路不会被淘汰。
- **缺失与替换**。优先选空闲路，否则按策略选择无读者且未预留的路。若 MSHR 或路不可用则保持队首等待。预留时旧标签失效，取回全部 64 B 后端单元，跨越 4 KiB 页时分别查找映射。EventLab 的读合并、Bank 缓存、Sense、链路和地址交织继续生效。未设置额外固定 HBF 延迟。
- **填充**。整行到齐后在 MSHR 等待进入有界填充队列。在并发额度内写入 HBM，HBM Tag 模式还需等待 Tag 更新。最后一个事务完成才发布有效行。forward 模式在整行到齐时先响应，填充期间的后续同块请求也能合并。reread 模式发布后为每笔等待请求生成 HBM 重读。两者都要实际发送填充写入。没有脏块和写回流量。
- **物理仲裁**。每分区每 DRAM tick 最多向既有延迟队列接收一笔物理请求，普通请求与缓存请求轮换优先，优先侧阻塞时允许另一侧前进。共用 DRAM 的 credit、时延队列、调度器、bank 和返回队列。缓存事务按目标分区注入，不经过 SM 或 L1/L2。只有实际 DRAM 事务借用相应 credit，避免待填充请求占住完成自身所需的 credit。内部事务无 SM 所有者，只计入物理统计。仅支持详细 DRAM 模式。
- **生命周期**。无效 → 预留并取数 → 等待填充 → 写入数据及可选元数据 → 有效 → 被替换或清空。末尾的 GPU 执行时间与异步写入排空时间分别计量。串行 kernel 回放会在报告完成 UID 前排空。Cache::clear() 要求当前已排空。kernel_boundary() 默认保留所有行，清空模式在报告上个 kernel 完成时清空。每个独立运行使用新进程，初态为空。

## 参数和容量

对常规上游启动命令设置 HBF_HBM_CACHE_CONFIG 指向配置文件即可启用。HBF_HBM_CACHE_TRACE 指定额外逐请求 CSV。封装的 replay.sh 会清理继承的实验变量并从位置参数选择 native、bypass 或 INI 路径。以下示例使用新的输出路径。

```bash
s="$PWD/shared-replay-20261126/short"
bash "$exp/replay.sh" "$HBM_BUILD/sim" "$s/original.config" \
    "$s/trace-two/kernelslist.g" "$s/backend.ini" "$s/image-pages.txt" \
    "$exp/config/default.ini" "$parent/example"
```

比例在 [0,1] 内，最多 9 位小数。无配置文件或省略比例时为 0。[默认启用示例](config/default.ini) 为 25%，[Qwen 配置](config/qwen.ini) 仅把行大小改为 128 B。配置采用每行一个键值，支持 # 行尾注释。未知键、重复键和非法值直接报错。

| 键 | 默认值 | 单位和范围 |
| --- | --- | --- |
| total_bytes | 85899345920 | 物理总容量，正整数 B，32 B 对齐 |
| hbm_cache_ratio | 0 | 缓存区域占总容量比例，含 HBM Tag 和对齐损失 |
| line | 4096 | 128 到 65536 B 的 2 的幂 |
| ways | 8 | 1 到 65536，至少容纳一个完整组 |
| replacement | lru | lru、fifo、random |
| mapping | modulo | modulo 或 xor |
| seed | 1 | 64 位无符号随机种子 |
| tag | sram | sram 或 hbm |
| tag_cycles | 2 | 0 到 4294967295 个 DRAM tick |
| tags_per_cycle | 8 | 每 tick 最多查询及解析数，正整数 |
| mshrs | 256 | 未发布块数上限，正整数 |
| concurrent_fills | 32 | 并发填充块数，正整数 |
| fill_queue | 64 | 等待填充的块数，正整数 |
| request_queue | 512 | 未完成 Tag 解析的需求数，正整数 |
| bytes_per_cycle | 1024 | HBM 端每 tick 的字节上限，32 B 的正整数倍 |
| miss | forward | forward 或 reread |
| clear_each_kernel | 0 | 0 保留，1 自动清空 |

控制器在 HBF 端每 tick 可发起 min(bytes_per_cycle / 32, 1024) 个 64 B 读描述符，物理链路服务由后端决定。GPU 桥还受原有最大在途数约束。缓存与后端粒度相互独立。后端固定 64 B 读单元和 4096 B 页，地址交织由设备 INI 的 interleave_bytes 控制。

容量按下列公式取整。设总量为 T，比例为 p，行大小为 L，路数为 W。HBM Tag 每条预留 16 B 供标签、状态和替换信息，SRAM 使用同样的逐条计费假设。

```text
缓存区域 R = floor(T × p)
普通容量 O = T - R
HBM 每组元数据 M = ceil(16 × W / 32) × 32，SRAM 模式 M = 0
组数 S = floor(floor(R / 32) × 32 / (L × W + M))
有效数据 D = S × L × W
对齐损失 P = R - D - S × M
数据区 [O + P, O + P + D)
HBM Tag 区 [O + P + D, T)
SRAM 元数据 = S × W × 16
```

块号 b 为 HBF 相对字节地址整除 L。modulo 使用 b % S，xor 使用 (b XOR floor(b / S)) % S。运行中只为访问过的组建立宿主数据结构，容量统计按全部可用组计算。0% 完全旁路。100% 仅在普通显存需求为零时通过。

回放前 capacity.py 解析 trace v5 的地址模式 0、1、2，按 4 KiB 页面去重。ALLOCATION_LOG 可指向完整的普通显存分配记录，格式为下列 JSON 数组，begin 和 end 是同一时间轴上左闭右开的生命周期。优先使用分配峰值，并核对已知页面。其次可通过 ORDINARY_BYTES 声明容量，最低为已观察到的普通页占用。两者均缺失时只报告该 trace 的访问页范围。每项容量报告见 capacity.json，容量超限时输出来源、需求、可用量和可算出的最大占比。运行时另检查到达 DRAM 的普通页数。

```json
[{"address": 4096, "bytes": 8192, "begin": 0, "end": 10}]
```

真实分配记录需要与选定回放匹配。Trace 足迹不含未访问分配。分时复用和虚拟别名可能影响去重页数，动态运行检查保守地累计已见页。CUDA 虚拟地址仍按原有 Accel-Sim 映射参与时序，容量按普通页和保留的数据槽分开计费。模型不执行 OS 页表分配或真实数据复制。

## 实验设计和统计口径

微基准从现有 NVBit 轨迹派生，保留寄存器依赖。只读实验删除结果写并修正每个 warp 的指令计数，使 100% 可测。Bank 冲突组按 1024 页间距选择通道 0 的相同 Bank，初始化清单包含稀疏映射所需的中间页。偏移每次增加 128 B。组冲突组改用页内相同偏移。并发实验把访问分散到不同通道。混合对照在消费点插入依赖的普通读取，单独统计普通流量。每组的 origin.json 保存源和派生轨迹摘要。容量测试的 32 KiB、其他扫描的 64 MiB 都是合成参数，不能推断量产设备的容量。

Qwen 根据采集归档的 run.json 和校验清单选择 5548、5563、7979、7993 四个读取权重的 GEMM。前两个的原网格为 32×1×3，后两个为 64×1×1。两个 split-K 归约算子不参与权重访问对照。7979 复用已映射的轨迹，其他三项复用仓库 GPT-2 映射脚本和各自的权重分配记录。1 和 4 CTA 使用相同前缀的独立派生轨迹。完整回放不裁剪。每档均对比原生、HBF 和缓存，7979 在完整 HBF 和缓存进程内各重复一次。

| 统计 | 口径 |
| --- | --- |
| accesses、hits、misses、merged | GPU 请求数。accesses = hits + misses + merged。命中率为 hits / accesses |
| fills、evictions | 完整发布块数、预留时替换的有效块数 |
| tag_lookups | 启动查询次数。tag_read_bytes、tag_write_bytes 只计实际 HBM 事务 |
| demand_bytes、hbf_bytes、media_bytes | GPU 原始需求、缓存取数提交量、EventLab 后端实际读量。读取放大为后端读量除以 GPU 需求 |
| ordinary_reads、ordinary_writes | 原生 DRAM 普通访问字节数。hit_bytes、reread_bytes、fill_bytes 单列 |
| HBM 利用率 | 物理读写字节除以模拟时间和峰值。Qwen 为 40 × 16 B × 2 × 1.512 GHz |
| HBF 利用率 | 后端读取字节除以模拟时间和 16 × 188 GB/s，表示相对配置链路的平均载荷 |
| mshr_sum、fill_queue_sum | 每 tick 采样累加，除以 ticks 得到平均占用。队列在本轮取出前采样 |
| mshr_stalls、way_stalls、fill_stalls | MSHR 无空间、路被占用、已就绪块无法进入填充队列的阻塞 tick |
| port_stalls、bandwidth_stalls | 端口拒绝、预算不足的次数，两个方向可在同一 tick 计数 |
| eventlab.csv | 按请求 ID 验证 INGRESS、COMPLETED、RETURNED 的地址、来源和单调时间。时间单位为模拟 ps |
| cache.csv | 每笔的 HBF 相对地址、命中标志、进入和就绪时刻。未命中统计包含合并等待 |
| 平均与分位数 | 就绪时刻减进入时刻。P50、P95、P99 使用最近秩。返回均值另计回传排队 |
| 执行与排空 | HBM_KERNEL 记录零起始的最后执行周期，执行长度加 1。gpu_sim_cycle 含排空。last_fill、last_reply 为进程累计 DRAM tick |
| 性能比 | 无缓存 HBF 周期 / 缓存周期。相对原生开销为缓存周期 / 原生周期。GPU 时间为周期除以 1410 MHz |
| 墙钟 | 运行器计时含启动和容量检查，同一进程的两次回放共享该值。模拟器自报耗时单列，单位秒 |

## 已知边界和扩展

模型以符号内容校验读取，未模拟字节级数据和软件一致性协议。元数据大小、标签流水线与带宽是架构假设。当前路径要求完整 DRAM 模式和 EventLab 后端，禁止使用 TokenSim 替代。跨 kernel 实验使用单并发 kernel。Management::hint 和 Management::write 为软件放置、混合管理和写策略预留接口，当前显式拒绝调用。扩展写回时仍需定义脏状态、替换期间读写冲突、持久化和错误传播。

### 长回放和诊断

在输出的 workload 目录下找到对应的输入摘要子目录，其中 inputs 含 selection.json，jobs 下每次实验都有 command.json、driver.log、monitor.jsonl 和 run/。可用下面的只读命令检查进度。

```bash
python3 "$exp/progress.py" "$inputs" "$jobs"
```

ETA 采用已返回数量和经过时间估算，假设每次启动每个权重 sector 仅被访问一次。它不能代替完整回放。查看运行器进程或会话确认实际存活状态。进度行中的 verified 代表单项回放退出且统计校验成功，最终以逐请求审计及 status.json 为准。

若已有使用相同驱动生成的独立回放归档，可同时指定 HBM_WORKLOAD_ARCHIVE 指向 jobs 目录，HBM_QWEN_INPUTS 指向配套 inputs。归档需要在实验启动前保存 runtime.sha256，包含 accel-sim.out 和 release/libcudart.so 两项。导入时针对每组确认真实二进制、动态库、输入及结果摘要，重新解析统计并逐请求审计。不接受未完成或混用版本的结果。此模式只适用于没有额外容量声明及优化开关的默认实验。

历史的 stdout 和 stderr 共用文件时，EVENTLAB_HISTORY_RETIRED 可能截断一行。解析只移除完整且匹配预期格式的诊断串，保留原始文件。recheck.py 只适用于已正常退出、因这条诊断打断 HBM_CACHE 行而报告缺失 replies 的特定故障。它要求原失败报告、原实验目录及同规模对照，重新校验请求和流量，记录来源和可用墙钟下界，不替换原始日志。
