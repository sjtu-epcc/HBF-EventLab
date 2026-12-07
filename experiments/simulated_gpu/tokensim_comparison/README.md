# Qwen GPU 回放中的 TokenSim 简化 HBF 延迟对照

## 模型

本实验采用论文使用的 TokenSim HBF 媒体延迟模型。论文第五章给出
服务层的收益分解，单笔 I/O 的计算以 TokenSim `hbf` 分支的实现为准。
参考版本固定为 `ca65c0c7e4a4fe32e61b91f121303ccbb1ff585c`。
[论文](https://arxiv.org/html/2608.11668) ·
[TokenSim HBF 后端](https://github.com/pku-lemonade/TokenSim/blob/ca65c0c7e4a4fe32e61b91f121303ccbb1ff585c/examples/storage/hbf/tokensim_hbf/backend.py)

单笔非空 I/O 服务时间为固定读写延迟加上字节数除以有效带宽。自动模式下，
4 KiB 及以下取小请求带宽，10 MiB 及以上取顺序带宽，两者之间按请求大小
的对数插值。显式随机和顺序模式直接取相应带宽。原实现的默认固定读写延迟
分别为 12 µs 和 120 µs，默认顺序带宽为 128 GiB/s，小请求为顺序带宽的 80%。
C++ 实现将服务时间向上取整到皮秒。闭环实验默认把 TokenSim 的固定读延迟对齐
为 EventLab INI 中的 `sense_ps`（本包为 15 µs），也可用
`--tokensim-read-ps 12000000` 复现原始固定读延迟，其他带宽参数可显式覆盖。

## 对照设置

两个模型用同一 Accel-Sim 二进制、A100 GPU 配置、原始 GPU trace、HBF 地址
范围和 8,192 页图像清单。详细组沿用原有页到 Bank 的映射。简化组在同一个
GPU–HBF 桥接口，对每个到达的 32 B 读 sector 独立计算服务时间。这个适配将
TokenSim 的字节公式应用于 GPU sector，保留 GPU 侧路由、桥容量、请求所有权
和返回仲裁。详细组还模拟内部合并、页缓存、NAND Bank 调度和链路串行化。
简化组把图像清单视为已可读，每个 sector 一次分析服务，无页缓存、Bank 状态
或额外共享带宽队列。写入、跨页访问和未初始化页读取会在简化闭环报错。
分析公式本身支持读写，Qwen 权重 trace 的对比只覆盖读路径。

这是一组模型对照，应用粒度是 GPU 读 sector。论文的服务层输入则是 KV 对象保存
与恢复。对比以 GPU 模拟周期、相对预测值和详细组的 NAND sense 为主，不能据此
评价论文的服务端端到端结果，也不能把两组差异全部归因于某一个内部机制。

## 运行

用独立的上游 checkout 按 [GPU 集成说明](../../../integrations/simulated_gpu/README.md)
构建包含本分支桥接代码的 Accel-Sim Release。两组默认都关闭运行时快路径与逐请求追踪。
从本 worktree 根目录运行，`--bundle` 指向原仓库的 trace 包，`--output` 必须是新目录。
先用 1 CTA 验证，正式需要完整 kernel 时使用 64 CTA。

```bash
source "$SIM_ROOT/gpu-simulator/setup_environment.sh" release
python3 -B -m experiments.simulated_gpu.tokensim_comparison.run \
  --accel-sim "$SIM_ROOT/gpu-simulator/bin/release/accel-sim.out" \
  --bundle /home/zqmei/HBF-EventLab/shared-replay-20261126 \
  --ctas 1 4 16 32 64 --cpu 2 --output out/tokensim-comparison
```

`runs.csv` 在每个进程通过检查后保存 GPU 周期、墙钟、峰值 RSS、指令、
sector 和模型特有的计数。`comparison.csv` 在每个 CTA 档位的两组都完成后记录
周期比。所有组均核对 GPU 指令数、HBF sector 收发一致和结束排空。
`metadata.json` 保存 trace、配置与二进制的 SHA-256 以及简化模型参数。
原始进程日志和计时保存在各档位的模型子目录。
