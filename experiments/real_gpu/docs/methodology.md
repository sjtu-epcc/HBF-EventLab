# 测量与复核方法

## 时间域与数据依赖

probe.cu 经 session_c.hpp 链接当前分支的 libgpu-ra-source.so。GPU 每 CTA 一个 warp。lane 0 用系统范围 release 发布序号，Host acquire 后才按该 CTA 的固定切片提交请求。Host resolve 成功后，RamStore 还要等异步 H2D 完成，再 release 对应序号。GPU acquire 后广播令牌，随后才执行显式 ld.global.cg，消费结果由主机对所有 lane 独立重算。发令、获取与数值三者共同验证可见性，不能跨时钟直接比较绝对时间。gate.csv 的 host 字段为 steady_clock 纳秒，GPU 字段来自 %globaltimer。物理等待由模拟工作的实际进行速度决定。

E1 以一笔 64 B 冷读和有寄存器依赖的 32 位整数乘加链为单位。串行链由加载值初始化，并行链只依赖 lane 编号。原生独立标定每个循环档，去掉预热取五次中位数，零迭代记 0。运行同一计算时将其成本冻结为 C，单位 ps。串行时 resolve 后推进 C，并行时在请求未决时 advance 至起点加 C，再 resolve。读时 H 来自返回时间戳减原点，最终时长由 ra_source_now 回读。参考式分别为 H+C 与 max(H,C)。前沿误差要求为零是接口时钟一致性检查，传递相对误差与掩盖率均不设数值门槛。额外 sense 为 D，暴露增量 X 通过同计算量与同路径下 D 和零点的时长相减。报告 100(X/D−1) 和 100(1−X/D)，D=0 时留空。检查部分暴露、充分计算完全覆盖以及串行增量方向。没有人为等待来模拟延迟。

## 运行代价

E2 固定每 CTA 512 KiB 连续读取和整数点积归约。参考 shared-replay-20261126/qwen/reference/results.md 的 64 CTA、1,048,576 个 32 B sector。使用同等字节数的合成读负载，无原始 o_proj 指令级复现。对每个 CTA 按顺序处理其切片，每窗 32 个 4 KiB 父请求，各拆成 64 个 64 B 单元。并发 CTA 可以发布请求，Host 以 CTA 编号服务。Native 直接读驻留字节。Integration 同样驻留，保留发布与返回门控，未创建 HBF。timing_only 走同一门控及带观测的完整 HBF 读模拟。ram_store 在相同模拟之上用返回的字节覆盖毒化数据。所有组都核对相同结果。

进程启动后统一创建上下文并预触发 CUDA kernel。core_ns 从正式 kernel 发射前至流同步后，包含请求处理和必要交付。进程时间由 measure.py 在外部从启动到回收测得，包含上下文、镜像、预载、校验和统计序列化。RSS 为 Linux 单一直接子进程 ru_maxrss，单位 KiB。NVML 按该进程 PID 轮询，轮询间隔至少 2 ms，保留采样序列。按同一轮与同规模 Native 核心时间算倍率后再取中位数。吞吐为 64 B 读完成数除以核心墙钟秒。预热 r=0 不进汇总，r=1..5 轮换各组次序。所有时间与内存报告中位数、最小最大值、线性分位数与 IQR。

## TokenSim 的共同发射条件

直接编译 integrations/simulated_gpu/include/hbf_eventlab/gpu/tokensim_latency.hpp 和原有回归测试。每次向原函数传 64 B，Auto 带宽取 0.8 × 128 GiB/s，固定读延迟与 sense 对齐。原始 32 B 样例为 12000292 ps，64 B、15 µs 为 15000583 ps。其余工作仅适配真实 GPU 侧的请求依赖和控制器发射条件，未拟合测量结果。

所有地址在每阶段内唯一。TokenSim 独立服务时间恒定，因此同一先入先出队列下完成顺序与发射顺序相同。第 i 个单元在就绪后、i−128 完成后、i−2 发射的下一周期起可发射，向上对齐 1 ns 控制器时钟，首个周期也考虑起点偏移。请求数不足时忽略不存在的前驱。A 复用相同冻结计算和依赖，B 固定 16 个 Channel 各一页，变动请求窗口，C 固定 Channel 0、Die 0、8 个互异冷页，地址为 (i mod K)×65536 + floor(i/K)×4194304。由 stats.selections 的物理位置确认 K 个 Bank。B/C 每窗 barrier 后发下一窗。均取到最后完成的净时间；吞吐按十进制 GB/s。

## 模型

原生和在线均运行 live_llama，使用相同输入、GPU 卸载和观察钩子。独立设备 INI 只改 sense_ps。原 GPU 空闲检查之前留出 1.3 秒让驱动采样更新，位于计时区间外。要求数值文件完全一致，observed 与 replay 的四种事件文件相同，回放差值 0。对每阶段从实测父请求核对 6144×1024 B，起始 32 笔在阶段起点后 1 ps 可用，后续 k 在 k−32 完成后 1 ps 可用，每笔含 16 个 sector。TokenSim 重新推进这一依赖图，不沿用详细模型完成时间。两组共用该轮 native clocks_ns 的同步前向时间。阶段目标估计为该时长加消费前额外选区读时，不含 drain tail。差值为 EventLab 减 TokenSim，相对差以 TokenSim 为分母。每个正式重复独立配对并汇总，保留两种预测一致的场景。
