// Two trace inputs for HBF latency propagation/overlap experiments.
// Compile the SAME SM80 binary for both cases; see capture.sh.
#include <cuda_runtime.h>
#include <cuda_profiler_api.h>

#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

constexpr unsigned kThreads = 128;
constexpr unsigned kPageBytes = 4096;
constexpr unsigned kPageWords = kPageBytes / sizeof(uint32_t);

static void check(cudaError_t error, const char* operation) {
    if (error != cudaSuccess)
        throw std::runtime_error(std::string(operation) + ": " + cudaGetErrorString(error));
}
#define CUDA_CHECK(operation) check((operation), #operation)

// Unsigned integer arithmetic gives an exact CPU oracle, independent of FP modes.
__host__ __device__ __forceinline__ uint32_t compute_work(uint32_t value, unsigned iterations) {
    #pragma unroll 1
    for (unsigned i = 0; i < iterations; ++i) {
        value = value * 1664525u + 1013904223u;
        value ^= value >> 13;
    }
    return value;
}

__device__ __forceinline__ uint32_t load_cg(const uint32_t* pointer) {
    uint32_t value;
    // Bypass L1. Each page is visited once; L2 misses still need replay auditing.
    asm volatile("ld.global.cg.u32 %0, [%1];" : "=r"(value) : "l"(pointer) : "memory");
    return value;
}

extern "C" __global__ void hbf_latency_serial(
    const uint32_t* nodes, uint32_t* output, unsigned steps, unsigned compute_iterations) {
    const unsigned tid = threadIdx.x;
    uint32_t result = 0;
    if (tid < 32) {
        uint32_t page = 0;
        #pragma unroll 1
        for (unsigned i = 0; i < steps; ++i) {
            // Every lane has a dependency chain. One warp reads 128 B per page.
            page = load_cg(nodes + page * kPageWords + tid);
            result += page;
        }
    }
    // The other three warps cannot start useful computation until reads finish.
    __syncthreads();
    if (tid >= 32) result = compute_work(tid + 1, compute_iterations);
    output[tid] = result;
}

extern "C" __global__ void hbf_latency_parallel(
    const uint32_t* nodes, uint32_t* output, unsigned steps, unsigned compute_iterations) {
    const unsigned tid = threadIdx.x;
    uint32_t result = 0;
    if (tid < 32) {
        #pragma unroll 1
        for (unsigned i = 0; i < steps; i += 4) {
            uint32_t a, b, c, d;
            // Four distinct results stay live. Addresses do not use loaded data.
            asm volatile(
                "ld.global.cg.u32 %0, [%4];\n\t"
                "ld.global.cg.u32 %1, [%5];\n\t"
                "ld.global.cg.u32 %2, [%6];\n\t"
                "ld.global.cg.u32 %3, [%7];"
                : "=r"(a), "=r"(b), "=r"(c), "=r"(d)
                : "l"(nodes + (i + 0) * kPageWords + tid),
                  "l"(nodes + (i + 1) * kPageWords + tid),
                  "l"(nodes + (i + 2) * kPageWords + tid),
                  "l"(nodes + (i + 3) * kPageWords + tid)
                : "memory");
            result += a + b + c + d;
        }
    } else {
        // All four warps belong to one CTA, so they reside on the same SM.
        result = compute_work(tid + 1, compute_iterations);
    }
    __syncthreads();
    output[tid] = result;
}

static unsigned number(const char* text, unsigned maximum) {
    const std::string value(text);
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("Expected an unsigned decimal integer: " + value);
    const auto parsed = std::stoul(value);
    if (parsed > maximum) throw std::runtime_error("Argument exceeds limit: " + value);
    return static_cast<unsigned>(parsed);
}

static std::string json_string(const std::string& text) {
    std::string result = "\"";
    for (unsigned char c : text) {
        if (c == '\\' || c == '"') result += '\\';
        if (c < 32) throw std::runtime_error("Control character in metadata string");
        result += c;
    }
    return result + '"';
}

