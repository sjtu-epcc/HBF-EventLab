# 配置分类、带宽预算和观测

## 在运行前检查配置

```sh
hbf_eventlab_cli --list-config --kind policy
hbf_eventlab_cli --list-config --kind microarchitecture --config configs/functional.ini
hbf_eventlab_cli --bandwidth --set device.ucie_speed_grade=3
hbf_eventlab_cli --bandwidth --set device.ucie_speed_grade=3 --set execution.ucie.accounting=effective_payload
```

两个查询都经过正常的 INI、覆盖与校验流程，无需 workload，不创建模拟器，也不写配置中指定的输出文件。各行给出字段类别、当前解析值及 R2 参考输入值。默认 `auto` 或空路由在解析后可变为具体数值。目录包含未启用模式的字段，生效条件见[参数表](parameters.md)。

| --kind | 选择含义 | 示例 |
|---|---|---|
| parameter | 数量、时延、速率、门槛 | Core Data 每线带宽 |
| policy | 调度、分配、保序及恢复规则 | Core Data 调度器 |
| microarchitecture | 结构、资源组织、时序与计费模型 | 共享数据线 |
| workload | 输入基址、故障与注入场景 | ECC 故障脚本 |
| runtime | 运行保护 | 最大事件数 |
| output | 导出与测量 | 统计窗口 |

每个字段有一个主要用途标签。规范依据的分类独立维护在[设计决策](design_decisions.md)。C++ 调用 `configuration_catalog(resolved)`、`bandwidth_limits(resolved)`、`write_bandwidth_report(out,resolved)`。有效 INI 用只读注释保存分类和名义带宽，加载时重新计算。

## 速率与序列化

