# 真实 GPU 实验验收记录

## 范围与环境

2026-12-22（Asia/Shanghai），`feat/real-gpu-integration`，提交 `1aa23a6` 上新增未提交的 experiments/real_gpu。正式 Run ID 为 `ada-1222-01`。输入工作树原有未跟踪的 experiments/simulated_gpu/hbm_cache/ 未参与本实验。

RTX 6000 Ada，SM89，驱动 595.112.07，CUDA 13.2.86，GCC 13.3，Python 3.12.3，NumPy 2.2.6，gguf 0.19.0。平台 platform-2026.12.14-rc.1，llama.cpp b3fa6995 加平台补丁。Qwen3-0.6B F16，1,509,347,712 B，SHA-256 为 `74878aba1d10648eae3d6cfef822f8c59ce3217b3808b35fce2dd02d975952a2`。

## 复核入口

从分支根目录执行。表中命令是下列函数的参数，已有记录时仅复核或续跑，另起批次请换 D。

```bash
source ~/HBF-EventLab-real-gpu/env.sh
D="$RUNROOT/experiments/ada-1222-01"
real_gpu_lab() { python3 experiments/real_gpu/run.py "$1" --out "$D"; }
real_gpu_lab check
real_gpu_lab verify
real_gpu_lab plot
python3 -B experiments/real_gpu/test_analysis.py
```

下表 D 表示正式原始目录，V 表示该次 verify 打印的目录。try-* 取同级 done.json 指定的成功尝试。r=0 仅预热。汇总表的每行包含五次正式测量的统计量。机器报告 V/verification.json 与 V/verification.csv 以编号关联，机制解释由 [结果分析](docs/results.md) 补充。对新的 Run ID 请使用新生成的机器报告，下面数值只适用于本批次。

PASS 表示已实测通过，FAIL 表示已执行未通过，BLOCKED 表示外部阻塞，NOT RUN 表示尚未核验，N/A 仅供经确认的不适用项。完整验收命令必须返回 0，任一必要项失败即非零。

