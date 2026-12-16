# Real-GPU Platform Integration (`GPU_RA`)

本目录将真实 GPU 接入与外部真实字节交付平台（`GPU_RA platform-2026.12.14-rc.1`）集成至 `HBF-EventLab` 主仓，直接复用仓库根目录的核心运行时与 `integrations/simulated_gpu` 多通道桥接组件（不再重复携带 `third_party/hbf-eventlab` 副本）。

在本目录（`integrations/real_gpu`）下阅读[平台使用手册](docs/online/README.md)：

[从 INI 开始](docs/online/quickstart.md) · [配置与实验范围](docs/online/experiments.md) · [Host 桥接与离线回放](docs/online/host.md) · [结果与回放](docs/online/outputs.md) · [版本与目录说明](docs/online/release.md) · [第三方声明](THIRD_PARTY_NOTICES.md)

快速配置预检（无需 GPU 或模型）：

```bash
cd integrations/real_gpu
python3 -B scripts/online_read.py --version
python3 -B scripts/online_read.py plan --ini examples/online-read/projection.ini
python3 -B tests/online_options.py
```