int main(int argc, char** argv) {
    try {
        std::string mode, metadata;
        unsigned steps = 16, compute_iterations = 8192;
        bool capture = false;
        for (int i = 1; i < argc; ++i) {
            const std::string option = argv[i];
            if (option == "--capture") { capture = true; continue; }
            if (option == "--help") {
                std::cout << "latency_bench --mode serial|parallel --metadata FILE "
                             "[--steps 16] [--compute-iters 8192] [--capture]\n";
                return 0;
            }
            if (++i == argc) throw std::runtime_error("Missing value for " + option);
            if (option == "--mode") mode = argv[i];
            else if (option == "--metadata") metadata = argv[i];
            else if (option == "--steps") steps = number(argv[i], 4096);
            else if (option == "--compute-iters") compute_iterations = number(argv[i], 1048576);
            else throw std::runtime_error("Unknown option: " + option);
        }
        if (mode != "serial" && mode != "parallel")
            throw std::runtime_error("--mode must be serial or parallel");
        if (metadata.empty()) throw std::runtime_error("--metadata is required");
        if (steps < 4 || steps % 4) throw std::runtime_error("--steps must be a multiple of 4 in [4, 4096]");
        if (std::ifstream(metadata).good()) throw std::runtime_error("Metadata already exists: " + metadata);

        CUDA_CHECK(cudaSetDevice(0)); // CUDA_VISIBLE_DEVICES chooses the physical GPU.
        cudaDeviceProp properties{};
        CUDA_CHECK(cudaGetDeviceProperties(&properties, 0));
        int driver = 0, runtime = 0;
        CUDA_CHECK(cudaDriverGetVersion(&driver));
        CUDA_CHECK(cudaRuntimeGetVersion(&runtime));
        cudaFuncAttributes attributes{};
        if (mode == "serial") CUDA_CHECK(cudaFuncGetAttributes(&attributes, hbf_latency_serial));
        else CUDA_CHECK(cudaFuncGetAttributes(&attributes, hbf_latency_parallel));
        if (attributes.binaryVersion != 80)
            throw std::runtime_error("Kernel is not SM80; rebuild using capture.sh (do not relabel the trace)");

        std::vector<uint32_t> nodes(static_cast<size_t>(steps) * kPageWords, 0);
        for (unsigned page = 0; page < steps; ++page)
            for (unsigned lane = 0; lane < 32; ++lane)
                nodes[static_cast<size_t>(page) * kPageWords + lane] = (page + 1) % steps;
        const size_t node_bytes = nodes.size() * sizeof(uint32_t);
        uint32_t *device_nodes = nullptr, *device_output = nullptr;
        CUDA_CHECK(cudaMalloc(reinterpret_cast<void**>(&device_nodes), node_bytes));
        CUDA_CHECK(cudaMalloc(reinterpret_cast<void**>(&device_output), kThreads * sizeof(uint32_t)));
        CUDA_CHECK(cudaMemcpy(device_nodes, nodes.data(), node_bytes, cudaMemcpyHostToDevice));
        CUDA_CHECK(cudaMemset(device_output, 0, kThreads * sizeof(uint32_t)));
        CUDA_CHECK(cudaDeviceSynchronize());

        // Initialization and verification are outside the captured region.
        if (capture) CUDA_CHECK(cudaProfilerStart());
        if (mode == "serial") hbf_latency_serial<<<1, kThreads>>>(device_nodes, device_output, steps, compute_iterations);
        else hbf_latency_parallel<<<1, kThreads>>>(device_nodes, device_output, steps, compute_iterations);
        CUDA_CHECK(cudaGetLastError());
        CUDA_CHECK(cudaDeviceSynchronize());
        if (capture) CUDA_CHECK(cudaProfilerStop());

        std::vector<uint32_t> output(kThreads);
        CUDA_CHECK(cudaMemcpy(output.data(), device_output, kThreads * sizeof(uint32_t), cudaMemcpyDeviceToHost));
        for (unsigned tid = 0; tid < kThreads; ++tid) {
            const uint32_t expected = tid < 32 ? steps * (steps - 1) / 2 : compute_work(tid + 1, compute_iterations);
            if (output[tid] != expected)
                throw std::runtime_error("Incorrect result at thread " + std::to_string(tid));
        }

        std::ofstream report(metadata);
        report.exceptions(std::ios::badbit | std::ios::failbit);
        report << "{\n  \"schema_version\": 1,\n  \"mode\": " << json_string(mode)
               << ",\n  \"capture\": " << (capture ? "true" : "false")
               << ",\n  \"correct\": true,\n  \"gpu_name\": " << json_string(properties.name)
               << ",\n  \"physical_compute_capability\": " << json_string(std::to_string(properties.major) + "." + std::to_string(properties.minor))
               << ",\n  \"binary_version\": " << attributes.binaryVersion
               << ",\n  \"driver_version\": " << driver << ",\n  \"runtime_version\": " << runtime
               << ",\n  \"steps\": " << steps << ",\n  \"compute_iterations\": " << compute_iterations
               << ",\n  \"blocks\": 1,\n  \"threads\": " << kThreads
               << ",\n  \"page_bytes\": " << kPageBytes
               << ",\n  \"read_buffer\": {\"address\": " << reinterpret_cast<uintptr_t>(device_nodes) << ", \"bytes\": " << node_bytes << "}"
               << ",\n  \"output_buffer\": {\"address\": " << reinterpret_cast<uintptr_t>(device_output) << ", \"bytes\": " << kThreads * sizeof(uint32_t) << "}"
               << ",\n  \"results\": [";
        for (unsigned i = 0; i < output.size(); ++i) report << (i ? ", " : "") << output[i];
        report << "]\n}\n";
        report.close();
        CUDA_CHECK(cudaFree(device_output));
        CUDA_CHECK(cudaFree(device_nodes));
        std::cout << "PASS " << mode << ": " << steps << " warp reads, " << compute_iterations
                  << " compute iterations per compute thread; all 128 outputs verified\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "ERROR: " << error.what() << '\n';
        return 1;
    }
}
