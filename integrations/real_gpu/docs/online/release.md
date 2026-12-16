# GPU_RA platform-2026.12.14-rc.1 发布说明

本版从服务器 `feat/Platform@4147c1c1ee8fe7fa912678f9907ba0b210854afa` 派生。发行物为 Linux x86_64 平台源码候选包，在线构建按 CUDA 13.2、SM89、固定 llama.cpp 补丁树和 Qwen3-0.6B F16 验收。完整 Git 仓库另存登记工具、历史入口、报告和证据索引。实验编号为 `gpu-platform-rc-001`。

## 版本和核验

`VERSION` 采用 `platform-YYYY.MM.DD-rc.N`，日期按发布整理日，修订递增候选号。正式版本保留日期、去掉候选后缀。版本与 Git 提交配对使用。`platform` 为登记版本，`feat/Platform` 是集成分支。历史 V1、V2 表示验收批次，早期 `main`、`codex/v2-readonly`、`codex/v3-joint` 仍独立维护。

本目录已集成至 `HBF-EventLab` Git 分支（`integrations/real_gpu/`），文件完整性由 Git 提交树管理；`VERSION`、`REVISION` 与 `RELEASE.json` 保留原始候选包溯源元数据。进入本目录可核对命令行版本与配置自测：

```bash
cd integrations/real_gpu
cat VERSION REVISION RELEASE.json
python3 -B scripts/online_read.py --version
python3 -B tests/online_options.py
```

维护者在干净的完整仓库用 `python3 -B scripts/package_online.py --kit "$KIT" --out "$CHECKS"` 构建发行物。两个路径都须是源码树外尚不存在的独立目录。加上 `--build "$BUILD" --vendor "$LLAMA_VENDOR" --llama-libdir "$LLAMA_LIBDIR"` 会从解压内容构建并用本机库预检六份样例。打包脚本只取 [清单](../../distribution/platform.json) 指定的 Git 文件，比较两次归档的字节、检查链接、文件摘要和命令行版本。`kit.json` 记录文件数、压缩包摘要和验证范围。

## 目录与发布范围

| 路径 | 作用 | 本版覆盖 |
| --- | --- | --- |
| `configs/`、`examples/online-read/`、`scripts/online_*.py` | 负载约束、模板、INI 与兼容 JSON、预检和回放 | 日常在线入口。一个 INI 可包含多个任务 |
| `scripts/build_online.py`、`scripts/projection_run.py`、`reproduction/online_statistics.py` | 记录构建身份、执行模型、独立复核统计 | 单个 6 MiB 只读投影，原生参考与三种交付模式 |
| `src/runtime/`、`src/common/`、`src/core/`、`include/`、`src/ffi/` | 选区镜像、依赖、桥接、区域、公开接口与回放 | 受控数据通路与在线 API。历史接口和记录格式保持原名 |
| `host/`、`examples/host-bridge/`、`examples/model-selected/` | 独立 Host 工具、批次与 8 KiB 选区示例 | CPU 目标时钟、原配置复核与参数探索 |
| `src/byte_store/`、`src/data/` | RAM、SSD 字节存储与版本管理 | 只读投影核对字节和消费者，版本化区域另有接入条件 |
| 仓库根目录 `../../` | HBF-EventLab `c153b95` 及本分支平台增量 | 多通道、Bank、页缓存、重映射、控制器与事件观察。已合入主仓根目录，无重复副本 |
| `CMakeLists.txt`、`cmake/`、`patches/`、`scripts/prepare*.py` | 准备固定依赖、构建库和适配器 | 原生库、矩阵与发布适配器的构建。各负载仍按[入口边界](experiments.md)使用 |
| `src/ptx/`、`src/publish/`、`src/adapters/`、`ptx/`、`adapters/` | PTX、发布、Tile、模型和框架接入 | 提供源码。按各自观察粒度、绑定方式、工具链和历史记录复现，未对全部模型重新验收 |
| `tests/online_*.py`、`docs/online/` | 边界核查、配置说明与操作手册 | 合成数据生命周期检查和依赖构建后的 API 检查 |