[OCP HBF v0.7.0](https://www.opencompute.org/documents/ocp-hbf-architecture-specification-v0-7-0-final-pdf/) §5.1.2 给出每模块 48、94、188 GB/s 的系统吞吐。§4.2 Table 2 的 SG3 预算使用 256 GB/s × 75% × 16 = 3072 GB/s。这里沿用 §5.1.2 的档位，16 模块合计 3008 GB/s。两套效率不叠乘。当前没有逐 Flit 打包、填充或链路重传模型。

| execution.ucie.accounting | 含数据的传输 | 无数据的请求、确认或错误响应 |
|---|---|---|
| legacy_additive（显式 INI 省略时） | 数据量加该方向的控制服务当量 | 控制服务当量 |
| effective_payload | 仅数据量，档位已预算协议成本 | 控制服务当量 |

旧配置中的 16 B 是额外服务假设。把它解释为已包含在系统吞吐中的同一协议开销会重复扣减。以有效吞吐为基准的新对照建议显式选择 effective_payload。两个方向各自占用，序列化时间为 ceil(服务字节 × 1000 / 档位 GB/s) ps，固定传播延迟不占线。SG3 单模块读请求为 86 ps，64 B 正常返回分别为 426、341 ps。

## 理论上限

所有速率按十进制 GB/s。每通道速率乘 Host Channel 数得到设备合计。unbounded 表示该项没有有限的序列化约束，固定延迟、排队和其他资源仍可能限制性能。

流读假定各通道均衡、无故障、每 4 KiB 只 Sense 一次，整页由 64 个 64 B 请求消费。取以下资源的等效载荷速率最小值。相同最小值只显示一项，其他约束可从明细读取。

- 请求方向以每次控制请求对应 64 B 计，返回方向以 64 B 载荷计。写请求和确认根据 Host 写模式另列，不参与流读取最小值。
- Sense 使用 Bank 数 × 4096 B / 名义 tR。变异开启时仍取中心值。Program 单列，不计擦除、组装和读写混合干扰。
- Core 与 TSV 只计算有 Die 路由的线和组。每页数据只传输一次，分组后的上限替代独立线的预算。共线时每页将 Sense 命令占用和数据占用相加。命令与数据独立时允许重叠。
- ECC 按可达池数 × 引擎数 × 4096 B / 启动间隔。SRAM 按端口数和每次量化服务时长计算。forward 每页一次 Fill 加 63 次读取，readback 为 64 次。共享端口合计两种工作量。
- MOCS 诊断为每通道流读上限 × 名义 tR / 64 B，单位换算后表示假设命令生命周期等于 tR 时的平均在途量。实际应使用命令接受到响应交付的测量值。预算不保证可达，未求解队列、时钟、有限缓冲、Bank 延迟释放、访问分布和依赖关系。

## 实际带宽

```sh
hbf_eventlab_cli examples/workloads/normal.txt --stats-json run.json --set output.bandwidth_begin_ps=1000000 --set output.bandwidth_end_ps=2000000
```

`summary.bandwidth` 覆盖起点 0 至模拟停止时刻，含初始化和排空。指定窗口后另有 `summary.bandwidth_window`。字节按完成时刻落入 (begin,end] 归属，相邻区间可加。end 截至实际停止，尚未到达 begin 时窗口为 null。零时长保留空速率表，分母为零的放大比为 null。区间内可能完成此前发出的请求。跨窗口比较时应保留原始计数与测量边界。

| bytes 和 GBps 的键 | 计量边界 |
|---|---|
| host_read、host_write | 成功的 Global 完成，按父请求全长一次计入 |
| ucie_read_payload、ucie_write_payload | 携带数据的读响应交付、写请求 RX 到达，包含实际重发 |
| sense、program | SenseFinish 与 Program 介质操作完成，每次 4096 B，含错误尝试 |
| core_data、program_data | 整页读传输完成、建模的 Program 数据到达 |
| tsv_data | grouped 下数据线序列化结束，含读与写，和 Core 的对应字节重叠 |
| ecc_decode | EccFinish，每次解码包括失败与重试。无故障 ideal 路径跳过解码 |
| sram_read、sram_fill | 实际端口区段结束。ideal 无端口记录，forward 首片可省一次端口读 |

GB/s = bytes × 1000 / duration_ps。不同层的字节不能相加。sense_per_host_read 是介质页读取字节 / 成功 Host 读字节。sense_per_unique_page 是 Sense 次数 / 区间内实际感测的不同物理页数，仅按物理地址去重，不区分内容代次。完整权重覆盖已知时才可用唯一权重字节作另一种分母。

`busy_fraction` 对 Bank 操作、TSV 线和 SRAM 端口的占用区间与测量区间求交，除以配置资源总数和时长。Bank 包括介质开始到释放间的下游保持。独立 TSV 命令线和数据线分列，共线合并。`rate_over_peak` 为完成速率 / 对应资源名义上限，短窗口可超过 1。测量按模拟时间，不按程序墙钟时间。

C++ 可对完整历史多次调用 `collector.bandwidth(begin,end,&resolved)`，调用方负责传入本次运行配置与已观察的时间范围。省略配置仍可得字节和速率。在线增量场景的 JSONL 事件格式保持不变，完整统计器会保留历史，不应直接用于无限输入。

### GPU 与应用层

[桥接统计脚本](../experiments/simulated_gpu/bandwidth.py) 按已有 lifecycle CSV 的 RETURNED 事件累计 GPU 读写字节，支持显式传入同区间应用有效字节。使用桥接时间轴上的起止 ps，排除权重初始化。以下为示例参数。

```sh
python experiments/simulated_gpu/bandwidth.py bridge.csv --begin-ps 0 --end-ps 7000000000 --useful-bytes 33554432
```

脚本假定输入为完整、无重复的单次桥接日志。不会从 MSHR 合并后的 Host 数据量推断应用有效字节，也不会自动判断是否排空。

## 验证

`ctest -R bandwidth_cli --output-on-failure` 运行[端到端测试](../tests/bandwidth_cli.py)。SG3 单通道预写后对同一地址发 1024 与 2048 次读，用两次传输量之差除以模拟时长之差。旧、新模式分别为 150.235 与 187.683 GB/s。另用三页写入两槽后回读第一页验证内部通路，检查共线与分线、区间可加性、配置回读和事件重现。以上为模型一致性验证，不代表实物测量。
