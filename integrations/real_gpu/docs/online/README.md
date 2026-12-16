# GPU_RA 平台使用手册

**platform-2026.12.14-rc.1**　用一份 INI 选择 HBF 配置、数据来源和回放策略。在线入口先执行一次原生参考，再按任务顺序运行同一层投影，核对完整数值和目标事件，最后写出 JSON 和 CSV。

在仓库或源码包根目录用 Python 3.12 执行下列命令，无需 GPU 或模型。

```bash
python3 -B scripts/online_read.py --version
python3 -B scripts/online_read.py plan --ini examples/online-read/projection.ini
```

默认任务 `resident` 使用 A07、4 KiB 交织、每 Bank 2 页、512 个 MSHR、128 笔在途上限，交付方式为 `timing_only`。预检中的 `schema` 表示任务结构已通过检查。加上 `--library` 后，`native_config` 表示本机库已解析配置。获取测量结果还要执行 `run`。

| 用途 | 操作指南 | 准备项 |
| --- | --- | --- |
| 从零构建、运行首个 INI | [快速入门](quickstart.md) | Linux、编译器、固定依赖。在线运行还需要 CUDA 和模型 |
| 构造小型读流、复核合并及信用 | [Host 桥接与回放](host.md) | llama.cpp 的 vendor 目录，CPU 即可 |
| 选择交织、Bank、缓存、映射、信用或交付模式 | [实验范围与配置规则](experiments.md) | 先选测量对象，再改配置 |
| 读取统计、保存或清理中间数据 | [结果与回放](outputs.md) | 运行前选好 `keep_replay` |
| 在完整 Git 仓库留下正式证据 | [登记与核验](registration.md) | 独立工作树、外部数据目录、PowerShell 7 |
| 核对版本、代码目录及历史结论 | [发布说明](release.md) | 版本号、源码提交、校验和 |

## 选择起点

- [projection.ini](../../examples/online-read/projection.ini) 是单个驻留任务。复制后修改 `profile`、`data_mode` 和相关参数即可。要直接使用其他模板的原始参数，删去相应显式覆盖。
- [edges.ini](../../examples/online-read/edges.ini) 在同一批中核对 64 B 交织 RAM 和 32 MiB 交织驻留两端，保留全部回放数据。
- [compact.ini](../../examples/online-read/compact.ini) 用 SSD 文件交付，收紧缓冲和派发参数。独立运行通过全部检查后自动删除短期轨迹与存储台账。正式登记只列出待批准项。
- [delivery.json](../../examples/online-read/delivery.json) 用于同一配置的纯时序、RAM 和 SSD 对照。旧任务使用 `--jobs`。

本手册的 INI 入口固定测量 Qwen3-0.6B F16 的一个 6 MiB 投影。其他负载、版本化区域、PTX、Tile、Publish 和跨平台对照各有接入条件，详见[入口边界](experiments.md)。
