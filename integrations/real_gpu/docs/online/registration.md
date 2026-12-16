# 登记正式实验

在带有 `reproduction/experiment.py` 的完整 GPU_RA 仓库运行本页命令。源码包用于构建与独立运行。所有模型计时均由登记的科学入口直接执行。以下示例使用 Bash 和 PowerShell 7。先在包含本版代码的干净 `feat/Platform` 工作树中设置新实验 ID、外部数据目录、依赖路径和解释器。ID 不得复用。

## 建立工作树和提交 A

令 `ID` 为新的实验 ID，`DATA` 为外部 GPU_RA-local-data 路径，`TREES` 为同一仓库的实验工作树父目录。令 `LLAMA_VENDOR`、`LLAMA_LIBDIR`、`MODEL` 和 `MODEL_PY` 指向[快速入门](quickstart.md)中的依赖。先确认本次要研究的问题确实适用这个固定投影。

```bash
export GPU_RA_DATA_ROOT="$DATA/bundles"
python3 -B reproduction/experiment.py new --version platform --id "$ID" \
  --title '在线投影读配置核对' --purpose '比对同一投影的读取与交付' \
  --worktree-root "$TREES" --data-root "$DATA/bundles"
cd "$TREES/$ID"
python3 -B - "$ID" <<'PY'
import json, sys
from pathlib import Path
target=Path("experiments")/sys.argv[1]/"config.json"
value=json.loads(target.read_bytes())
value["parameters"]=json.loads(Path("configs/online-read.json").read_bytes())["parameters"]
value["acceptance"]={"numerics":"exact native logits, KV, token and consumer",
                     "replay_delta_ps":0,"parents_per_phase":6144,"keys_per_phase":98304}
target.write_text(json.dumps(value,indent=2)+"\n")
PY
git add -- "experiments/$ID" "reports/$ID"
git commit -m "Define the projection and acceptance criteria"
git status --short
```

记录提交 A。若要换任务清单或增加 INI，先随配置一起提交。确认工作树干净后开始。使用真实文件路径登记库和解释器。若实际解释器依靠虚拟环境，使用该环境的独立可执行文件并先核对其依赖。

## 构建与登记

```bash
PY=$(realpath "$(command -v python3)")
RUNS="$DATA/runs/$ID"
BUILD="$DATA/builds/$ID/build01"
python3 -B reproduction/experiment.py start --id "$ID" --run build01 \
  --input "$(realpath "$LLAMA_VENDOR/nlohmann/json.hpp")" \
  --input "$(realpath "$LLAMA_LIBDIR/libllama.so")" \
  --input "$(realpath "$LLAMA_LIBDIR/libggml.so")" \
  --input "$(realpath "$LLAMA_LIBDIR/libggml-base.so")" \
  --input "$(realpath "$LLAMA_LIBDIR/libggml-cpu.so")" \
  --input "$(realpath "$LLAMA_LIBDIR/libggml-cuda.so")" \
  -- "$PY" -B scripts/build_online.py --vendor "$LLAMA_VENDOR" \
  --llama-libdir "$LLAMA_LIBDIR" --architecture 89 --build "$BUILD" --out '{run_dir}'
pwsh -NoProfile -File "$RUNS/build01/launch.ps1"
```

检查 `run.json` 中的进程退出码和身份收尾，核对 `data/identity.json` 中的 8 个文件。按本页末尾的步骤对 `build01` 单独判定并提交报告，再登记模型。登记失败的目录也保留，换用新 ID 后同步替换下文相应路径。

## 模型运行

