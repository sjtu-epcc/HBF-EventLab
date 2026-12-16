#ifndef GPU_RA_ACTIVITY_C_H
#define GPU_RA_ACTIVITY_C_H
#include "platform_c.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef void *gpu_ra_activity_v1;
typedef struct gpu_ra_window_v1 {
    uint32_t abi_version,struct_size;
    uint64_t kernel_count,memcpy_count,memset_count,union_duration_ps,dropped,invalid,foreign_device;
    char path_sha256[65];
} gpu_ra_window_v1;
GPU_RA_API int gpu_ra_activity_open_v1(const char*,uint64_t,const char*,uint64_t,uint32_t,uint32_t,uint64_t,gpu_ra_activity_v1*);
GPU_RA_API int gpu_ra_activity_flush_idle_v1(gpu_ra_activity_v1);
GPU_RA_API int gpu_ra_activity_begin_v1(gpu_ra_activity_v1,const char*,uint64_t);
GPU_RA_API int gpu_ra_activity_end_v1(gpu_ra_activity_v1,const char*,uint64_t,gpu_ra_window_v1*);
GPU_RA_API int gpu_ra_activity_error_v1(gpu_ra_activity_v1,char*,uint64_t,uint64_t*);
GPU_RA_API int gpu_ra_activity_close_v1(gpu_ra_activity_v1*);
#ifdef __cplusplus
}
#endif
#endif
