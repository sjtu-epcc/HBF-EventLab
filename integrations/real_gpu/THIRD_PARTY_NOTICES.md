# Third-party notices

| Component | Pinned upstream source | License |
| --- | --- | --- |
| llama.cpp and ggml | [ggml-org/llama.cpp, b3fa699](https://github.com/ggml-org/llama.cpp/tree/b3fa69955ea81c3b60e77e3c1e2224c4a826ffb9) | [MIT](licenses/llama.cpp.txt). Additional notices accompany the fetched upstream tree. |
| HBF-EventLab | Shared root repository (`../../`, based on `c153b95`) | [Apache License 2.0](../../LICENSE) |
| hbf_sim helper in the EventLab GPU integration | Included in `../../integrations/simulated_gpu` | [BSD 2-Clause](../simulated_gpu/third_party/hbf_sim/LICENSE) |
| vLLM, installed separately | [Linux v0.11.2](https://github.com/vllm-project/vllm/tree/275de34170654274616082721348b7edd9741d32) · [Windows build v0.21.0](https://github.com/SystemPanic/vllm-windows/releases/tag/v0.21.0) | [Upstream Apache License 2.0](https://github.com/vllm-project/vllm/blob/v0.11.2/LICENSE). The measured Windows wheel includes the Apache 2.0 text in `vllm-0.21.0+cu132.dist-info/licenses/LICENSE`. |

GPU_RA fetches llama.cpp at the commit above. Its patch exposes read-only lookup of loaded tensors, selects a token-only input graph, and tiles conversion and matrix-vector launches on the PTX path. The patch is included for inspection. [llama.cpp changes](patches/llama-cuda.patch)

This integration links directly against the root HBF-EventLab repository tree. It retains interval counters for the historical TargetClock and adds C12 address remapping, inverse image lookup, and a drained transition from preload to measured controller statistics. The external ByteStore, RamStore and SsdStore sources are from [EventLab-Data-Access](https://github.com/ZeePgm/EventLab-Data-Access/tree/b56c589) and reside under `src/byte_store`.

Qwen3 weights are obtained separately under the model publisher's terms. CUDA, CUPTI and the Visual Studio toolchain are supplied by their respective vendors. [Qwen model and license](https://huggingface.co/Qwen/Qwen3-0.6B/tree/c1899de289a04d12100db370d81485cdf75e47ca)

The TinyLlama adapter installs an embedding method in the running vLLM worker. The OLMoE adapter intercepts the layer-0 W2 dispatch in that worker. Both build paired CUDA modules from compiler PTX. The reproducible changes for vLLM are in the worker, dispatch and PTX sources shipped here. Users install the upstream wheel separately. [Embedding hook](src/adapters/vllm/worker.py) · [W2 hook](src/adapters/olmoe/partition.py) · [Embedding PTX change](ptx/vllm_embedding.py) · [W2 PTX change](ptx/olmoe_w2.py)

GPU_RA extends the vendored statistics sink with value-only source observations. `StatReadSourceSelected` carries the channel and command key, selection ID, tick, byte count and chosen Pending, Cache or NAND source. Pending identifies the DLU generation and slot. Cache identifies the bank, slot, generation and page offset. NAND identifies the physical page, erase epoch, read operation and fill state. `StatPageProgrammed` records the successful physical page and epoch. The default collector preserves the service counters. The GPU_RA session installs its observer before preload and retains the selected immutable version through Host completion and payload delivery. [Event definitions](../../include/hbf_eventlab/interfaces/statistics_sink.hpp) · [Image binding](src/runtime/selected_image.cpp)

The replay companion includes the JSON and digest sources needed by the Host reader from the pinned llama.cpp tree. It retains `LICENSE`, `licenses/LICENSE-jsonhpp`, `vendor/hash/rotate-bits/LICENSE.md` and `vendor/hash/sha256/LICENSE` under `llama.cpp/`. These cover llama.cpp, Niels Lohmann's JSON library, the rotate-bits helper and Igor Pavlov's SHA-256 source. The EventLab source used by replay is in the Git checkout. [Pinned vendor tree](https://github.com/ggml-org/llama.cpp/tree/b3fa69955ea81c3b60e77e3c1e2224c4a826ffb9/vendor)

Model weights are obtained from their publishers at the following revisions. The TinyLlama and OLMoE model cards specify Apache License 2.0. The GPU run guide downloads the listed OLMoE shards and checks each digest. [TinyLlama-1.1B-Chat-v1.0](https://huggingface.co/TinyLlama/TinyLlama-1.1B-Chat-v1.0/tree/fe8a4ea1ffedaf415f4da2f062534de366a451e6) · [OLMoE-1B-7B-0924](https://huggingface.co/allenai/OLMoE-1B-7B-0924/tree/6d84c48581ece794365f2b8e9cfb043c68ade9c5) · [Qwen3-1.7B GGUF](https://huggingface.co/ggml-org/Qwen3-1.7B-GGUF/tree/daeb8e2d528a760970442092f6bf1e55c3b659eb) · The historical model digest list is in the full repository at `reports/platform-moe-001/l20/model-identity.json`.

Within the sjtu-epcc/HBF-EventLab repository, this integration follows the repository's [Apache License 2.0](../../LICENSE) unless otherwise noted above.
