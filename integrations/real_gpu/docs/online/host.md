# Host 桥接与离线回放

用小型受控地址流观察 MSHR、通道和缓存，有助于区分输入没有触发某个机制、配置没有生效和资源达到上限这三种情况。此路径在 CPU 上按批提交读请求，记录模式为 `gpu_ra_configured_reads_v1`。要验证真实 GPU 消费者和 RAM 或 SSD 交付，请用[在线投影](quickstart.md)。

## 运行三笔读请求

先按[快速入门](quickstart.md)的步骤 1 设置 `LLAMA_VENDOR` 与 `RUNROOT`。在源码根目录执行以下命令。

```bash
cmake -S host -B "$RUNROOT/host" -DCMAKE_BUILD_TYPE=Release \
  -DGPU_RA_BUILD_ACTIVITY=OFF -DBUILD_TESTING=OFF -DLLAMA_VENDOR="$LLAMA_VENDOR"
cmake --build "$RUNROOT/host" --target gpu-ra-host-cli --parallel 4
HOST="$RUNROOT/host/bin/gpu-ra-host-cli"
"$HOST" bridge-run examples/host-bridge/session.json examples/host-bridge/reads.json \
  > "$RUNROOT/bridge.json"
"$HOST" bridge-replay "$RUNROOT/bridge.json" > "$RUNROOT/verified.json"
"$HOST" bridge-replay "$RUNROOT/bridge.json" examples/host-bridge/override.json \
  > "$RUNROOT/explored.json"
```

[会话](../../examples/host-bridge/session.json)的 `eventlab_ini` 是相对于该 JSON 的完整介质配置路径。也可用 `eventlab_ini_text` 传入文本，或以 `effective_ini` 使用已展开配置。三者只能选一项。对通道数、调度、几何等更广的配置，请以 [EventLab INI](../../../../experiments/simulated_gpu/gpt2/config/gpt2-eventlab-device.ini) 为基础，按介质解析器约束调整。另在会话 JSON 里选控制器、映射等参数。此命令用于目标读流，样例固定 `timing_only`。

[地址流](../../examples/host-bridge/reads.json)的 `batches` 按批排列，每笔为 `[起始字节, 长度]`，长度 1 至 4,096 B。同批起点相同，排空后再开下一批。首批两笔相邻的 32 B 请求共用一个 64 B 键，第二批读下一页的 64 B。共 3 笔父读、128 B 请求。查看 `bridge.json` 的 `header` 中的有效 INI、映射和控制器，以及 `result` 下的 `parent_completion_ps`、`mshr_hits`、`per_channel_reads`、`elapsed_ps` 和资源峰值。

`verified.json` 要求 `status=passed`、`exact_replay=true`，无覆盖时会比较完整结果和完成时刻。传入[探索覆盖](../../examples/host-bridge/override.json)则 `exact_replay=false`。探索可替换完整 INI、重映射、MSHR 和总在途上限，输出只用于新配置分析。仅有两个页地址时无法观察所有高位映射。

## 使用带镜像的选区记录

[8 KiB 示例](../../examples/model-selected/run.py)记录两组逻辑依赖与镜像身份。运行快速入门的步骤 2 后，可以追加一次参数探索。

```bash
python3 -B src/runtime/source_replay.py simulate --library "$LIB" \
  --record "$RUNROOT/demo/record.json" --image "$RUNROOT/demo/image.bin" \
  --override examples/host-bridge/override.json --out "$RUNROOT/simulation"
```

`verify` 锁定原配置，`simulate` 必须提供会改变有效配置的覆盖。Host 桥接、带镜像选区与[在线投影回放](outputs.md)各自读取对应记录，不能混用。
