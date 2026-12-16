# 结果、回放与中间数据

## 运行前决定保留策略

把下面一节写进启动时使用的同一份 INI。一个批次共用一个选择，缺省保留全部轨迹。

```ini
[output]
keep_replay = true
```

| 选择 | 独立使用源码包 | 正式登记的工作树 |
| --- | --- | --- |
| `true` 或省略 | `keep`，保留全部原始事件和存储台账 | `keep`，全量封存 |
| `false` | `compact`，整批验收成功后自动精简 | `await_approval`，只列清单。提交报告 B、全量核验和逐次获批之前，文件保持原样 |

即使选择 `false`，运行中仍会采集原始事件、执行 CPU 回放和交付核验。精简降低**运行结束后的占用**，运行时仍要留出整批空间。若空间不足，拆成多个小任务，每个任务使用新目录。不要覆盖已有输出或挪动正式记录。

每次执行先做原生对照和各任务的全量数值核对，再逐阶段比较回放事件、端点、通道、字节和资源峰值。完成整批统计后写入 `results.json` 与 `phases.csv`，检查每个候选文件的路径、类型、大小和 SHA-256，再写 `intermediates.json`。选区读失败、资源阻断、文件缺失或任一任务核验失败时不会进入正常精简流程。

只允许移除本次输出目录内的以下文件。

| 路径，`N` 为 0 或 1 | 内容 |
| --- | --- |
| `任务/observed/N/{parents,sectors,sources,device,publication}.u64` | 在线父读、扇区、选源、设备及发布事件 |
| `任务/replay/N/{parents,sectors,sources,device}.u64` | 运行中 CPU 复核生成的四类目标事件 |
| `任务/store.io.tsv`、`任务/store.memory.tsv` | RAM、SSD 的 I/O 明细，另含 RAM 内存台账 |

独立精简会逐件复核身份并写 `cleanup.jsonl`，最后写 `retention.json`。回执中的 `files`、`bytes` 是清单规模，`removed_bytes` 才是已移除字节数。若中途遇到文件变更或中断，保留现场，依据清单、日志和实际文件核对，不把缺少最终回执的输出当作成功。

保留模型输入身份、`gate.fp16`、完整 logits、KV、token、消费者结果、SSD 存储文件、会话、有效配置、统计、回放摘要和清理记录。精简后仍可读取结果和参考值，**无法重新逐条复核原始事件**。正式登记的后续清理由单独的批准记录与保留核验说明，原始回执保持不变。见[登记与核验](registration.md)。

## 如何读结果

以输出根目录为起点。先确认退出码为 0，且整批有完整回执。以 `results.json` 的 `cases[]` 逐项读取，`case_id` 对应任务名，`data_mode` 对应数据来源。原生参考的 `statistics` 为 `null`，原因是 `no_media_session`。

| 文件或字段 | 判读方法 |
| --- | --- |
| `plan.json`、`任务/effective.ini`、`任务/session.json` | 先看模板和覆盖，再查介质读回与控制器设置。核对总 Bank、总缓存和映射 |
| `任务/numerics.json`、`任务/checked.json` | 比较两阶段输入、token、完整输出和 KV 身份。`checked.json` 还记录发布摘要 |
| `results.json` 的 `statistics.read_ps`、`drain_tail_ps` | 两阶段的净目标读时之和、两段排空时间之和。旧 `summary.json` 的 `target_ps` 含排空 |
| `cases[].wall_ns`、`load_ns`、`init_ns`、`sync_ns` | 模型两个测量区间的实际墙钟之和、加载、初始化、其中的同步时间。目标 ps 与实际 ns 分列 |
| `statistics.phases[]`、`phases.csv` | 每个介质任务有预填充与解码两行。累计计数按相邻快照取差，分通道数组按通道 0 至 15 排列 |
| `origin_ps`、`completed_ps`、`elapsed_ps`、`effective_read_GBps` | 从本阶段读起点至最后完成。带宽为 `1000 × requested_read_bytes / elapsed_ps`，单位为十进制 GB/s |
| `issued`、`completed`、`failed`、`mshr_hits`、`issue_stalls`、`input_backpressure` | 控制器的请求、失败、合并和停顿。`max_mshrs`、`max_outstanding` 是会话峰值。`per_channel_mocs_peak` 从阶段内接受事件重新求峰值 |
| `per_channel_reads`、`senses`、`cache_hits`、`cache_hit_rate` | 每通道接受数、感测数、缓存命中数和命中率。此投影每阶段 98,304 个无重叠 64 B 键 |
| `repeated_senses`、`senses_minus_accessed_pages` | 前者按实际感测过的页版本计重复，后者是会话感测次数减唯一访问页数。两者分别保留 |
| `read_amplification`、`external_read_bytes`、`delivered_h2d_bytes` | 介质读放大为 `media_read_bytes / requested_read_bytes`。外部存储实际读取和 H2D 分开列示，预载另见 `preload_store_bytes` |
| `任务/record.json`、`任务/cpu.json`、`statistics.replay_delta_ps` | 选区和程序身份、会话、事件摘要、回放端点。精确回放要求差值为 0 ps |

纯时序要求真实介质事件存在，选区预载存储、外部读取和交付 H2D 均为 0。RAM 与 SSD 预载 6 MiB，两个阶段各交付 6 MiB。外部读取以 4 KiB 本地页为单位，每个 1 KiB 父读在跨通道或本地页时要重新取页。此对齐投影每阶段读取 `6144 × 4096 × max(1, 1024 / 交织字节数)` 字节。4 KiB 交织读 24 MiB，64 B 交织读 384 MiB。I/O 台账按提交、完成、终态逐笔核对，只计一次。

正式实验的 `run.json.media_statistics` 与 `data/media_statistics.json` 使用 `online_projection` 统计入口，由原始记录独立重算并与 `results.json` 对照。拉表直接读 `phases.csv`，按运行 ID、任务名和阶段联合标识样本。

## 对保留的在线结果重新回放

沿用[快速入门](quickstart.md)的运行目录与同一构建。输出必须是独立的新目录。`--job` 填任务名，不能填模板号或 `native`。

```bash
python3 -B scripts/online_read.py replay --run-dir "$RUNROOT/model" \
  --job resident --build "$RUNROOT/gpu" --out "$RUNROOT/target-replay"
```

程序先核对镜像、CPU 程序、源库、会话、原始事件和发布摘要，再重建两阶段的父读、扇区、选源及设备事件。查看 `target-replay/result.json` 中的 `status`、`phases`、`event_files` 和 `replay_delta_ps`。CPU 不重新执行模型或重建 GPU 发布时钟。若想替换参数做探索，用[Host 桥接或选区模拟](host.md)及对应记录格式。
