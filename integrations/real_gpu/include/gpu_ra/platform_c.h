#ifndef GPU_RA_PLATFORM_C_H
#define GPU_RA_PLATFORM_C_H
#include <stdint.h>

#if defined(_WIN32)
# if defined(GPU_RA_BUILDING_PLATFORM)
#  define GPU_RA_API __declspec(dllexport)
# else
#  define GPU_RA_API __declspec(dllimport)
# endif
#else
# define GPU_RA_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef void *gpu_ra_session_v1;

/* Explicit versioned_region_v2 contract, single owner, no background thread.
 * submit snapshots write bytes. Null payload means read. First write covers
 * the whole object with expected version 0. Progress pumps a FIFO barrier or
 * a read cohort. Collect returns 1 for pending, 2 for cancellation or stale
 * version, 0 for success, -1 for invalid API use or transport failure. */
typedef void *gpu_ra_region_v2;
GPU_RA_API int gpu_ra_open_v2(const char *settings_utf8, gpu_ra_region_v2 *session);
GPU_RA_API int gpu_ra_add_v2(gpu_ra_region_v2, uint64_t object, uint64_t base, uint64_t size);
GPU_RA_API int gpu_ra_state_v2(gpu_ra_region_v2, uint64_t object, uint64_t *version, uint64_t *now);
GPU_RA_API int gpu_ra_submit_v2(gpu_ra_region_v2, uint64_t object, uint64_t offset, uint64_t size,
    uint64_t expected, uint64_t arrival_ps, const void *payload, uint64_t *ticket);
GPU_RA_API int gpu_ra_progress_v2(gpu_ra_region_v2);
GPU_RA_API int gpu_ra_cancel_v2(gpu_ra_region_v2, uint64_t ticket);
GPU_RA_API int gpu_ra_collect_v2(gpu_ra_region_v2, uint64_t ticket, void *bytes, uint64_t size, uint64_t *tick);
/* Counter order is programs, erases, NAND selections, cache selections,
 * failed programs, missing observations, delivered units, outstanding tickets. */
GPU_RA_API int gpu_ra_counters_v2(gpu_ra_region_v2, uint64_t output[8]);
GPU_RA_API int gpu_ra_close_v2(gpu_ra_region_v2 *session);

typedef struct gpu_ra_binding_v1 {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t binding_id;        /* run-local, not a semantic hash identity */
    uint64_t generation;
    const char *storage_id_utf8;
    uint64_t storage_id_bytes;
    uint64_t device_ordinal;
    uint64_t context_token;     /* opaque adapter-provided identity */
    uint64_t device_base;
    uint64_t valid_bytes;
    uint32_t flags;             /* bit 0: immutable; remaining bits zero */
    uint32_t reserved;          /* must be zero */
} gpu_ra_binding_v1;

GPU_RA_API int gpu_ra_open_v1(
    const char *config_utf8, uint64_t config_bytes,
    gpu_ra_session_v1 *out_session);
GPU_RA_API int gpu_ra_load_plan_v1(
    gpu_ra_session_v1 s, const char *plan_utf8, uint64_t plan_bytes);
GPU_RA_API int gpu_ra_bind_storage_v1(
    gpu_ra_session_v1 s, const gpu_ra_binding_v1 *binding);
GPU_RA_API int gpu_ra_initialize_v1(
    gpu_ra_session_v1 s, uint64_t *out_origin_media_ps);
GPU_RA_API int gpu_ra_begin_epoch_v1(
    gpu_ra_session_v1 s, const char *epoch_utf8, uint64_t epoch_bytes);
GPU_RA_API int gpu_ra_before_consumer_v1(
    gpu_ra_session_v1 s, const char *consumer_utf8,
    uint64_t consumer_bytes, uint64_t *out_ticket);
GPU_RA_API int gpu_ra_before_tile_v1(
    gpu_ra_session_v1 s, uint64_t consumer_ticket,
    const char *tile_utf8, uint64_t tile_bytes, uint64_t *out_tile_ticket);
GPU_RA_API int gpu_ra_after_tile_v1(
    gpu_ra_session_v1 s, uint64_t tile_ticket,
    const char *completion_utf8, uint64_t completion_bytes);
GPU_RA_API int gpu_ra_observe_tile_v1(
    gpu_ra_session_v1 s, uint64_t tile_ticket,
    const char *device_observation_utf8, uint64_t observation_bytes);
GPU_RA_API int gpu_ra_register_derived_v1(
    gpu_ra_session_v1 s, const char *derived_utf8, uint64_t derived_bytes);
GPU_RA_API int gpu_ra_consume_compute_v1(
    gpu_ra_session_v1 s, const char *segment_utf8, uint64_t segment_bytes);
GPU_RA_API int gpu_ra_after_consumer_v1(
    gpu_ra_session_v1 s, uint64_t ticket,
    const char *completion_utf8, uint64_t completion_bytes);
GPU_RA_API int gpu_ra_end_epoch_v1(
    gpu_ra_session_v1 s, uint64_t epoch_id);
GPU_RA_API int gpu_ra_finish_v1(gpu_ra_session_v1 s);
GPU_RA_API int gpu_ra_read_result_v1(
    gpu_ra_session_v1 s, char *buffer, uint64_t capacity,
    uint64_t *out_required_bytes);
GPU_RA_API int gpu_ra_abort_v1(gpu_ra_session_v1 s);
GPU_RA_API int gpu_ra_close_v1(gpu_ra_session_v1 *session);

#ifdef __cplusplus
}
#endif
#endif