```bash
IDENTITY="$RUNS/build01/data/identity.json"
JOBS=examples/online-read/projection.ini
python3 -B scripts/online_read.py plan --ini "$JOBS" \
  --config "experiments/$ID/config.json" --library "$BUILD/libgpu-ra-source.so"
python3 -B reproduction/experiment.py start --id "$ID" --run model01 \
  --statistics online_projection --input "$IDENTITY" \
  --input "$BUILD/libgpu-ra-source.so" --input "$BUILD/libgpu-ra-concurrent.so" \
  --input "$BUILD/gpu-ra-live-llama" --input "$BUILD/cpu18" \
  --input "$MODEL" --input "$PWD/examples/prompt.txt" --input "$PWD/$JOBS" \
  --input "$PWD/configs/online-profiles.csv" --input "$PWD/configs/online-read.json" \
  --input "$PWD/../../experiments/simulated_gpu/gpt2/config/gpt2-eventlab-device.ini" \
  -- "$MODEL_PY" -B scripts/online_read.py run --build "$BUILD" \
  --model "$MODEL" --prompt "$PWD/examples/prompt.txt" --ini "$JOBS" \
  --config '{config}' --identity "$IDENTITY" --out '{run_dir}'
pwsh -NoProfile -File "$RUNS/model01/launch.ps1"
```

`{config}` 自动绑定已提交的实验配置。平台模板、提示词、模型、库与任务引用的其他文件通过 `--input` 登记。使用 `interleave.json` 时，两处任务选项都改为 `--jobs`，在命令分隔符 `--` 前另加 `--input "$PWD/examples/online-read/interleave.ini"`。`plan` 返回的每个外部输入都要登记。出现繁忙、失败或中断时保留该次记录。不得删除旧目录后重跑，不得改变资源守卫或数值门槛。

检查 `run.json` 的 `status`、`exit_code` 和 `identity_unchanged_after`。对照 `media_statistics`、`data/media_statistics.json`、`data/results.json` 和 `data/phases.csv`，检查实际配置、两阶段事件、完整数值与 I/O 台账。`online_projection` 用于本手册的新入口。旧 `delivery_gate` 保留原验收范围。

## 判定并核验报告 B

对构建和模型分别操作。将 `RUN` 设为本次运行 ID。审阅输出后再设置 `VERDICT` 为 `passed`、`failed` 或 `inconclusive`，把依据、偏差和边界写入 `CONCLUSION`。核验通过表示证据可追溯，科学通过还须满足事先提交的验收条件。

```bash
python3 -B reproduction/experiment.py finish --id "$ID" --run "$RUN" \
  --verdict "$VERDICT" --conclusion "$CONCLUSION"
git add -- DATASETS.json "reports/$ID" "evidence/$ID"
git commit -m "Record $ID $RUN and its evidence"
python3 -B reproduction/experiment.py verify --id "$ID" --run "$RUN"
```

核对 `report_committed=true` 和实际报告提交 B。只有取得清理清单的专门批准、提交精确计划并完成清理后，才使用 `verify --retained`。保留证据核验不能恢复已删除的逐事件轨迹。失败、中断记录和共享输入长期保留。

## 批准后精简正式在线记录

即使最初选择 `keep_replay=false`，正式实验也要保留全量数据直至取得本次明确授权。复核报告 B、`verify` 的 `mode=full` 与 `full_payload_present=true`，确认科学结论为 `passed`。向负责人列出 `data/intermediates.json` 的文件、字节数和[保留项](outputs.md)。未获同意时到此为止。失败或中断的记录不适用。

已明确批准该运行的完整清单后，令 `APPROVAL` 为批准原文，逐次执行并审核计划。工具只接受受原始 manifest 约束的清单，不能用通配符、猜测的目录或其他运行的批准替代。

```bash
python3 -B reproduction/retention.py plan --online-proposal --id "$ID" --run "$RUN" \
  --approval-text "$APPROVAL"
git add -- "evidence/$ID/$RUN/retention-plan.json"
git commit -m "Record approved online trace plan for $ID $RUN"
python3 -B reproduction/retention.py apply --id "$ID" --run "$RUN"
git add -- "evidence/$ID/$RUN/retention-result.json"
git commit -m "Record removal results for $ID $RUN"
python3 -B reproduction/experiment.py verify --id "$ID" --run "$RUN" --retained
```

确认 `report_committed=true`、`retention_committed=true` 和 `full_payload_present=false`。普通全量核验仍会报告缺件。原始 manifest、报告、索引和 seals 保持不变。批准只适用于本次列出的文件，后续实验重新询问。
