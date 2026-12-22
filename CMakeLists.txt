cmake_minimum_required(VERSION 3.20)
project(HBFEventLab VERSION 0.5.0 LANGUAGES CXX)
# Embed the same INI used by scripts, so the CLI also works outside the source tree.
set(r2_ini "${CMAKE_CURRENT_SOURCE_DIR}/configs/R2.ini")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${r2_ini}")
file(READ "${r2_ini}" HBF_R2_INI)
configure_file(src/configuration/reference.cpp.in reference.cpp @ONLY)
add_library(hbf_eventlab
    "${CMAKE_CURRENT_BINARY_DIR}/reference.cpp"
    src/diagnostics/runtime_profile.cpp
    src/configuration/simulation_configuration.cpp
    src/configuration/bandwidth.cpp
    src/statistics/bandwidth.cpp
    src/host/host_configuration.cpp
    src/architecture/topology_configuration.cpp
    src/architecture/ucie_profile.cpp
    src/statistics/collector.cpp
    src/statistics/event_stream.cpp
    src/statistics/pending.cpp
    src/statistics/media.cpp
    src/statistics/reads.cpp
    src/host/global_request_splitter.cpp
    src/host/retention_store.cpp
    src/host/recovery_manager.cpp
    src/host/host_driver.cpp
    src/host/refresh_manager.cpp
    src/host/host_input.cpp
    src/host/host_indices.cpp
    src/host/host_storage.cpp
    src/host/write_retry.cpp
    src/runtime/simulation_runner.cpp
    src/runtime/simulation_session.cpp
    src/architecture/execution_configuration.cpp
    src/runtime/bank_cache.cpp
    src/runtime/device_driver.cpp
    src/runtime/read_pipeline.cpp
    src/runtime/sram_pipeline.cpp
    src/runtime/core_command_link.cpp
    src/runtime/core_link_arbiter.cpp
    src/runtime/tsv.cpp
    src/runtime/ecc.cpp
    src/runtime/ecc_fault.cpp
    src/runtime/read_retry.cpp
    src/runtime/page_protection.cpp
    src/runtime/ecc_buffer.cpp
    src/runtime/core_data_link.cpp
    src/runtime/program_data.cpp
    src/architecture/device_description.cpp
    src/policies/reference_address_layout.cpp
    src/policies/round_robin_interleaver.cpp
    src/runtime/zone_mapping.cpp
    src/runtime/block_replacement.cpp
    src/runtime/capacity_retirement_coordinator.cpp
    src/runtime/nand_media_state.cpp
    src/runtime/write_path.cpp
    src/runtime/read_path.cpp
    src/runtime/command_admission.cpp
    src/runtime/admission_wait_registry.cpp
    src/runtime/write_assembly.cpp
    src/runtime/block_write_order.cpp
    src/infrastructure/event_queue.cpp
    src/policies/read_dispatch.cpp
)
add_library(HBFEventLab::core ALIAS hbf_eventlab)
target_include_directories(hbf_eventlab PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(hbf_eventlab PUBLIC cxx_std_17)
set_target_properties(hbf_eventlab PROPERTIES CXX_EXTENSIONS OFF)
if(MSVC)
    target_compile_options(hbf_eventlab PUBLIC /utf-8 /EHsc PRIVATE /W4 /permissive-)
else()
    target_compile_options(hbf_eventlab PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_library(hbf_eventlab_workload_io src/adapters/workload_reader.cpp)
target_link_libraries(hbf_eventlab_workload_io PUBLIC HBFEventLab::core)
add_library(hbf_eventlab_tensor_bridge src/adapters/tensor_access_bridge.cpp)
add_library(HBFEventLab::tensor_bridge ALIAS hbf_eventlab_tensor_bridge)
target_link_libraries(hbf_eventlab_tensor_bridge PUBLIC HBFEventLab::core)
add_executable(hbf_eventlab_tensor_bridge_demo examples/cpu_tensor_bridge.cpp)
target_link_libraries(hbf_eventlab_tensor_bridge_demo PRIVATE HBFEventLab::tensor_bridge)
add_executable(hbf_eventlab_runtime_bench examples/runtime_profile_bench.cpp)
add_executable(hbf_eventlab_read_wakeup_bench examples/read_wakeup_bench.cpp)
target_link_libraries(hbf_eventlab_read_wakeup_bench PRIVATE HBFEventLab::core)
target_link_libraries(hbf_eventlab_runtime_bench PRIVATE HBFEventLab::tensor_bridge)
add_executable(hbf_eventlab_demo examples/foundations_demo.cpp)
target_link_libraries(hbf_eventlab_demo PRIVATE HBFEventLab::core)
add_executable(hbf_eventlab_device_demo examples/device_loop_demo.cpp)
target_link_libraries(hbf_eventlab_device_demo PRIVATE HBFEventLab::core)
add_executable(hbf_eventlab_cli examples/minimal_loop.cpp)
target_link_libraries(hbf_eventlab_cli PRIVATE hbf_eventlab_workload_io)
add_executable(hbf_eventlab_incremental_demo examples/incremental_host.cpp)
target_link_libraries(hbf_eventlab_incremental_demo PRIVATE HBFEventLab::core)
add_executable(hbf_eventlab_session_demo examples/online_session.cpp)
target_link_libraries(hbf_eventlab_session_demo PRIVATE HBFEventLab::core)
add_executable(hbf_eventlab_bounded_demo examples/bounded_input.cpp)
target_link_libraries(hbf_eventlab_bounded_demo PRIVATE HBFEventLab::core)
include(CTest)
option(HBF_EVENTLAB_SIMULATED_GPU "Build the simulated GPU adapter and its tests" OFF)
if(HBF_EVENTLAB_SIMULATED_GPU)
    add_subdirectory(integrations/simulated_gpu)
endif()
include(cmake/ExperimentPython.cmake)
option(HBF_EVENTLAB_QWEN_EXPERIMENT "Build the optional external CUDA Qwen executor and online adapter" OFF)
if(HBF_EVENTLAB_QWEN_EXPERIMENT)
    add_subdirectory(experiments/qwen_online)
endif()
if(BUILD_TESTING)
    add_executable(hbf_eventlab_notification_tests tests/notifications.cpp)
    add_test(NAME notification_benchmark COMMAND ${CMAKE_COMMAND}
        -DBENCH=$<TARGET_FILE:hbf_eventlab_read_wakeup_bench> -DOUT=${CMAKE_CURRENT_BINARY_DIR}/notification-bench-$<CONFIG>
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_notification_bench.cmake)
    set_tests_properties(notification_benchmark PROPERTIES TIMEOUT 60)
    target_link_libraries(hbf_eventlab_notification_tests PRIVATE HBFEventLab::core)
    foreach(scenario same_block same_block_many same_zone other_zone channels health release_each zone_cancel zone_swap
            shared_space local_space entry_budget terminal_space terminal_error registry reserved_rollback cached_rollback metadata_release)
        add_test(NAME notification_${scenario} COMMAND hbf_eventlab_notification_tests ${scenario})
        set_tests_properties(notification_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    add_executable(hbf_eventlab_host_completion_tests tests/host_completion.cpp)
    target_link_libraries(hbf_eventlab_host_completion_tests PRIVATE HBFEventLab::core)
    foreach(scenario empty partial admission future feedback replay pending_retry timeout_retry dependency_cancel recovery_failure history burst_finite
            index_burst_refs index_retry_refs index_read_reuse index_cancel_read)
        add_test(NAME host_completion_${scenario} COMMAND hbf_eventlab_host_completion_tests ${scenario})
        set_tests_properties(host_completion_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    add_executable(hbf_eventlab_runtime_profile_tests tests/runtime_profile.cpp)
    target_link_libraries(hbf_eventlab_runtime_profile_tests PRIVATE HBFEventLab::core)
    foreach(scenario nested disabled unwind export isolation admission normal replay timeout pending config)
        add_test(NAME runtime_profile_${scenario} COMMAND hbf_eventlab_runtime_profile_tests ${scenario})
        set_tests_properties(runtime_profile_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    add_test(NAME runtime_profile_cli COMMAND ${CMAKE_COMMAND}
        -DBENCH=$<TARGET_FILE:hbf_eventlab_runtime_bench> -DCLI=$<TARGET_FILE:hbf_eventlab_cli>
        -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${CMAKE_CURRENT_BINARY_DIR}/runtime-profile-$<CONFIG>
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_runtime_profile.cmake)
    set_tests_properties(runtime_profile_cli PROPERTIES TIMEOUT 60)
    add_executable(hbf_eventlab_compute_tail_tests tests/compute_tail.cpp)
    target_link_libraries(hbf_eventlab_compute_tail_tests PRIVATE HBFEventLab::tensor_bridge)
    target_include_directories(hbf_eventlab_compute_tail_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    foreach(scenario tail zero empty limit overflow guards ranges identity)
        add_test(NAME tensor_compute_${scenario} COMMAND hbf_eventlab_compute_tail_tests ${scenario})
        set_tests_properties(tensor_compute_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    add_test(NAME tensor_bridge_demo COMMAND hbf_eventlab_tensor_bridge_demo)
    add_executable(hbf_eventlab_feedback_tests tests/session_feedback.cpp)
    target_link_libraries(hbf_eventlab_feedback_tests PRIVATE HBFEventLab::core)
    foreach(scenario handoff zero_compute future_no_skip guards one_shot expired closed capacity error total_limit deadline reentrant empty)
        add_test(NAME session_handoff_${scenario} COMMAND hbf_eventlab_feedback_tests ${scenario})
        set_tests_properties(session_handoff_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    add_executable(hbf_eventlab_tensor_bridge_tests tests/tensor_bridge.cpp)
    target_link_libraries(hbf_eventlab_tensor_bridge_tests PRIVATE HBFEventLab::tensor_bridge)
    foreach(scenario round_trip backpressure timing zero_compute aggregated multi_channel identity range registry too_large
            timeout stalled limit replay failure no_retention observer burst reentrant closed failure_drain input_contract trace_error)
        add_test(NAME tensor_bridge_${scenario} COMMAND hbf_eventlab_tensor_bridge_tests ${scenario})
        set_tests_properties(tensor_bridge_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    add_test(NAME bounded_input_demo COMMAND hbf_eventlab_bounded_demo)
    add_executable(hbf_eventlab_event_stream_tests tests/event_stream.cpp)
    target_link_libraries(hbf_eventlab_event_stream_tests PRIVATE HBFEventLab::core)
    foreach(scenario threshold large_record finish escaping write_failure flush_failure invalid observational replay partial)
        add_test(NAME statistics_stream_${scenario} COMMAND hbf_eventlab_event_stream_tests ${scenario})
        set_tests_properties(statistics_stream_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    add_executable(hbf_eventlab_resident_tests tests/host_resident.cpp)
    target_link_libraries(hbf_eventlab_resident_tests PRIVATE HBFEventLab::core)
    foreach(scenario capacity oversized atomic_seal invalid_full future_budget burst_budget strict_timeout strict_stall
            summaries sealed_summary failed_summary replay_collected replay_merged missing_retention pending_retry callback_retry
            offered_time origin_invalid retained_failure long_input lifetime_limit configuration timeout_retry callback_backpressure)
        add_test(NAME host_resident_${scenario} COMMAND hbf_eventlab_resident_tests ${scenario})
        set_tests_properties(host_resident_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    add_test(NAME session_demo COMMAND hbf_eventlab_session_demo)
    add_executable(hbf_eventlab_session_tests tests/session.cpp)
    add_executable(hbf_eventlab_backend_overlay_tests tests/backend_overlay.cpp)
    target_link_libraries(hbf_eventlab_backend_overlay_tests PRIVATE HBFEventLab::core)
    foreach(scenario install_guards install_atomic install_reentrant fault_override fault_exception
            history_normal history_late_failure persistent_failure read_failure_dependency abort_later_version zero_reclaim)
        add_test(NAME backend_overlay_${scenario} COMMAND hbf_eventlab_backend_overlay_tests ${scenario})
        set_tests_properties(backend_overlay_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    target_link_libraries(hbf_eventlab_session_tests PRIVATE HBFEventLab::core)
    foreach(scenario exclusive empty_frontier endpoint_input first_atomic late_atomic horizon_guard open_drained close_work close_empty
            open_timeout closed_stalled missing_predecessor feedback_closed feedback_guard feedback_future feedback_validation callback_error callback_model_error
            limit_total limit_tick limit_round time_empty time_future entered_tick equivalent causal_time recovery clock_idle frozen_deadline
            deadline_endpoint deadline_feedback maximum_boundary)
        add_test(NAME session_${scenario} COMMAND hbf_eventlab_session_tests ${scenario})
        set_tests_properties(session_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    add_test(NAME host_incremental_demo COMMAND hbf_eventlab_incremental_demo)
    add_executable(hbf_eventlab_host_incremental_tests tests/host_incremental.cpp)
    target_link_libraries(hbf_eventlab_host_incremental_tests PRIVATE hbf_eventlab_workload_io)
    foreach(scenario split feedback idle atomic duplicate address_atomic sealed block_scope dependencies invalid_dependencies
            burst future future_cancel_reuse recovered_sealed recovery_append abort_append hints limit_atomic equivalent observer parser guards)
        add_test(NAME host_incremental_${scenario} COMMAND hbf_eventlab_host_incremental_tests ${scenario})
        set_tests_properties(host_incremental_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    add_executable(hbf_eventlab_read_scheduling_tests tests/read_scheduling.cpp)
    target_link_libraries(hbf_eventlab_read_scheduling_tests PRIVATE HBFEventLab::core)
    foreach(scenario policy_order window_reasons window_stale cache_bypass cache_removal terminal_read
            snapshot observational guards custom_reason)
        add_test(NAME read_scheduling_${scenario} COMMAND hbf_eventlab_read_scheduling_tests ${scenario})
        set_tests_properties(read_scheduling_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    # Core-only users opt out explicitly; requested verification must never disappear.
    hbf_eventlab_find_experiment_python()
    if(HBF_EVENTLAB_EXPERIMENT_TESTS)
        add_test(NAME experiment_qwen_audit_unit COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_qwen_online.py")
        set_tests_properties(experiment_qwen_audit_unit PROPERTIES TIMEOUT 30)
        add_test(NAME bandwidth_cli COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/bandwidth_cli.py" $<TARGET_FILE:hbf_eventlab_cli>)
        add_test(NAME statistics_stream_cli COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_event_stream.py"
            "$<TARGET_FILE:hbf_eventlab_cli>" "${CMAKE_CURRENT_SOURCE_DIR}/examples/workloads/normal.txt"
            "${CMAKE_CURRENT_BINARY_DIR}/event-stream-check-$<CONFIG>")
        set_tests_properties(statistics_stream_cli PROPERTIES TIMEOUT 60)
        add_test(NAME experiment_common_unit COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_experiment_common.py")
        add_test(NAME experiment_python_configuration COMMAND ${CMAKE_COMMAND}
            "-DSOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/experiment-python-check-$<CONFIG>"
            "-DPYTHON_EXECUTABLE=${Python3_EXECUTABLE}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_experiment_python.cmake")
        set_tests_properties(experiment_common_unit experiment_python_configuration PROPERTIES TIMEOUT 60)
        add_test(NAME experiment_read_scheduling_unit COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_read_scheduling_experiment.py")
        add_test(NAME experiment_read_scheduling_integration COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_read_scheduling_experiment.py"
            --cli "$<TARGET_FILE:hbf_eventlab_cli>" --output "${CMAKE_CURRENT_BINARY_DIR}/read-scheduling-test-$<CONFIG>")
        set_tests_properties(experiment_read_scheduling_unit experiment_read_scheduling_integration PROPERTIES TIMEOUT 180)
        add_test(NAME experiment_capacity_unit COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_capacity_experiment.py")
        add_test(NAME experiment_capacity_integration COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_capacity_experiment.py"
            --cli "$<TARGET_FILE:hbf_eventlab_cli>" --output "${CMAKE_CURRENT_BINARY_DIR}/capacity-test-$<CONFIG>")
        set_tests_properties(experiment_capacity_unit experiment_capacity_integration PROPERTIES TIMEOUT 120)
        add_test(NAME experiment_interleave_arrival_unit COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_interleave_arrival_experiment.py")
        add_test(NAME experiment_interleave_arrival_integration COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_interleave_arrival_experiment.py"
            --cli "$<TARGET_FILE:hbf_eventlab_cli>" --output "${CMAKE_CURRENT_BINARY_DIR}/interleave-arrival-test-$<CONFIG>")
        set_tests_properties(experiment_interleave_arrival_unit experiment_interleave_arrival_integration PROPERTIES TIMEOUT 180)
        add_test(NAME experiment_arrival_policy_unit COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_arrival_policy_experiment.py")
        add_test(NAME experiment_arrival_policy_integration COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_arrival_policy_experiment.py"
            --cli "$<TARGET_FILE:hbf_eventlab_cli>" --output "${CMAKE_CURRENT_BINARY_DIR}/arrival-policy-test-$<CONFIG>")
        set_tests_properties(experiment_arrival_policy_unit experiment_arrival_policy_integration PROPERTIES TIMEOUT 180)
    endif()
    add_executable(hbf_eventlab_pending_statistics_tests tests/pending_statistics.cpp)
    target_link_libraries(hbf_eventlab_pending_statistics_tests PRIVATE HBFEventLab::core)
    foreach(scenario lifecycle occupancy rejected timeout_reuse failure same_tick_burst commit_failure
            snapshot teardown identity guarded_attach device_delivery device_limit read_only curve_reconstruction)
        add_test(NAME pending_statistics_${scenario} COMMAND hbf_eventlab_pending_statistics_tests ${scenario})
        set_tests_properties(pending_statistics_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    add_executable(hbf_eventlab_host_send_policy_tests tests/host_send_policy.cpp)
    target_link_libraries(hbf_eventlab_host_send_policy_tests PRIVATE HBFEventLab::core)
    foreach(scenario order fcfs fill_open blocked_open release_order same_tick dependency_age not_taken retry_tail
            same_tick_retry timeout_tail timeout_unsent replay_followers burst_mixed cross_global_burst channels
            preflight_busy preflight_same_tick preflight_race preflight_reselect preflight_cancel preflight_regression
            index_group_handoff index_batch_accept index_group_future index_group_channels)
        add_test(NAME host_send_${scenario} COMMAND hbf_eventlab_host_send_policy_tests ${scenario})
        set_tests_properties(host_send_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    add_executable(hbf_eventlab_configuration_tests tests/configuration.cpp)
    target_link_libraries(hbf_eventlab_configuration_tests PRIVATE HBFEventLab::core)
    foreach(scenario defaults parse_override parser_errors bank_cache unknown_fields numeric grades grade_limits mocs_ranges
            small_read small_write small_burst capabilities geometry topology capacity buffers timing zeros
            policies custom_policy address faults roundtrip frozen all_keys default_equivalence)
        add_test(NAME configuration_${scenario} COMMAND hbf_eventlab_configuration_tests ${scenario})
        set_tests_properties(configuration_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    foreach(scenario precedence roundtrip invalid_grade invalid_mocs unknown duplicate policy buffer collision workload_guard config_guard read_small write_small burst_small host_default host_fill_open host_override)
        add_test(NAME configuration_cli_${scenario} COMMAND ${CMAKE_COMMAND}
            "-DPROGRAM=$<TARGET_FILE:hbf_eventlab_cli>"
            "-DWORKLOAD=${CMAKE_CURRENT_SOURCE_DIR}/examples/workloads/normal.txt"
            "-DCASE=${scenario}" "-DCASE_DIR=${CMAKE_CURRENT_BINARY_DIR}/configuration-${scenario}-$<CONFIG>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_configuration_cli.cmake")
        set_tests_properties(configuration_cli_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    add_executable(hbf_eventlab_statistics_tests tests/statistics.cpp)
    target_link_libraries(hbf_eventlab_statistics_tests PRIVATE HBFEventLab::core)
    foreach(scenario clock_boundaries boundaries cross_global_burst multi_channel pending_retry timeout_retry replay
            unfinished_resume ingress_wait cancelled_future partial_future_cancel mismatch backpressure observational
            event_time zero_and_status guards_empty stalled bank_lifetime bank_limit bank_guards core_stages ecc_stages ecc_buffer_events sram_events program_data_events)
        add_test(NAME statistics_${scenario} COMMAND hbf_eventlab_statistics_tests ${scenario})
        set_tests_properties(statistics_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()
    foreach(mode normal limit assembly_limit)
        set(stats_args "")
        set(stats_exit 0)
        if(mode STREQUAL "limit")
            set(stats_args --max-tick 100)
            set(stats_exit 4)
        elseif(mode STREQUAL "assembly_limit")
            set(stats_args --max-tick 10000)
            set(stats_exit 4)
        endif()
        add_test(NAME statistics_cli_${mode} COMMAND ${CMAKE_COMMAND}
            "-DPROGRAM=$<TARGET_FILE:hbf_eventlab_cli>"
            "-DWORKLOAD=${CMAKE_CURRENT_SOURCE_DIR}/examples/workloads/normal.txt"
            "-DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/statistics-${mode}-$<CONFIG>.json"
            "-DEXPECTED=${stats_exit}" "-DARGS=${stats_args}" "-DMODE=${mode}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_statistics_cli.cmake")
        set_tests_properties(statistics_cli_${mode} PROPERTIES TIMEOUT 30)
    endforeach()
    add_executable(hbf_eventlab_host_retry_tests tests/host_retry.cpp)
    target_link_libraries(hbf_eventlab_host_retry_tests PRIVATE HBFEventLab::core)
    foreach(scenario pending_root_first pending_follower_first pending_late_followers pending_exhausted
            pending_disabled pending_progress pending_burst timeout_late_fragments timeout_release
            timeout_missing_retention timeout_missing_coverage unexplained_order real_pending
            real_timeout_success real_timeout_budget pending_during_replay timeout_during_replay)
        add_test(NAME host_retry_${scenario} COMMAND hbf_eventlab_host_retry_tests ${scenario})
        set_tests_properties(host_retry_${scenario} PROPERTIES TIMEOUT 30)
    endforeach()

    function(host_cli_case name input expected text)
        add_test(NAME host_cli_${name} COMMAND ${CMAKE_COMMAND}
            "-DPROGRAM=$<TARGET_FILE:hbf_eventlab_cli>"
            "-DWORKLOAD=${CMAKE_CURRENT_SOURCE_DIR}/examples/workloads/${input}.txt"
            "-DEXPECTED=${expected}" "-DEXPECT_TEXT=${text}" "-DARGS=${ARGN}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_cli.cmake")
        set_tests_properties(host_cli_${name} PROPERTIES TIMEOUT 60)
    endfunction()
    host_cli_case(normal normal 0 "STOP Completed workload=Success")
    host_cli_case(burst normal 0 "HOST handed=130" --burst)
    host_cli_case(recovery recovery 0 "recovery_tasks=1 replay_passes=1" --fail-sequence 2 --open 4)
    host_cli_case(merged_recovery recovery 0 "recovery_tasks=1 replay_passes=2" --fail-sequence 2,1 --open 4)
    host_cli_case(persistent recovery 2 "RecoveryBudgetExhausted" --persistent-page 0)
    host_cli_case(missing recovery 2 "MissingRecoveryData" --fail-sequence 0 --retention 0)
    host_cli_case(timeout partial 2 "WriteStatus:5")
    host_cli_case(limit normal 4 "STOP LimitReached" --max-tick 100)
    add_executable(hbf_eventlab_host_tests tests/host.cpp)
    target_link_libraries(hbf_eventlab_host_tests PRIVATE hbf_eventlab_workload_io)
    configure_file(tests/ecc_faults.csv ecc_faults.csv COPYONLY)
    foreach(scenario refresh_parallel refresh_full refresh_merge refresh_source refresh_failure refresh_stale refresh_die ecc_protection_saturated ecc_protection ecc_protection_ordered ecc_retry ecc_warning ecc_exhaustion ecc_incremental cancelled_future_release late_read_second_pass delayed_old_attempts ingress_old_attempts burst_recovery multi_channel_recovery prior_success_retained abort_new_content teardown_host runner_device_activity round_limit normal sixteen_channels burst_compare burst_cross_global input_validation content_validation burst_validation splitter parser hints ordered_reads open_limit fill_open recovery_once follower_before_root replay_merge persistent_failure missing_retention replacement_recovery zero_budget partial_timeout mocs_one mocs_partial empty not_started stalled_dependency time_limit event_limit same_tick_limit ordered_pending read_during_recovery versions data_mismatch delayed_release retention_pins recovery_snapshot policy_guard)
        add_test(NAME host_${scenario} COMMAND hbf_eventlab_host_tests ${scenario})
        set_tests_properties(host_${scenario} PROPERTIES TIMEOUT 60)
    endforeach()
    add_test(NAME device_demo COMMAND hbf_eventlab_device_demo)
    add_executable(hbf_eventlab_device_tests tests/device.cpp)
    target_link_libraries(hbf_eventlab_device_tests PRIVATE HBFEventLab::core)
    foreach(scenario sense_variation clock_edges clock_pressure auto_write_read split_write bank_parallel bank_serial mocs_ingress rx_reservation
            window_batch_timer window_threshold window_channel_isolation batch_pending batch_missing cache_hit
            miss_becomes_hit ordered_pages ordered_error pending_order_diagnostic tx_cache_pressure cache_rewrite
            pending_frozen pending_tx_full rejected_batch_no_effect ingress_bypass fault_fanout replacement_replay
            remap_cache duplicate_handoff response_feedback configuration cache_pin_invalidation cache_capacity victim_visibility victim_handoff victim_recency
            program_timing program_parallel program_ecc_bypass program_interference program_replay program_stress program_pending_limit
            command_parallel command_auto_erase command_mixed command_pin command_overlap command_independent shared_arbitration shared_isolation shared_interrupted
            sram_scopes sram_quantum sram_closure sram_invalidation sram_fairness sram_buffer sram_egress
            tsv_data tsv_identity tsv_commands tsv_backpressure tsv_partial ecc_modes ecc_pool ecc_tsv ecc_order ecc_sharing ecc_buffer_capacity ecc_buffer_handoff ecc_buffer_wires ecc_buffer_pinned protection_overwrite protection_credit protection_timeout protection_independent ecc_retry_resources ecc_retry_victims
            core_parallel core_arbitration core_closure core_backpressure core_protection
            late_victim raw_overlap raw_duplicate raw_pressure raw_remap raw_modes raw_rewrite teardown unsupported
            policies invalid_policy link_latency pending_recheck deadline_link_boundary
            sense_order_policy sense_order_blocked sense_ready_round ordered_late_error rewrite_saved_read retirement_loop
            teardown_cache_hit callback_limit multi_channel_bandwidth channel_preflight preflight_rx_fit)
        add_test(NAME device_${scenario} COMMAND hbf_eventlab_device_tests ${scenario})
        set_tests_properties(device_${scenario} PROPERTIES TIMEOUT 20)
    endforeach()
    add_executable(hbf_eventlab_lifecycle_tests tests/lifecycle.cpp)
    target_link_libraries(hbf_eventlab_lifecycle_tests PRIVATE HBFEventLab::core)
    foreach(scenario issue_rollback issue_sampling guard_multiple_readers pending_fixed_missing physical_zone_wakeup fixture_capabilities
                     event_rounds deadline_batch deadline_limits deadline_exception event_cancel_limits
                     wait_targeting wait_race_cancel wait_reregister read_accept_issue read_bounded_results
                     read_order read_order_errors pending_order_diagnostic pending_capacity
                     read_failure_revalidation read_repair_revalidation read_quiesce_drain read_stale_candidate
                     write_probes program_stale_candidate write_ready_notifications physical_release_notification
                     deadline_credit_chain deadline_resident_only deadline_two_dlus window_membership
                     group_channel_isolation teardown_queued_read)
        add_test(NAME lifecycle_${scenario} COMMAND hbf_eventlab_lifecycle_tests ${scenario})
        set_tests_properties(lifecycle_${scenario} PROPERTIES TIMEOUT 20)
    endforeach()
    add_executable(hbf_eventlab_foundation_tests tests/foundations.cpp)
    target_link_libraries(hbf_eventlab_foundation_tests PRIVATE HBFEventLab::core)
    foreach(scenario address_mapping admission write_lifecycle events_dispatch)
        add_test(NAME ${scenario} COMMAND hbf_eventlab_foundation_tests ${scenario})
    endforeach()
    add_executable(hbf_eventlab_write_path_tests tests/write_path.cpp)
    add_executable(hbf_eventlab_read_path_tests tests/read_path.cpp)
    target_link_libraries(hbf_eventlab_read_path_tests PRIVATE HBFEventLab::core)
    foreach(scenario basic_errors shared_credit pending_forward media_lifetime recovery_reads merged_read_gate
                     replacement_timeout_gate retirement_reads remap_read_generation event_error_order
                     deadline_forward quiesce_reads read_issue_snapshot ingress_scope read_teardown)
        add_test(NAME ${scenario} COMMAND hbf_eventlab_read_path_tests ${scenario})
    endforeach()
    add_executable(hbf_eventlab_capacity_tests tests/capacity_retirement.cpp)
    target_link_libraries(hbf_eventlab_capacity_tests PRIVATE HBFEventLab::core)
    foreach(scenario capacity_compensation capacity_density capacity_atomicity capacity_hole_failure capacity_lease_boundary capacity_chain)
        add_test(NAME ${scenario} COMMAND hbf_eventlab_capacity_tests ${scenario})
    endforeach()
    target_link_libraries(hbf_eventlab_write_path_tests PRIVATE HBFEventLab::core)
    foreach(scenario replacement_pipeline overlap_restart timeout_retry replay_prefix replacement_failure admission_boundaries
                     replay_merge replay_replacement_merge replay_remap_generation retirement_write_swap)
        add_test(NAME ${scenario} COMMAND hbf_eventlab_write_path_tests ${scenario})
    endforeach()
endif()
