# Simulated GPU integration

The adapter translates GPU sector requests into work for the incremental HBF Host. The same Host, Device, and event queue serve both the C++ tests and the Accel-Sim bridge. The public CMake target is `HBFEventLab::simulated_gpu`.

### Reference replay

The [replay launcher](../../experiments/simulated_gpu/gpt2/run_replay.sh) selects [R2](../../configs/R2.ini) unless given a sixth argument. The bundled GPU config sets 4096 global sector slots. GPU_MAX_OUTSTANDING overrides that setting in the launcher. HBF_EVENTLAB_GPU_MSHRS defaults to 2048 global 64 B merge entries. The SG3 interface uses 188 GB/s per channel under the effective payload convention. Use a fresh output directory per run.

When invoked directly, the bridge uses embedded R2 if HBF_EVENTLAB_DEVICE_CONFIG is absent. Pass the same 16-channel routing, 188 GB/s and 4096 outstanding slots to Accel-Sim. Its own configuration controls these values. Without a MSHR setting the bridge caps the default at the sector limit. The sparse adapter can map up to 65536 compacted 4 KiB pages per channel within the declared geometry. See the [archived GPT-2 recipe](../../experiments/simulated_gpu/gpt2/README.md) for its original 512-entry run.

From the repository root, build the controller and run its tests:

```sh
cmake -S . -B build -DHBF_EVENTLAB_SIMULATED_GPU=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release -R '^gpu_' --output-on-failure
```

The tests run on a CPU. The `gpu_configuration_experiment` case preloads 16 pages through the Host and issues pairs of adjacent 32-byte reads. Its reference result is 48 completed requests, 16 merged reads, 16 senses, 15,001,841 ps for the read phase, and all components drained.

### Build the Linux Accel-Sim executable

Use the official [Accel-Sim framework](https://github.com/accel-sim/accel-sim-framework/tree/3016c658f810bdae9a14bf4534ee99e9945eedae) and [GPGPU-Sim](https://github.com/accel-sim/gpgpu-sim_distribution/tree/6c3cf4ff32110908386d605a7034fc67666a92de). Their source URLs and exact revisions are in [third_party/accel_sim.env](third_party/accel_sim.env). The CPU adapter has no simulator checkout requirement.

Install the Linux CUDA toolkit, C++17 compiler, CMake, Git, Make, Bison, Flex, makedepend, zlib and OpenGL development files. Use paths without spaces. From the EventLab root in Bash, choose a new directory and run:

```bash
export SIM_ROOT="$PWD/build-accel-sim"
export CUDA_INSTALL_PATH=/usr/local/cuda
export PATH="$CUDA_INSTALL_PATH/bin:$PATH"
bash integrations/simulated_gpu/accel_sim/prepare.sh "$SIM_ROOT"
bash integrations/simulated_gpu/accel_sim/build.sh "$SIM_ROOT" "$PWD/build-sim-gpu"
source "$SIM_ROOT/gpu-simulator/setup_environment.sh" release
```

Run `prepare.sh` once. It clones both repositories and checks out the pinned revisions. The official environment script also fetches pybind11 on first use. The build script patches the dedicated checkouts, builds EventLab with position-independent code and links it into GPGPU-Sim. Repeat the build step after changes to EventLab. Use a fresh checkout when changing the patch set. The executable is `$SIM_ROOT/gpu-simulator/bin/release/accel-sim.out`. Source the release environment in each replay shell so the executable loads the patched simulation library.

### Request routing

Set `-gpgpu_hbf_enabled 1` to connect the EventLab bridge. The default value 0 keeps the ordinary GPU memory path. Requests within the configured base and size go to EventLab. Other addresses stay on DRAM. The bridge advances once per DRAM tick, shares partition credits with DRAM and returns each response to its source subpartition. Set `-gpgpu_hbf_l2_policy` to 0 for bypass or 1 for cached access.

Both `-gpgpu_hbf_stack_map` and `-gpgpu_hbf_placement_mode` accept 0 for round-robin pages and 1 for equal contiguous ranges. The latter divides each stack by its channel count. For archived replay configurations, the parser accepts the old media timing and trace settings as inactive options. Device timing comes from the EventLab INI. Use `HBF_EVENTLAB_TRACE` to record requests.

The bridge and controller build on the [unified EventLab configuration](https://github.com/sjtu-epcc/HBF-EventLab/tree/d32959113553ed9b38eb02bb10f3b85cb01f74e5) and the [original bridge interface](https://github.com/geek-xiaoshuaiji/HBF-EventLab/tree/8fb8842e76cffed4ec9d268a3451e4c4a872803e/integration/accel_sim).

See the [GPT-2 experiment](../../experiments/simulated_gpu/gpt2/README.md) for the workload, configuration and replay checks.

### Observe warp timing during a latency replay

Set `HBF_EVENTLAB_WARP_TRACE` to a CSV path to record simulator core cycles for
instruction issue and memory writeback that releases a scoreboard register.
The CSV keys are SM, hardware warp slot, and dynamic instruction UID. The
latency experiment uses one CTA per process and global 32-bit loads that bypass
L1, so its target loads release through the instrumented writeback path.
`HBF_EVENTLAB_TRACE` provides bridge ingress, completion and return in simulated
picoseconds. Set `HBF_EVENTLAB_GPU_RETURNS` to record the bridge return sector ID,
address, and GPU core cycle in a separate CSV.
`HBF_EVENTLAB_READ_OBSERVATIONS` includes device response issue and
delivery keyed by channel and transaction ID. See the
[latency experiment](../../experiments/simulated_gpu/latency_validation/README.md)
for the matching rules.

The build also applies a CUDA 13 compatibility patch for the upstream
`cudaDeviceProp::clockRate` assignment, whose field is absent in CUDA 13 headers.
The patch preserves the legacy assignment for older toolkits.

### GPU address remapping

The EventLab bridge reads `HBF_EVENTLAB_GPU_REMAP` at startup. The shared
Host interleaver applies the selected mapping to compacted GPU image addresses
during initialization and demand accesses. GPU MSHR keys retain the original
addresses. Bit numbers start at zero and refer to the original address.

| Value | Mapping |
|---|---|
| `identity` (default) | Standard round-robin placement |
| `c10` / `c11` | XOR page bit 10 / 11 into page bit 0 |
| `c10_b11` | XOR page bit 10 into bit 0 and page bit 11 into bit 10 |
| `channel_xor22` | XOR byte bit 22 into the lowest Channel bit |

Set the stripe size in the backend INI under `address.interleave_bytes`.
For 16 channels and a 2 KiB stripe, `channel_xor22` implements byte bit
22 into bit 11. At 4 KiB it is equivalent to `c10`. Sub-page stripes
support read-only model images initialized with `fragment64` Host writes.
Initialize complete local pages in each preload batch so assembly can finish.
The default 4 KiB stripe also supports live GPU writes.
