# 快速入门

以下命令在 Linux 的 GPU_RA 仓库或已解压源码包的根目录中用 Bash 执行。步骤 2 可单独在 CPU 上验证。已具备匹配的动态库、模型、构建身份时，可从步骤 4 开始。每次使用新的外部输出目录。正式研究数据请用[实验登记](registration.md)中的命令。

## 1　准备环境

| 用途 | 本次使用的条件 |
| --- | --- |
| CPU 示例 | Linux、CMake 3.28.3、GCC 13.3、Python 3.12.3、llama.cpp 的 vendor 头文件 |
| 在线模型 | RTX 6000 Ada、CUDA 13.2、SM89、同一份 llama.cpp 的头文件与 CUDA 动态库、NumPy 2.2.6、gguf 0.19.0 |
| 登记和核验 | 完整 Git 工作树、PowerShell 7.6.10、外部运行目录和可用的 GPU |

先将 Git、CMake、GCC、Python 3.12 放在 `PATH`。在线步骤还需 `nvcc`、`nvidia-smi` 和能找到 `libcudart.so` 的动态链接器。用 `RUNROOT` 指向源码树外、空间充足的目录。SSD 任务将文件存储放在输出目录下，运行前先确认文件系统和挂载设备。

```bash
RUNROOT=$(mktemp -d)
printf '%s\n' "$RUNROOT"
python3 -B scripts/prepare.py "$RUNROOT/llama.cpp" --platform-v2
LLAMA_VENDOR="$RUNROOT/llama.cpp/vendor"
test -f "$LLAMA_VENDOR/nlohmann/json.hpp"
```

`prepare.py` 获取 llama.cpp 的 `b3fa69955ea81c3b60e77e3c1e2224c4a826ffb9`，应用两层补丁并核对[源码树身份](../../patches/platform-v2.identity.json)。有本地 Git 镜像时加 `--repository "$MIRROR"`。复用目录时程序仍会核验。更换补丁时另建目录。

## 2　运行 CPU 示例并复核

```bash
cmake -S src/runtime -B "$RUNROOT/cpu" -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF -DLLAMA_VENDOR="$LLAMA_VENDOR"
cmake --build "$RUNROOT/cpu" --target gpu-ra-source --parallel 4
LIB="$RUNROOT/cpu/libgpu-ra-source.so"
python3 -B examples/model-selected/run.py --library "$LIB" \
  --data-mode timing-only --out "$RUNROOT/demo"
python3 -B src/runtime/source_replay.py verify --library "$LIB" \
  --record "$RUNROOT/demo/record.json" --image "$RUNROOT/demo/image.bin" \
  --out "$RUNROOT/replay"
```

查看 `demo/stats.json`、`demo/record.json` 和 `replay/result.json`。同一份默认配置应有两组依赖、5 笔父读，回放返回 `passed`。本次测得 15,011,812 ps。改成 `ram_store` 或 `ssd_store` 时换一个输出目录。同一镜像的目标时间相同，纯时序外部读取 0 B，另外两种模式各预载 8,192 B、外部读取 24,576 B。CPU 回放核对逻辑记录，GPU 消费者和主机到设备传输需要下一步检查。

命令行允许 `timing-only` 和 `timing_only`。配置文件统一写 `timing_only`。CPU 示例不传 `--data-mode` 时沿用 `examples/model-selected/session.json` 中的 `ram_store`。切换模式时用新的存储前缀，禁止覆盖已有运行。

## 3　构建在线入口

先构建带 `llama_batch_ext_init` 的动态库和适配器。`--architecture 89` 与 `89-real` 对应本次使用的 SM89。已有同一份补丁树的库时，可直接设置 `LLAMA_LIBDIR` 再运行 `build_online.py`。

```bash
cmake -S . -B "$RUNROOT/native" -DCMAKE_BUILD_TYPE=Release \
  -DLLAMA_SOURCE="$RUNROOT/llama.cpp" -DCMAKE_CUDA_ARCHITECTURES=89-real \
  -DGPU_RA_PLATFORM_V2=ON -DGPU_RA_VARIANT=native
cmake --build "$RUNROOT/native" --target adapters --parallel 8
LLAMA_LIBDIR="$RUNROOT/native/bin"
export LD_LIBRARY_PATH="$LLAMA_LIBDIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
nm -D "$LLAMA_LIBDIR/libllama.so" | grep ' llama_batch_ext_init'
python3 -B scripts/build_online.py --build "$RUNROOT/gpu" \
  --vendor "$LLAMA_VENDOR" --llama-libdir "$LLAMA_LIBDIR" \
  --architecture 89 --out "$RUNROOT/build-info"
```

