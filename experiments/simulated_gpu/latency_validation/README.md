# GPU–HBF 延迟验证：微基准采集包

这里提供一个 CUDA 程序中的两个 kernel，以及 `capture.sh`、`prepare_replay.py`
两个脚本。这个目录可以单独复制到采集机，不需要在那里安装 EventLab 后端。

## 到底采集什么、回放什么

**采集**：真实 GPU 执行我们写的两个小程序，NVBit 记录各 warp 的指令、
源/目的寄存器、访存地址和活动线程掩码。这里的数据数组放在普通 GPU 显存中。
采集区域只包括一个实验 kernel；分配内存、初始化和结果检查在区域之外。

**回放**：把记录交给接入 EventLab 的 Accel-Sim。回放器按照记录中的指令和
寄存器依赖推进执行，把选定的数组读取送到模拟 HBF，重新计算返回时间和 GPU
执行周期。真实 GPU 上各 warp 的执行时间、测得的延迟不会作为回放时序照搬。
此路径是指令轨迹驱动的时序模拟，不重新计算数组里的数值。

```text
latency_bench.cu（两个小程序）
       │ CUDA 编译 + 真实 GPU 上执行 + NVBit 记录
       ▼
原始指令 trace + 数组地址 + 正确性记录
       │ 后处理 + prepare_replay.py（CPU）
       ▼
serial/replay/ 和 parallel/replay/（本采集包的产物）
       │ 后续：同一份 trace，用不同 HBF 返回延迟回放（CPU）
       ▼
模拟 GPU 周期、读返回时间、消费者指令发射时间（本包尚不产生）
```

需要带回的是整个采集输出目录。`traceg.xz` 不是一张真实 GPU 耗时表，也不是
HBF 请求 CSV；它包含回放 GPU 所需的指令流。`image-pages.txt` 是模拟后端的
符号页初始化清单，不是实际数组数值的内存转储。

## 两组程序如何安排

固定一个 CTA、128 个线程，即 4 个 warp，因此它们驻留在同一 SM。

| 内容 | serial | parallel |
|---|---|---|
| warp 0 的读取 | 链式读取，上一笔加载的值决定下一页地址 | 每批 4 条地址独立的加载，随后使用它们的结果 |
| warp 1–3 的计算 | 在 barrier 等读完，再执行整数计算 | 直接执行相同的整数计算，最后在 barrier 汇合 |
| 每页访问 | 32 个线程各读一个 uint32，共 128 B | 相同 |
| 读取页集合、顺序、计算次数、最终结果 | 相同 | 相同 |
| barrier | 每个 warp 一次 | 每个 warp 一次 |

默认读取 16 页，每页间隔 4096 B；每个计算线程执行 8192 次整数迭代。
每页只访问一次，加载使用 `ld.global.cg` 绕过 L1；仍须在回放时核验 L2/HBF
路由和实际后端请求数量。每页涉及 2 个不同的 64 B 后端键，默认共 32 个键；
这不是 512 笔后端读，512 是 16 × 32 个线程的逻辑读取数。

两组的读依赖、同步位置不同，所以总指令数不要求跨组相同。**同一组不同延迟
回放必须使用相同 trace**，比较各自相对基线的时间增量。
parallel 同时引入读请求并行和计算重叠；单凭两组总耗时不能把这两种收益分别
量化。后续需要消费者/warp 时间线；也可以用 `--compute-iters 0` 重新采集一对
无计算控制组，区分两种影响。默认计算量是起点，不保证所有延迟都能隐藏。

## GPU 采集机需要什么

- Linux、NVIDIA 驱动和 GPU。
- CUDA Toolkit，`nvcc` 和 `cuobjdump` 能在 PATH 中找到。项目固定版本推荐
  CUDA 11/12 环境；`nvidia-smi` 上显示的 CUDA Version 不能证明 Toolkit 已安装。