|编号|目标|命令|通过标准|实际结果|状态|证据路径|备注|
|---|---|---|---|---|---|---|---|
|ENV-01|设备和依赖|check|单卡空闲，工具可用|SM89，CUDA 13.2.86|PASS|D/environment.json|宿主机|
|ENV-02|文件身份|check|匹配构建和模型清单|8 个构建文件及 1 个模型匹配|PASS|D/environment.json|SHA-256|
|E1-01|访问正确|correctness|返回字节及输出一致|250 次正式冷读均正确|PASS|D/e1-*/try-*/stats.json|每笔 64 B|
|E1-02|消费者依赖|correctness|令牌、前后顺序与独立数值检查|250 次均在获取后消费|PASS|D/e1-*/try-*/gate.csv|两套物理时钟分列|
|E1-03|串行传递|verify|关键路径一致，额外延迟正向传递|100 个非零增量串行样本，实测误差 0%|PASS|V/latency.csv|无百分比门槛|
|E1-04|部分掩盖|verify|暴露增量大于零且小于注入量|20 µs 中暴露 5.305553 µs|PASS|V/latency_summary.csv|16384 次迭代|
|E1-05|充分计算|verify|存在计算覆盖读时的样本且前沿吻合|119.808 µs 计算下增量为 0|PASS|V/latency.pdf|无百分比门槛|
|E1-06|数值一致|correctness|两阶段的输出、KV、token、消费者与原生一致|18 组原生与在线配对，回放差值 0 ps|PASS|D/model-*/try-*/live/*/numerics.json|含预热|
|E2-01|规模覆盖|overhead|1、4、16、32、64 CTA|5 档，最大 32 MiB|PASS|V/overhead.csv|固定每 CTA 512 KiB|
|E2-02|等量工作|overhead|四组逐 CTA 输出一致|20 配置，64 CTA 两个媒体组均完成 524288 单元|PASS|D/e2-*/try-*/gate.csv|无模拟组不计请求|
|E2-03|时间边界|verify|核心与全进程分别测量|64 CTA 时序组 11454.48 与 12363.52 ms|PASS|V/core_ms.pdf、process_ms.pdf|原生分母很小|
|E2-04|内存|verify|RSS 有效，显存峰值与采样吻合|64 CTA RAM 组 535.35 和 458 MiB|PASS|V/rss_MiB.pdf、vram_MiB.pdf|采样有遗漏风险|
|E2-05|重复|verify|每配置 5 个正式重复|100 份正式测量，另有 20 份预热|PASS|V/overhead_summary.csv|中位数与 IQR|
|E2-06|扩展性|verify|开销与吞吐可追溯|时序组 54202→45771 请求/秒|PASS|V/requests_s.pdf、slowdown.pdf|详见结果|
|E3-01|原模型一致|verify|原测试及适配器参考值相同|32 B 为 12000292 ps，64 B 对齐后 15000583 ps|PASS|D/bin/manifest.json|直接调用原头文件|
|E3-02|重叠对照|tokensim|同一计算和依赖，两路径各五档计算|冷读差 129 ps，充分覆盖时差为 0|PASS|V/overlap.pdf|保留负对照|
|E3-03|并行度|tokensim|固定 16 个冷请求，5 档窗口|窗口 1→16，240.016→15.008 µs|PASS|V/window.pdf|实测在途峰值一致|
|E3-04|Bank 冲突|tokensim|核对实际物理位置|8→1 Bank，15.005→120.002 µs|PASS|V/banks.pdf、D/c-*/try-*/stats.json|固定通道和 Die|
|E3-05|TTFT|verify|全模型前向加选区额外读时，三档配对|15 µs 档两者约 109.107 ms|PASS|V/model.csv|估计值|
|E3-06|TPOT|verify|相同完整 decode 输入和访问范围|15 µs 档 6.910 对 18.381 ms|PASS|V/model.pdf|单步估计|
|E3-07|解释|verify|核对事件、命中、感测及差值|预填充 1536 次感测，解码 98304 次命中|PASS|V/projection.pdf、docs/results.md|无硬件真值|
|REP-01|原始证据|verify|522 个成功点且封存哈希一致|522 个退出码 0，6320 个文件入清单|PASS|D/sealed.json、V/manifest.json|含构建与环境清单|
|REP-02|统一入口|check、smoke、all|检查、全新冒烟及续跑成功|独立 smoke 完成，all 返回 0|PASS|D/run-*.json、同级 smoke-1797895227277081645|含中断恢复|
|REP-03|自动验收|verify|正例通过，失败样本不可通过|27 个编号，5 项单元测试通过|PASS|V/verification.json、test_analysis.py|空目录验证非零|
|REP-04|重建图表|plot|无新增模型执行且两次汇总一致|12 套 PDF/PNG，9 份 CSV 逐字节相同|PASS|D/plot-1797895262039381169、V|320 dpi|
|REP-05|复现说明|verify|有环境、方法、命令、结果和局限|README、4 份 docs 与本文件|PASS|V/paper.zip|大文件留在 D|
|REP-06|代码边界|verify|指定分支且禁止区域无变更|仅新增 experiments/real_gpu/|PASS|D/environment.json、V/manifest.json|未提交或推送|

## 验收结论

本批次共 27 项，PASS 27，FAIL 0，BLOCKED 0，NOT RUN 0，N/A 0。满足本次约定的交付条件。正式采集不含初次资源检查退让的临时冒烟。一次总控中断已续跑，522 个点各有一个成功进程。首次绘图后误将图像体积要求用于短 CSV，已改为按文件类型检查并重新生成。无未解决的必做项。

串行延迟完整传递，独立计算可部分或完全覆盖。64 CTA 下详细时序与真实字节交付的进程中位数耗时分别为 12.364 和 13.435 秒。单 Bank 竞争及解码缓存复用造成方向相反的明显模型差异，分散冷访问则高度一致。结论限于本次受控微基准及指定单层权重的模型目标时间估计。详见 [限制](docs/limitations.md)。机器报告核验与编号相关的数据和交付物，解释与适用范围由本记录和结果文档给出。
