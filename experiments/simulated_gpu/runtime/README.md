# 模拟器运行速度与内存开销

本实验在 Linux 上测量运行模拟器的 CPU 主机开销。后端和闭环使用 Release 构建，
分别记录每秒完成的 Host 读请求数、每秒模拟的 GPU 核心周期、进程墙钟时间和峰值 RSS。
记录实际测量值，无性能通过阈值。

## 实验 4A　独立后端吞吐与峰值内存

4A 用合成读负载测 HBF-EventLab 进程开销。验收看读请求是否全部完成、固定工作集
下各档的 Req/s 和峰值 RSS。运行只需要 Release 版后端基准程序。

```bash
exp=experiments/simulated_gpu/runtime
cmake -S . -B build-runtime -DCMAKE_BUILD_TYPE=Release
cmake --build build-runtime --target hbf_eventlab_runtime_bench --parallel
python3 -B -m experiments.simulated_gpu.runtime.backend.run \
  --backend build-runtime/hbf_eventlab_runtime_bench --output out/runtime-4a --cpu 2
python3 -B -m experiments.simulated_gpu.runtime.backend.plot out/runtime-4a out/runtime-4a/figures
```

## 实验 4B　Qwen 闭环规模与版本对比

4B 测 Accel-Sim 闭环随 CTA 数变化的运行成本。每档核对指令数、HBF sector 数
和排空状态，再比较模拟周期、宿主机墙钟和 Cycles/s。相同的 CTA 档位也用于
新版与旧版对照。主图只展示 Qwen 的 1、4、16、32、64 CTA。

```bash
exp=experiments/simulated_gpu/runtime
source "$SIM_ROOT/gpu-simulator/setup_environment.sh" release
python3 -B -m experiments.simulated_gpu.runtime.qwen.run --qwen-ctas 1 4 16 32 64 \
  --accel-sim "$SIM_ROOT/gpu-simulator/bin/release/accel-sim.out" \
  --bundle shared-replay-20261126 --output out/runtime-4b --cpu 2
```

代码分别在 [backend/](backend/) 和 [qwen/](qwen/)。两项实验可以独立运行和验收。正式图表文件名按任务区分。

| 图表 | 内容 |
| --- | --- |
| `eventlab_backend_scaling.pdf` | 4A 独立后端 Req/s 和峰值 RSS |
| `qwen_cta_scaling.pdf` | 4B 单一版本的五档 Qwen HBM/HBF 闭环结果 |
| `qwen_cta_version_comparison.pdf` | 4B 两个构建版本的五档 Qwen 闭环结果 |

三个图均有同名 PNG。4B 单一版本图和对比图另有同名汇总 CSV。

## 计量口径

| 模式 | 工作负载 | 计量 |
| --- | --- | --- |
| 单跑 EventLab | 固定 1,024 个常驻页，用正常 Host 写路径初始化，再顺序读取 1、4、16、64 遍 | 一个请求为 4 KiB 的 Host Global read。Req/s 为完成读请求数除以读阶段墙钟时间。RSS 和进程墙钟覆盖初始化、读取和退出 |
| Accel-Sim 闭环 | 实验 2 的串行和并行 trace，均为默认计算量、零附加延迟 | 模拟核心周期除以进程完整墙钟时间，包含加载 trace、HBF 页预装、回放和退出 |
| Accel-Sim Qwen 子集 | Qwen3-8B decode `o_proj` kernel 7979 的 CTA (0,0,0)，保留其原始 warp 指令和映射地址 | 同一份子集分别在原生 HBM 和 EventLab HBF 跑。HBF 保留 8,192 页的原始符号预装。该测点覆盖一个 CTA |

后端读阶段计时由现有 `hbf_eventlab_runtime_bench` 的单调时钟获得。Host 统计
另外报告拆分后的响应数，汇总表的 Req/s 分母使用读阶段时间。保持工作集和
设备几何不变，通过读遍数调整请求规模。每次运行使用新进程，主机 CPU affinity
可通过 `--cpu` 固定。GNU time 的 `%e` 和 `%M` 分别提供秒和 KiB。
默认后端和两组微基准各运行三次，报告中位数与极差。Qwen CTA 默认各运行一次，
汇总保存原始样本数。独立后端图和小规模闭环图使用从零起算的柱状图，柱高为中位数，误差线
覆盖最小值到最大值。闭环图按工作负载并排展示 HBM 和 HBF。

闭环的两个模式使用同一 A100 GPU 配置。脚本清理继承的 HBF 环境，关闭逐事件
追踪、逐 warp 观测和运行时 profiling，仅保留模拟器汇总日志。每对回放核对
GPU 指令数，EventLab 组要求 HBF 请求进入、完成、返回数一致，且结束排空。
每秒模拟周期数是宿主机的运行效率，模拟周期数则是工作负载在模型上的耗时。
比较两种模式时需同时看模拟周期和墙钟时间。