- Bash、Python 3.9+、Git、xz、GNU coreutils（timeout、realpath、sha256sum）。
- 已准备好的 [HBF-Sim 固定版本](https://github.com/jager197/accel-sim-hbf/tree/3415a3171d9312fac6a835bc1aa188f7aab685c0)，
  HEAD 为 `3415a3171d9312fac6a835bc1aa188f7aab685c0`，并编译好它的
  `util/tracer_nvbit/tracer_tool/tracer_tool.so` 和
  `util/tracer_nvbit/tracer_tool/traces-processing/post-traces-processing`。
  此处不要求构建 GPU 模拟器本体。安装采集器可参照该版本的
  [tracer 说明](https://github.com/jager197/accel-sim-hbf/blob/3415a3171d9312fac6a835bc1aa188f7aab685c0/util/tracer_nvbit/README.md)。

优先在原来的 A100 采集环境运行。使用 Ada 时也固定生成 SM80 cubin，不附加
PTX 供驱动另行 JIT；程序和 trace 检查都要求实际 binary version 为 80。
脚本还要求 NVBit 1.7.6 / tracer v5。Ada 与该采集工具、驱动组合是否正常工作，
必须由实际采集和后续回放确认；不要把 89 的 trace 头改成 80。

## 如何运行

先查看本机条件，这两条命令本身不会采集：

```sh
nvcc --version
nvidia-smi
```

把本目录复制到 GPU 机器，进入它。下面两个路径需要替换成那台机器上的实际
位置；第二个必须是尚不存在的新目录。由于上游采集器内部使用 shell 命令，
checkout 和输出路径只能包含英文字母、数字、斜杠、点、下划线和连字符。

```sh
CUDA_VISIBLE_DEVICES=0 bash capture.sh \
  /path/to/accel-sim-hbf \
  /path/to/new-latency-capture
```

脚本顺序执行：编译同一份 SM80 二进制 → 不带 tracer 检查结果 → 带 tracer
采集一个 kernel → 分组后处理 → 验证并映射 HBF 地址。serial 和 parallel
分别在独立进程、目录中运行。编译、原生运行、采集和后处理各自默认限时
600 秒，可通过 `CAPTURE_TIMEOUT_SECONDS` 调整；失败保留文件和日志，
不自动重试或覆盖。

首次测试工具兼容性，可以使用更小的工作量：

```sh
CUDA_VISIBLE_DEVICES=0 bash capture.sh \
  /path/to/accel-sim-hbf \
  /path/to/new-latency-smoke --steps 4 --compute-iters 128
```

这个小规模运行只用于检查工具链。改变读取数或计算量，需要重新采集；之后
仅改变模拟 HBF 延迟，不需要重新采集。脚本不会安装软件、修改外部 checkout
或运行模拟实验。

## 输出及检查

```text
new-latency-capture/
  source/                    本次用到的源码、脚本、说明副本
  latency_bench              两个用例共用的 SM80 可执行文件
  latency_bench.sass         编译后的机器指令，便于人工检查
  compile-command.txt        精确编译命令
  nvcc-version.txt           编译器版本
  settings.txt               GPU 选择、参数、超时设置
  tool-sha256.txt            tracer 和后处理工具校验值
  serial/
    native.json              无插桩运行的正确性和环境记录
    capture.json             采集运行的地址、参数、128 个验证结果
    traces/                  原始及分组后 trace，保留不改
    replay/
      kernelslist.g          后续模拟器的输入入口
      kernel-*.traceg.xz     已将测试数组读取映射到 HBF
      image-pages.txt        初始化的 HBF 页编号
      manifest.json          地址映射、校验值、指令数量、读取 PC/寄存器
  parallel/                  与 serial 同样的结构
  SHA256SUMS                 整个采集包的校验清单
```

每个运行目录还有 `native.log`、`capture.log`、`postprocess.log`、`prepare.log`。
拷贝后可以在输出目录执行 `sha256sum -c SHA256SUMS`。

准备脚本会拒绝错误架构/版本、缺失或多余 kernel、截断的 warp 指令流、错误
的读取页/线程数量、额外的全局读写、局部内存 spill 和丢失的读地址依赖。
serial 检查下一次读的地址寄存器确实依赖上一次读；parallel 检查同批 4 次读
地址独立、结果寄存器不复用且未提前消费。检查依据是 trace 中记录的向量
寄存器数据流；源码同时保留用于复核。检查失败时，部分输出不应作为实验输入。

已经有原始采集时，可在 CPU 机器上单独执行准备步骤：

```sh
python3 prepare_replay.py \
  --capture /path/to/new-latency-capture/serial \
  --output /path/to/new-serial-replay
```

## 后续回放仍需完成的工作

本包完成的是实验输入准备。拿到 trace 后，先在固定 A100 模型和桥接后端下
检查回放结束、请求收发配对、实际 HBF 路由/缓存命中、队列无遗留，再扫描
`execution.ucie.response_fixed_latency_ps`（ps，1 µs = 1,000,000 ps）。
记录基值和附加量，不改变其他设备参数。

需要为具体 load 的返回和消费者指令发射补充观测，才能核验“延迟传递”并展示
其他 warp 的计算确实发生在等待窗口中。现有 SM 汇总日志无法独立证明这件事。
检查延迟扫描时有无信用/返回队列拥塞；只有在其他条件受控时，串行组才应近似
呈现 `额外时间 = 依赖读取步数 × 每步附加延迟`。

以上是模拟链路验证，不能当成真实 A100/Ada 性能校准结果。CPU 自动检查使用
人工构造的格式样例，命令如下；通过这些检查不代表 CUDA 或真实回放已经通过：

```sh
python3 -B -m unittest discover -s . -p 'test_*.py' -v
```
