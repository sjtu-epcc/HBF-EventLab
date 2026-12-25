# 真实 GPU 实验

设计、测量方法及局限见 [实验设计](docs/experiment_design.md)、[方法](docs/methodology.md)、[限制](docs/limitations.md)。另见 [结果](docs/results.md) 与 [验收](ACCEPTANCE.md)。

从仓库根目录进入当前分支。环境按 [平台快速入门](../../integrations/real_gpu/docs/online/quickstart.md) 创建，使用 Linux、SM89、CUDA 13.2、Python 3.12、NumPy 2.2.6、gguf 0.19.0、matplotlib 和 nvidia-ml-py。新机器需按该文档构建 native 和 gpu，提供 RUNROOT 下的 build-info/identity.json、Qwen3-0.6B-F16.gguf 及动态库路径。仅支持单卡，不能关闭 Python 断言。运行前确保 GPU 空闲。

```bash
source ~/HBF-EventLab-real-gpu/env.sh
lab=experiments/real_gpu/run.py
python3 "$lab" check
python3 "$lab" smoke
D="$RUNROOT/experiments/ada-$(date +%Y%m%d-%H%M%S)"
python3 "$lab" all --out "$D"
python3 "$lab" verify --out "$D"
python3 "$lab" plot --out "$D"
```

单项可在同一 D 分次完成。correctness 和 tokensim 共享 E1 及模型采集。先做子集时，完整验收需等其余点完成。

```bash
python3 "$lab" correctness --out "$D" --sense-us 15
python3 "$lab" overhead --out "$D" --ctas 1 4
python3 "$lab" tokensim --out "$D"
python3 "$lab" overhead --out "$D"
python3 "$lab" verify --out "$D"
```

不带 --out 时默认读取或续跑本机正式目录 ~/HBF-EventLab-real-gpu/experiments/ada-1222-01。smoke 默认新建独立目录，不能用于正式验收。每项保留 try-*，只有成功检查后才写 done.json。相同目录串行续跑会跳过已完成点，输入或构建改变请换目录。不要并行启动多个采集进程。非零退出需检查相应 console.log、status.json 或 failure.json，失败尝试不会被覆盖。

verify-* 目录保存完整验收报告、CSV 和 PDF/PNG。plot-* 仅从原始数据重新分析绘图。首轮完整核验保存 sealed.json，后续核验检查原始文件哈希。CSV 的 rep 为正式重复编号，summary 无后缀数值列是中位数。warm-up 原始记录保留在编号 0。模型原始数据约 4 GiB，其他证据与重建另需空间。

## 结果索引

| 原始记录前缀 | 维度顺序 | 汇总 CSV |
|---|---|---|
| cal | 独立迭代数、重复编号 | latency 中的 compute_ps |
| e1 | 迭代数、额外 sense 微秒、是否串行、重复编号 | latency |
| e2 | CTA、组别、重复编号 | overhead |
| b | 请求窗口、重复编号 | patterns |
| c | Bank 数、重复编号 | patterns |
| model | 绝对 sense 微秒、重复编号 | model |

`service.csv` 是原 TokenSim 函数按实际读粒度的返回值。完整数据的 `target_ps`、`hbf_ps`、`token_ps` 均为目标时钟；`core_ms`、`process_ms` 则为主机实测运行成本。计数、字节与各时间域的详细定义见方法说明。每次成功输出 12 套同名 PDF 和 320 dpi PNG，线图展示中位数，误差棒为四分位区间。中间原始数据使用绝对路径绑定本次构建，不要移动已封存的运行目录。复制实验时使用新的路径和 Run ID。

可单独执行无 GPU 的分析测试。

```bash
python3 -B experiments/real_gpu/test_analysis.py
```

推荐阅读顺序为 [结果](docs/results.md)、[验收记录](ACCEPTANCE.md) 和 [方法](docs/methodology.md)。不得由本文的前向时间推算服务排队延迟。

每次成功的 `verify` 还提供 `paper.zip`，含图、分析 CSV、机器验收结果和 Markdown 说明，供查阅。原始事件、构建程序和大模型不在压缩包内。原始报告目录中的 `probe.sass` 可用于检查 release/acquire、权重加载及 IMAD 依赖链。自动测试还覆盖非法提前消费、失败进程及不完整重复。