## 复现历史联合采样

先按 [模拟 GPU 集成说明](../../../integrations/simulated_gpu/README.md) 构建
Accel-Sim Release。从仓库根目录运行，准备 Python 3.10+、GNU time、util-linux
和已完成的 [延迟实验采集](../latency_validation/README.md)。绘图使用项目
`plots` 可选依赖。

```bash
cmake -S . -B build-runtime -DCMAKE_BUILD_TYPE=Release
cmake --build build-runtime --target hbf_eventlab_runtime_bench --parallel
source "$SIM_ROOT/gpu-simulator/setup_environment.sh" release

experiment=experiments/simulated_gpu/runtime
python3 -B "$experiment/run.py" \
  --backend build-runtime/hbf_eventlab_runtime_bench \
  --accel-sim "$SIM_ROOT/gpu-simulator/bin/release/accel-sim.out" \
  --bundle shared-replay-20261126 \
  --latency-captures experiments/simulated_gpu/latency_validation/results \
  --output out/runtime --cpu 2
python3 -B "$experiment/plot.py" out/runtime out/runtime/figures
```

`--cpu` 应使用当前进程可调度的 CPU 编号，也可省略。输出目录必须尚不存在。
实测用的配置、采样进程命令、计时和压缩日志保存在结果目录。

| 文件 | 内容 |
| --- | --- |
| `backend.csv`、`backend_summary.csv` | 逐次后端测量、按请求规模汇总 |
| `closed_loop.csv`、`closed_loop_summary.csv` | 逐次闭环测量、按工作负载和 HBM/HBF 模式汇总 |
| `metadata.json` | 环境、CPU affinity、输入和可执行文件 SHA-256 |
| `gpu.config`、`backend.ini`、`qwen_cta_trace/` | 运行使用的配置与截出的 Qwen CTA |
| 每次运行的 `command.json`、`time.txt`、`run.log.gz` | 执行参数、GNU time 原始记录和模拟器日志 |

## 扩展 Qwen CTA 规模与比较构建版本

`run.py --qwen-ctas 1 4 16 32 64` 只跑 Qwen。小于 64 的档位截取原始
kernel 的前 N 个 CTA，保留各 CTA 的指令、地址和完整的 8,192 页 HBF 预装。
64 CTA 档位直接使用原始轨迹。每档顺序运行 HBM 和 HBF，核对 CTA 对应的指令量、
HBF sector 数和排空状态。计时仍使用完整进程墙钟，因此各档都包含固定启动成本，
HBF 档还包含固定的页预装工作。此实验是同一 Qwen kernel 的前缀规模扫描。

在上面的回放命令中，使用两个独立构建的 `--accel-sim` 路径，分别指定新的
`--output` 目录和相同的 `--qwen-ctas`、`--cpu`。为避免同时测量带来的 CPU
争用，顺序运行两个构建。下例假定将完整五档的旧版和新版结果分别输出到
`results_qwen_scaling_baseline` 和 `results_qwen_scaling_candidate`。
模拟周期发生变化时，应与墙钟变化一起解释。

旧版五档齐全后，将同一版本的五档结果汇总为一张图。

```bash
exp=experiments/simulated_gpu/runtime
python3 -B -m experiments.simulated_gpu.runtime.qwen.plot \
  --baseline "$exp/results_qwen_scaling_baseline" \
  --output "$exp/results_qwen_scaling_figures"
```

两个版本的数据齐全后运行以下命令。它核对 GPU 配置、后端 INI、原始 trace、
CPU affinity 和 CTA 档位，并输出墙钟时间、Cycles/s 图及包含周期数、峰值 RSS
和墙钟加速比的 CSV。

```bash
exp=experiments/simulated_gpu/runtime
python3 -B -m experiments.simulated_gpu.runtime.qwen.plot \
  --baseline "$exp/results_qwen_scaling_baseline" \
  --candidate "$exp/results_qwen_scaling_candidate" \
  --output "$exp/results_qwen_scaling_comparison"
```

### 构建新版并启用快路径

为新版使用独立的上游 checkout 和独立的 CMake 输出目录。构建脚本会给上游
checkout 打补丁并在其中写出 `gpu-simulator/bin/release/accel-sim.out`。
仅更换 CMake 输出目录无法保留原 checkout 中的旧版二进制。

配置 `HBF_BUILD_SM_WAIT=1` 构建 SM 等待快路径。4B 的 `--icnt-reuse 2`
开启互连请求仲裁复用，`--sm-wait-reuse` 开启 SM 等待快路径。若需测试
backpressure 和 depbar 快路径，构建时使用 `HBF_BUILD_DEPBAR_FAST=1`，
运行时传入 `--bp-fast --depbar-fast`。这些运行开关只应用到 HBF 组，
并保存在结果目录的 `metadata.json` 中。省略时，4B 比较的是默认路径。
