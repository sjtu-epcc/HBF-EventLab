#pragma once
#include "llama.h"
#include "ggml.h"

extern "C" LLAMA_API const ggml_tensor* gpu_ra_find_tensor(const llama_model*, const char* name);
