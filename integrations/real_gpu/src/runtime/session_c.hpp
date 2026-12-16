#pragma once
#include <stdint.h>

#if defined(_WIN32)
# if defined(GPU_RA_BUILDING_PLATFORM)
#  define GPU_RA_SOURCE_API __declspec(dllexport)
# else
#  define GPU_RA_SOURCE_API __declspec(dllimport)
# endif
#else
# define GPU_RA_SOURCE_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

GPU_RA_SOURCE_API const char* ra_source_error(void);
GPU_RA_SOURCE_API const char* ra_source_resolve_config(const char* json, const char* directory);
GPU_RA_SOURCE_API int ra_source_open(const char* config_path, const uint8_t* image, uint64_t size, void** handle);
GPU_RA_SOURCE_API int ra_source_replace(void* handle, const uint8_t* bytes, uint64_t size);
GPU_RA_SOURCE_API void ra_source_close(void* handle);
GPU_RA_SOURCE_API int ra_source_now(void* handle, uint64_t* tick_ps);
GPU_RA_SOURCE_API int ra_source_advance(void* handle, uint64_t tick_ps);
GPU_RA_SOURCE_API int ra_source_submit(void* handle, uint64_t address, uint64_t bytes, uint64_t arrival_ps,
                                       int inject_mismatch, uint64_t* ticket);
GPU_RA_SOURCE_API int ra_source_cancel(void* handle, uint64_t ticket);
GPU_RA_SOURCE_API int ra_source_resolve(void* handle, uint64_t ticket, uint8_t* destination, uint64_t capacity,
                                        uint64_t* completed_ps, uint64_t* returned, int* success);
GPU_RA_SOURCE_API const char* ra_source_stats(void* handle);

#ifdef __cplusplus
}
#endif