完整仓库保留 `experiments/`、`reports/`、`evidence/`、`DATASETS.json`、`reproduction/experiment.py`、`reproduction/retention.py` 和 `scripts/package_online.py`。模型、原始轨迹、机器路径配置、构建缓存、驱动、CUDA、llama.cpp 外部树和动态库均不装入源码包。旧构建身份、记录和验收器仍按原提交复现。

[第三方声明](../../THIRD_PARTY_NOTICES.md)列出来源、许可和项目改动。当前只提供项目内部使用的源码候选包。项目自有代码的分发许可与公开渠道仍由权利人确定。

## 本轮新增和验证范围

- [单一 INI](experiments.md)可选择交织、等容量 Bank、重映射、信用和交付模式。原有 `--jobs` 仍可用。程序在启动模型前解析整批，运行后逐项核对生效值。
- [统计](outputs.md)将净目标时间、排空、实际墙钟、控制器与外部交付分开。外部读量按真实映射和 I/O 终态校验，覆盖子页交织。独立运行可按初始设置自动精简中间事件，登记模式仍按批准清单处理。
- 后端只选 `configuration_bank_cache`、`device_cache_capacity` 和 `gpu_configuration_remap`。在线边界选 `edges.ini` 的 64 B RAM 和通道本地驻留，以及 `compact.ini` 的 4 KiB SSD。`edges02` 的两项配置总缓存都是 8 MiB，前者每阶段各通道 6,144 笔，后者全部 98,304 笔都在通道 0。原生对照和重放单独记录。
- 不做全表扫描。三点同时涉及多个参数，且构建依赖按批记录，适合检查可运行性与计数，不能据此给出单因素排序。以完整 Git 的 `reports/gpu-platform-rc-001/README.md` 查本次打包提交、复验结果和保留状态。

## 历史参考

服务器实验 `gpu-da-release-001` 从 `feat/Platform@ce55cc5` 派生。构建提交 `a349e8d`，报告提交 `4212d42`。使用入口与检查提交 `44b14fe`，报告提交 `0d61cc7`。前两次登记分别拒绝了动态库和解释器的符号链接。`build03` 以实际文件完成独立构建。`api01` 的 30 项核查全部通过，包含换址、错误内容、失败后复用及错误配置。

历史 `model01` 测量同一张量的预填充和一次解码。以下净目标读时不含 450 ps 排空尾段。墙钟是每种模式单次运行的两阶段时间之和。

| 模式 | 净目标读时 ps | 外部读取 B | 交付 H2D B | 模型墙钟 s |
| --- | ---: | ---: | ---: | ---: |
| 原生参考 | 无介质会话 | — | — | 0.350962 |
| 驻留纯时序 | 11,569,980,788 | 0 | 0 | 15.024796 |
| RAM | 11,569,980,788 | 50,331,648 | 12,582,912 | 16.119305 |
| SSD | 11,569,980,788 | 50,331,648 | 12,582,912 | 17.900357 |

完整 logits、KV、token 和消费者输出与原生一致。三种模式的目标事件一致，预填充 11,520,827,550 ps，解码 49,153,238 ps。外部读取按存储后端实际读取的页计数，H2D 按交付选区计数。每阶段选区为 6 MiB。样本量不支持墙钟排序。

`host01` 使用隔离后的审计构建选项，主机命令行工具和纯 CPU 库均独立链接，示例回放通过。报告提交 `01dcb11`。

`stripe01` 使用同一构建和同一权重，4 KiB 对照点复现。外部 INI 将交织改为 128 KiB 后，净读时为 11,569,980,445 ps，解码不变。两次运行共 10 个介质阶段，独立回放端点差均为 0 ps。每个介质任务的 7 项事件或对象身份破坏均被拒绝。343 ps 的差异仅用于检验配置生效。

`gpu-platform-accept-001` 记录交付验收，`gpu-accel-pair-001` 记录跨平台配对。这两批的 13 次运行已按原批准清单移除 344 份短期轨迹。`gpu-da-release-001` 的 `model01`、`stripe01`、`model02` 已按原批准清单移除 144 份短期轨迹。上述清理过的历史运行只能验证保留证据，无法再逐条复算完整原始事件。本轮独立登记，保留状态查对应运行记录。