`build-info/identity.json` 记录 4 项依赖及 `libgpu-ra-source.so`、`libgpu-ra-concurrent.so`、`gpu-ra-live-llama` 和 `cpu18`。库路径和构建位置也要匹配，迁移后重新生成。检查 `ldd "$RUNROOT/gpu/gpu-ra-live-llama"`，确认没有缺失依赖且实际绑定的是本次构建的库。

## 4　选择 INI 并预检

```bash
INI=examples/online-read/projection.ini
python3 -B scripts/online_read.py plan --ini "$INI" \
  --library "$RUNROOT/gpu/libgpu-ra-source.so"
```

预检不启动模型。查看 `validation`、`inputs`、`output` 和 `jobs` 中的交付模式、交织字节、每 Bank 页数、总缓存、地址映射及信用。`projection.ini` 只有一个任务，默认保留回放。改用 `edges.ini` 或 `compact.ini` 可分别复核[边界样例](README.md)。兼容的 JSON 需要把两条命令中的 `--ini "$INI"` 同时改为 `--jobs examples/online-read/delivery.json`。

## 5　运行在线示例

令 `MODEL` 指向固定的 Qwen3-0.6B F16 GGUF，`MODEL_PY` 指向安装了 NumPy 2.2.6、gguf 0.19.0 的 Python 3.12。保持 Python 断言启用，不要设置 `PYTHONOPTIMIZE` 或添加 `-O`。在单 GPU 空闲环境中执行。

```bash
"$MODEL_PY" -B -c 'import numpy, gguf'
sha256sum "$MODEL" examples/prompt.txt
"$MODEL_PY" -B scripts/online_read.py run --build "$RUNROOT/gpu" \
  --identity "$RUNROOT/build-info/identity.json" --model "$MODEL" \
  --prompt examples/prompt.txt --ini "$INI" --out "$RUNROOT/model"
```

| 输入 | 字节数 | SHA-256 |
| --- | ---: | --- |
| 模型 | 1,509,347,712 | `74878aba1d10648eae3d6cfef822f8c59ce3217b3808b35fce2dd02d975952a2` |
| 提示词 | 249 | `ce4fa40becfa4a191064fbda15721985a953ae231557ea6f6f8f7b669e0d1a74` |

若从原始权重转换，先按 [checkpoint.json](../../configs/checkpoint.json) 准备名为 `Qwen3-0.6B` 的输入目录和 llama.cpp 转换工具所需的 Python 依赖。转换器校验基础补丁，单独执行 `python3 -B scripts/prepare.py "$RUNROOT/convert"`，然后运行 `"$MODEL_PY" -B scripts/prepare_model.py --input-dir "$SOURCE/Qwen3-0.6B" --llama-source "$RUNROOT/convert" --output "$MODEL"`。在线库仍用步骤 1 的平台补丁树。

## 6　检查结果与回放

```bash
python3 -B - "$RUNROOT/model" <<'PY'
import json, sys
from pathlib import Path
root = Path(sys.argv[1])
for case in json.loads((root / "results.json").read_bytes())["cases"]:
    stats = case["statistics"]
    print(case["case_id"], "read_ps", stats["read_ps"] if stats else None,
          "wall_ns", case["wall_ns"])
print((root / "retention.json").read_text())
PY
```

默认返回一项原生参考和一项 `resident`，`phases.csv` 有两行数据。先核对退出码、`numerics.json` 和 `replay_delta_ps`，再比较各阶段的带宽、通道与交付。用 `read_ps` 读取净目标时长，`wall_ns` 表示模型实测两阶段的时间和。详见[统计口径和重新回放](outputs.md)。

## 常见故障

| 现象 | 处理 |
| --- | --- |
| 返回 75，出现 `resource-deferred.json` | 有其他计算进程或 GPU 繁忙。保留现场，资源可用后换运行 ID。 |
| 模型或提示词哈希不符 | 对齐模型、量化格式和原始提示词，尤其检查换行。 |
| `missing runtime identity` | 确认清单与构建目录相配。修正依赖，再用新目录构建。 |
| `resident allocation changed` 或 `GPU output differs` | 检查绑定地址、张量内容和生命周期。关闭失败会话，重建绑定。 |
| 重复覆盖、错误模式、未知键 | 保留一个参数来源，核对[配置说明](experiments.md)。 |
| SSD 打开、读取或长度检查失败 | 检查目录、权限、可用空间和底层存储。保留失败，不回退到驻留权重。 |
