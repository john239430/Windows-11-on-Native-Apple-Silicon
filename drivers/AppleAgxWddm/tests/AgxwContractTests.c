/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the AppleAgxWddm kernel<->userspace contract ABI.
 *
 * These re-assert at runtime what agxw_contract.h asserts at compile time
 * (so a layout regression fails even if someone weakens a _Static_assert),
 * and they exercise every validator's accept and reject paths.
 *
 * No WDK, no Windows headers, no hardware.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_contract.h"

static int g_checks;

static void check(int cond, const char *what)
{
    g_checks++;
    if (!cond) {
        printf("agxw-contract: FAIL: %s\n", what);
        exit(1);
    }
}

/* ---------------------------------------------------------------------- */

static void test_layout(void)
{
    check(sizeof(struct agxw_adapter_identity) == 48, "identity is 48 bytes");
    check(offsetof(struct agxw_adapter_identity, features) == 32,
          "identity.features at +32");
    check(offsetof(struct agxw_adapter_identity,
                   submit_private_max_version) == 44,
          "identity.submit_private_max_version at +44");
    check(sizeof(struct agxw_alloc_private) == 32, "alloc_private is 32 bytes");
    check(sizeof(struct agxw_context_private) == 24, "context_private is 24 bytes");
    check(sizeof(struct agxw_dma_header) == 16, "dma_header is 16 bytes");
    check(sizeof(struct agxw_sync) == 16, "agxw_sync is 16 bytes");
    check(sizeof(struct agxw_submit_private) == 24, "submit_private is 24 bytes");
    check(sizeof(struct agxw_escape_header) == 24, "escape_header is 24 bytes");
    check(sizeof(struct agxw_paging_diagnostics) == 14496,
          "paging diagnostics v142 is 14496 bytes");
    check(AGXW_PAGING_DIAGNOSTICS_VERSION == 142,
          "paging diagnostics version 142");
    /* v140 appends only; the v139 present block keeps every offset. */
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_to_completion_ticks) == 13736,
          "submit_to_completion_ticks appends v140 at +13736");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_exec_failure_count) == 13768 &&
              offsetof(struct agxw_paging_diagnostics,
                       submit_exec_failure_shadow_generation) == 13936,
          "stage-1104 discriminator appends v141 without moving v140");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_compute_exec_failure_count) == 13944 &&
              offsetof(struct agxw_paging_diagnostics,
                       submit_compute_exec_failure_post_words) == 14428,
          "stage-1003 discriminator appends v142 without moving v141");
    /* v139 appends only; every earlier field keeps its offset. */
    check(offsetof(struct agxw_paging_diagnostics,
                   present_stage_queue_ticks) == 13328,
          "present_stage_queue_ticks appends v139 at +13328");
    check(offsetof(struct agxw_paging_diagnostics,
                   present_round_trip_ticks) == 13480,
          "present_round_trip_ticks at +13480");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_ring_worker_wake_ticks) == 13616,
          "display_ring_worker_wake_ticks at +13616");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_swap_d589_max_ticks) == 13728,
          "display_swap_d589_max_ticks closes v139 at +13728");
    check(sizeof(struct agxw_visibility_event) == 24,
          "visibility event is 24 bytes");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_occluded_status_count) == 10360,
          "display_occluded_status_count appends v117 at +10360");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_occluded_retry_reference_acquired_transferred_count) ==
              10388,
          "occluded retry-reference census ends v117 at +10388");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_callback_entry_count) == 10392,
          "display callback census appends v118 at +10392");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_completion_uncorrelated_count) == 10432,
          "legacy uncorrelated count is at +10432");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_flip_slot_generation) == 10520,
          "flip-slot generations begin at +10520");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_worker_last_break_reason) == 10584,
          "worker break census begins at +10584");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_set_address_calls) == 10620,
          "SetAddress lifecycle begins at +10620");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_set_address_last_accepted_generation) == 10648,
          "accepted SetAddress generation is at +10648");
    check(offsetof(struct agxw_paging_diagnostics,
                   vidpn_visibility_events) == 10672,
          "visibility event ring begins at +10672");
    check(offsetof(struct agxw_paging_diagnostics,
                   vidpn_visibility_events) +
              sizeof(((struct agxw_paging_diagnostics *)0)
                         ->vidpn_visibility_events) ==
              10864,
          "visibility event ring ends at +10864");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_direct_v3_diagnostics) == 10864,
          "AppleDisplay DV3D snapshot appends v118 at +10864");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_direct_v3_diagnostics) +
              sizeof(((struct agxw_paging_diagnostics *)0)
                         ->display_direct_v3_diagnostics) ==
              11352,
          "AppleDisplay DV3D snapshot ends v118 at +11352");
    check(offsetof(struct agxw_paging_diagnostics,
                   mailbox_application_ring_high_water) == 11352,
          "mailbox flow diagnostics append v119 at +11352");
    check(offsetof(struct agxw_paging_diagnostics,
                   mailbox_worker_retry_arm_failure_count) == 11380,
          "mailbox flow diagnostics end v119 at +11384");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_read_set_reuse_samples) == 11384,
          "read-set reuse diagnostics append v120 at +11384");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_read_set_max_logical_streak) == 11496,
          "read-set reuse diagnostics end v120 at +11504");
    check(offsetof(struct agxw_paging_diagnostics,
                   preempt_completion_tail_attempts) == 11504,
          "preempt tail diagnostics append v121 at +11504");
    check(offsetof(struct agxw_paging_diagnostics,
                   preempt_completion_tail_order_failures) == 11528,
          "preempt tail diagnostics order failures at +11528");
    check(offsetof(struct agxw_paging_diagnostics,
                   scheduler_worker_dispatches) == 11536,
          "scheduler worker diagnostics append v121 at +11536");
    check(offsetof(struct agxw_paging_diagnostics,
                   scheduler_worker_order_failures) == 11564,
          "scheduler worker diagnostics end v121 at +11568");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_perf_phase_calls) == 11568,
          "submit phase calls append v122 at +11568");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_perf_phase_ticks) == 11648,
          "submit phase ticks begin at +11648");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_perf_device_lock_hold_segments) == 11728,
          "submit lock totals follow phase arrays at +11728");
    check(offsetof(struct agxw_paging_diagnostics,
                   completion_perf_device_lock_wait_calls) == 11744,
          "completion lock totals begin at +11744");
    check(offsetof(struct agxw_paging_diagnostics,
                   read_retention_release_ticks) == 11800,
          "completion read release ends v122 at +11808");
    check(offsetof(struct agxw_paging_diagnostics,
                   materialize_core_calls) == 11808,
          "materializer attribution appends v123 at +11808");
    check(offsetof(struct agxw_paging_diagnostics,
                   materialize_vm_clear_bytes) == 11888,
          "materializer attribution ends v123 at +11896");
    check(offsetof(struct agxw_paging_diagnostics,
                   vm_shared_publish_calls) == 11896,
          "VM shared publication attribution appends v124 at +11896");
    check(offsetof(struct agxw_paging_diagnostics,
                   vm_private_clean_fallback_pages) == 11960,
          "VM private clean attribution ends v124 at +11968");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_backing_stage_calls) == 11968,
          "backing substage calls append v125 at +11968");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_backing_stage_ticks) == 12056,
          "backing substage ticks begin at +12056");
    check(offsetof(struct agxw_paging_diagnostics,
                   heap_reserve_calls) == 12144,
          "heap reserve census begins at +12144");
    check(offsetof(struct agxw_paging_diagnostics,
                   heap_firmware_flush_calls) == 12176,
          "firmware heap flush census begins at +12176");
    check(offsetof(struct agxw_paging_diagnostics,
                   final_sync_direct_candidate_pages) == 12224,
          "final-sync direct census begins at +12224");
    check(offsetof(struct agxw_paging_diagnostics,
                   final_sync_source_calls) == 12256,
          "final-sync source calls begin at +12256");
    check(offsetof(struct agxw_paging_diagnostics,
                   final_sync_source_ticks) == 12296,
                   "final-sync source ticks end v125 at +12336");
    check(offsetof(struct agxw_paging_diagnostics,
                   read_retention_cache_lookups) == 12336,
          "read-retention cache appends v126 at +12336");
    check(offsetof(struct agxw_paging_diagnostics,
                   read_retention_cache_validation_retries) == 12432,
          "read-retention cache ends v126 at +12440");
    check(offsetof(struct agxw_paging_diagnostics,
                   create_allocation_cached_count) == 12440,
          "allocation cache-class census appends v127 at +12440");
    check(offsetof(struct agxw_paging_diagnostics,
                   create_allocation_sparse_write_combined_count) == 12464,
          "allocation cache-class census ends v127 at +12472");
    check(offsetof(struct agxw_paging_diagnostics,
                   auxiliary_rx_drain_calls) == 12472,
          "auxiliary RX census appends v128 at +12472");
    check(offsetof(struct agxw_paging_diagnostics,
                   reserved_v128) == 12532,
          "auxiliary RX census ends v128 at +12536");
    check(offsetof(struct agxw_paging_diagnostics,
                   preempt_timing_last_fence) == 12536,
          "preemption timing appends v129 at +12536");
    check(offsetof(struct agxw_paging_diagnostics,
                   last_gpu_completion_qpc) == 12600,
          "preemption timing ends v129 at +12608");
    check(offsetof(struct agxw_paging_diagnostics,
                   direct_binding_registry_publish_pages) == 12608,
          "direct-binding authority appends v130 at +12608");
    check(offsetof(struct agxw_paging_diagnostics,
                   direct_binding_physical_dedup_pages) == 12704,
          "direct-binding authority ends v130 at +12712");
    check(offsetof(struct agxw_paging_diagnostics,
                   allocation_shadow_copy_in_candidate_pages) == 12712,
          "shadow-copy epoch census appends v131 at +12712");
    check(offsetof(struct agxw_paging_diagnostics,
                   allocation_shadow_copy_epochs) == 12744,
          "shadow-copy epoch census ends v131 at +12752");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_uat_walk_cache_hits) == 12752,
          "submit resolution telemetry appends v132 at +12752");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_resolution_cache_epoch_restarts) == 12816,
          "submit resolution telemetry ends v132 at +12824");
    check(offsetof(struct agxw_paging_diagnostics,
                   direct_binding_wc_local_publications) == 12824,
          "WC publication path census appends v133 at +12824");
    check(offsetof(struct agxw_paging_diagnostics,
                   direct_binding_wc_broadcast_publications) == 12832,
          "WC publication path census ends v133 at +12840");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_va_cache_hits) == 12840,
          "submit VA cache census appends v134 at +12840");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_va_cache_lock_restarts) == 13008,
          "submit VA cache census ends v134 at +13016");
    check(offsetof(struct agxw_paging_diagnostics,
                   wc_binding_certificate_lookups) == 13016,
          "WC certificate census appends v135 at +13016");
    check(offsetof(struct agxw_paging_diagnostics,
                   wc_binding_certificate_eligibility_rejects) == 13104,
          "WC certificate census ends v135 at +13112");
    check(offsetof(struct agxw_paging_diagnostics,
                   read_range_certificate_lookups) == 13112 &&
              offsetof(struct agxw_paging_diagnostics,
                   read_range_certificate_occupancy_high_water) == 13200,
          "read-range certificate census v136 tail offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   read_retention_range_certificate_lookups) == 13208 &&
              offsetof(struct agxw_paging_diagnostics,
                   read_retention_range_certificate_stale_drops) == 13240,
          "read-retention certificate census v137 tail offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   local_segment_eligible_allocation_count) == 13248 &&
              offsetof(struct agxw_paging_diagnostics,
                   local_segment_range_rejects) == 13320,
          "native local segment census v138 tail offsets");
    check(AGXW_DISPLAY_DIRECT_V3_DIAGNOSTICS_BYTES == 488u,
          "AppleDisplay DV3D snapshot is 488 bytes");
    /* v108 appended the first-frame publication gate census. */
    check(offsetof(struct agxw_paging_diagnostics,
                   display_first_frame_held_count) == 10104,
          "display_first_frame_held_count appends v108 at +10104");
    /* v107 appended the submit-stage partition: the direct-page flush stage
     * and the two blocking waits QPC ticks could not distinguish from work. */
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_perf_read_set_flush_ticks) == 10040,
          "submit_perf_read_set_flush_ticks appends v107 at +10040");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_perf_barrier_wait_ticks) == 10072,
          "submit_perf_barrier_wait_ticks at +10072");
    /* v106 appended the vsync-retirement evidence: which interrupt type the
     * worker published, and the address the legacy payload carried. */
    check(offsetof(struct agxw_paging_diagnostics,
                   display_vsync_notify_legacy_count) == 9992,
          "display_vsync_notify_legacy_count appends v106 at +9992");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_vsync_legacy_enabled) == 10024,
          "display_vsync_legacy_enabled at +10024");
    /* v94 appended the adoption-chain discriminators and the flip-retirement
     * PA after the v93 tail. */
    check(offsetof(struct agxw_paging_diagnostics,
                   create_scanout_donor_attempts) == 8656,
          "create_scanout_donor_attempts appends v94 at +8656");
    check(offsetof(struct agxw_paging_diagnostics,
                   flip_reported_pa_high) == 8676,
          "flip_reported_pa_high terminates v94 at +8676");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_scanout_reference_kind) == 8680,
          "display_scanout_reference_kind appends v95 at +8680");
    check(offsetof(struct agxw_paging_diagnostics,
                   fullscreen_render_target_walk_status) == 8716,
          "fullscreen_render_target_walk_status terminates v95 at +8716");
    check(offsetof(struct agxw_paging_diagnostics,
                   fullscreen_render_event_count) == 8720,
          "fullscreen_render_event_count appends v96 at +8720");
    check(offsetof(struct agxw_paging_diagnostics,
                   scanout_event_count) == 9272,
          "scanout_event_count follows the extended render ring at +9272");
    check(offsetof(struct agxw_paging_diagnostics,
                   scanout_events) == 9280,
          "scanout event ring follows the render ring at +9280");
    check(offsetof(struct agxw_paging_diagnostics,
                   scanout_writeback_sample_pages) == 9632,
          "scanout writeback samples append at +9632");
    check(offsetof(struct agxw_paging_diagnostics,
                   scanout_writeback_last_page_or) == 9644,
          "scanout writeback last page terminates at +9644");
    check(offsetof(struct agxw_paging_diagnostics,
                   preempt_immediate_attempts) == 9648,
          "preempt immediate census appends at +9648");
    check(offsetof(struct agxw_paging_diagnostics,
                   preempt_deferred_successes) == 9708,
          "preempt deferred successes terminate at +9708");
    check(offsetof(struct agxw_paging_diagnostics,
                   completion_post_notify_marked) == 9712,
          "post-notify cleanup appends at +9712");
    check(offsetof(struct agxw_paging_diagnostics,
                   completion_post_notify_retire_status) == 9724,
          "post-notify cleanup status terminates at +9724");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_ddi_first_failure_entry) == 9728,
          "first rejected-submit identity appends at +9728");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_ddi_first_failure_owner_pid) == 9756,
          "first rejected-submit identity terminates at +9756");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_ddi_first_failure_plan_va_low) == 9760,
          "strict-plan failure VA appends at +9760");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_perf_qpc_frequency) == 9768,
          "count-only submission performance census appends at +9768");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_perf_writeback_ticks) == 9936,
          "count-only submission performance census terminates at +9936");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_perf_writeback_batch_attempts) == 9944,
          "ordered writeback batch proof appends at +9944");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_perf_writeback_batch_fallbacks) == 9968,
          "ordered writeback batch proof terminates at +9968");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_perf_writeback_deferred_refs) == 9976,
          "deferred write authority appends at +9976");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_perf_writeback_canonical_refs) == 9984,
          "canonical write authority terminates at +9984");
    /* v92 appended the CreateAllocation scanout-candidate census after the
     * v91 tail; v93 appended the unbound-alias NULL counter after that. */
    check(offsetof(struct agxw_paging_diagnostics,
                   create_shareable_count) == 8624,
          "create_shareable_count appends v92 at +8624");
    check(offsetof(struct agxw_paging_diagnostics,
                   create_primary_count) == 8640,
          "create_primary_count terminates v92 census at +8640");
    check(offsetof(struct agxw_paging_diagnostics,
                   alias_map_null_unbound) == 8648,
          "alias_map_null_unbound appends v93 at +8648");
    /* v91 appended the live scanout base and the alias-map failure locus
     * after the v90 tail. */
    check(offsetof(struct agxw_paging_diagnostics,
                   scanout_base_low) == 8600,
          "scanout_base_low appends v91 at +8600");
    check(offsetof(struct agxw_paging_diagnostics,
                   cdd_alias_map_fail_site) == 8620,
          "cdd_alias_map_fail_site terminates v91 at +8620");
    /* v89 appended the base-revision MPO reachability counters and the
     * scanned pitch after the v88 gate pair. */
    check(offsetof(struct agxw_paging_diagnostics,
                   mpo_check21_count) == 8560,
          "mpo_check21_count appends v89 at +8560");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_scanout_stride) == 8568,
          "display_scanout_stride appends v89 at +8568");
    /* v90 appended the flip-policy mirror and the interrupt-control
     * evidence after the v89 tail. */
    check(offsetof(struct agxw_paging_diagnostics,
                   mpo_flip_policy) == 8576,
          "mpo_flip_policy appends v90 at +8576");
    check(offsetof(struct agxw_paging_diagnostics,
                   control_interrupt_vsync_disable_count) == 8592,
          "control_interrupt_vsync_disable_count appends v90 at +8592");
    /* v88 appended the runtime diagnostics gate.  A dump that does not carry
     * diagnostics_level cannot say whether its capture fields were measured. */
    check(offsetof(struct agxw_paging_diagnostics,
                   diagnostics_level) == 8552,
          "diagnostics_level appends v88 at +8552");
    check(offsetof(struct agxw_paging_diagnostics,
                   update_driver_protection_low) == 6040,
          "UPDATE classification diagnostics append at +6040");
    check(offsetof(struct agxw_paging_diagnostics,
                   update_allocation_size_high) == 6076,
          "UPDATE allocation bounds terminate v24 at +6076");
    check(offsetof(struct agxw_paging_diagnostics,
                   allocation_fallback_capacity) == 6080,
          "fallback pool diagnostics append at +6080");
    check(offsetof(struct agxw_paging_diagnostics,
                   allocation_shadow_lookup_generation_high) == 6104,
          "fallback/lookup diagnostics terminate v25 at +6104");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_scanout_mode) == 6112,
          "direct scanout diagnostics append at +6112");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_retirement_count) == 6156,
          "direct scanout diagnostics terminate v26 at +6156");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_refresh_hz) == 6160,
          "fixed-refresh diagnostics append at +6160");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_resume_selected_fps_16_16) == 6208,
          "fixed-refresh diagnostics terminate at +6208");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_fixed_120_enabled) == 6212,
          "fixed-120 release gate terminates v27 at +6212");
    check(offsetof(struct agxw_paging_diagnostics,
                   update_effective_driver_protection_low) == 6216,
          "effective UPDATE protection appends at +6216");
    check(offsetof(struct agxw_paging_diagnostics,
                   update_protection_canonicalization_reason) == 6228,
          "USC canonicalization diagnostics terminate v28 at +6228");
    check(offsetof(struct agxw_paging_diagnostics,
                   render_fragment_attachment_count) == 6232,
          "fragment attachment diagnostics append at +6232");
    check(offsetof(struct agxw_paging_diagnostics,
                   render_fragment_attachment_word) == 6276,
          "fragment attachment bytes append at +6276");
    check(offsetof(struct agxw_paging_diagnostics,
                   reserved_v29_tail) == 6404,
          "fragment attachment diagnostics terminate v29 at +6404");
    check(offsetof(struct agxw_paging_diagnostics,
                   render_plan_command_index) == 6408,
          "render topology diagnostics append at +6408");
    check(offsetof(struct agxw_paging_diagnostics,
                   render_vertex_ring_role) == 6468,
          "vertex ring roles append at +6468");
    check(offsetof(struct agxw_paging_diagnostics,
                   render_barrier_source_owner_queue) == 6512,
          "barrier source ownership appends at +6512");
    check(offsetof(struct agxw_paging_diagnostics,
                   render_barrier_source_stamp_status) == 6552,
          "paired stamp status appends at +6552");
    check(offsetof(struct agxw_paging_diagnostics,
                   render_barrier_destination_barrier_stamp) == 6608,
          "render topology diagnostics terminate v30 at +6608");
    check(offsetof(struct agxw_paging_diagnostics,
                   tdr_recovery_attempts) == 6616,
          "in-place TDR diagnostics append at +6616");
    check(offsetof(struct agxw_paging_diagnostics,
                   tdr_recovery_restart_status) == 6688,
          "in-place TDR diagnostics terminate v31 at +6688");
    check(offsetof(struct agxw_paging_diagnostics,
                   barrier_elision_attempt_count) == 6696,
          "barrier elision diagnostics append at +6696");
    check(offsetof(struct agxw_paging_diagnostics,
                   barrier_elision_source_firmware_stamp) == 6748,
          "barrier elision diagnostics terminate v32 at +6748");
    check(offsetof(struct agxw_paging_diagnostics,
                   barrier_elision_source_token_low) == 6752,
          "barrier terminal identity appends at +6752");
    check(offsetof(struct agxw_paging_diagnostics,
                   barrier_elision_source_scheduler_fence) == 6760,
          "barrier terminal scheduler fence at +6760");
    check(offsetof(struct agxw_paging_diagnostics,
                   reserved_v33_tail) == 6764,
          "barrier terminal identity terminates v33 at +6764");
    check(offsetof(struct agxw_paging_diagnostics,
                   render_tdr_generation) == 6768 &&
              offsetof(struct agxw_paging_diagnostics,
                   render_tdr_fragment_work_tail) == 6788 &&
              offsetof(struct agxw_paging_diagnostics,
                   render_tdr_fragment_attachment_word) == 7052 &&
              offsetof(struct agxw_paging_diagnostics,
                   render_tdr_fragment_finalize_has_attachments) == 7088,
          "rolling render/TDR v34 tail offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   pnp_stop_attempts) == 7092 &&
              offsetof(struct agxw_paging_diagnostics,
                   pnp_restart_status) == 7108 &&
              offsetof(struct agxw_paging_diagnostics,
                   lifecycle_owner_polls) == 7124 &&
              offsetof(struct agxw_paging_diagnostics,
                   reserved_v35_tail) == 7128 &&
              offsetof(struct agxw_paging_diagnostics,
                   reserved_v35_alignment_tail) == 7132,
          "PnP restart v35 tail offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   hardware_completion_poll_work_requests) == 7136 &&
              offsetof(struct agxw_paging_diagnostics,
                   hardware_completion_poll_work_followup) == 7152 &&
              offsetof(struct agxw_paging_diagnostics,
                   hardware_completion_poll_work_last_status) == 7172 &&
              offsetof(struct agxw_paging_diagnostics,
                   application_completion_drain_exits) == 7188,
          "independent completion-poll v36 tail offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   scheduler_dpc_request_generation) == 7192 &&
              offsetof(struct agxw_paging_diagnostics,
                   scheduler_dpc_queue_false) == 7216 &&
              offsetof(struct agxw_paging_diagnostics,
                   scheduler_dpc_reruns) == 7236,
          "scheduler DPC request/ack v37 tail offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   scheduler_dpc_retry_attempts) == 7240 &&
              offsetof(struct agxw_paging_diagnostics,
                   scheduler_dpc_retry_fires) == 7252,
          "scheduler DPC DIRQL retry v37 tail offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   cdd_present_entries) == 7256 &&
              offsetof(struct agxw_paging_diagnostics,
                   cdd_present_last_status) == 7280 &&
              offsetof(struct agxw_paging_diagnostics,
                   cdd_present_diagnostic_refresh_status) == 7288 &&
              offsetof(struct agxw_paging_diagnostics,
                   reserved_v38_tail) == 7292,
          "CDD present v38 tail offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   cdd_present_last_reject_reason) == 7296 &&
              offsetof(struct agxw_paging_diagnostics,
                   cdd_present_last_multipass_offset) == 7328 &&
              offsetof(struct agxw_paging_diagnostics,
                   reserved_v39_tail) == 7332,
          "CDD admission v39 tail offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   cdd_present_execute_stage) == 7336 &&
              offsetof(struct agxw_paging_diagnostics,
                   cdd_present_execute_destination_state) == 7348 &&
              offsetof(struct agxw_paging_diagnostics,
                   cdd_present_execute_destination_height) == 7372 &&
              offsetof(struct agxw_paging_diagnostics,
                   cdd_present_execute_destination_resolve_status) == 7396,
          "CDD execution v40 tail offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_flip_generation_low) == 7400 &&
              offsetof(struct agxw_paging_diagnostics,
                   display_flip_dequeued_generation_low) == 7408 &&
              offsetof(struct agxw_paging_diagnostics,
                   display_flip_completed_generation_low) == 7416 &&
              offsetof(struct agxw_paging_diagnostics,
                   display_flip_last_status) == 7424,
          "display flip generation/status v41 offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_get_or_map_attempts) == 7428 &&
              offsetof(struct agxw_paging_diagnostics,
                   display_get_or_map_last_stage) == 7436 &&
              offsetof(struct agxw_paging_diagnostics,
                   display_map_scanout_attempts) == 7440 &&
              offsetof(struct agxw_paging_diagnostics,
                   display_map_scanout_last_stage) == 7448 &&
              offsetof(struct agxw_paging_diagnostics,
                   reserved_v41_tail) == 7452,
          "display map bridge v41 offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   display_compatibility_copy_attempts) == 7456 &&
              offsetof(struct agxw_paging_diagnostics,
                   display_compatibility_copy_last_status) == 7468 &&
              offsetof(struct agxw_paging_diagnostics,
                   display_compatibility_copy_last_page_index) == 7472 &&
              offsetof(struct agxw_paging_diagnostics,
                   display_compatibility_copy_last_length) == 7484,
          "display compatibility-copy v42 offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   set_root_calls) == 7488 &&
              offsetof(struct agxw_paging_diagnostics,
                   set_root_last_stage) == 7500 &&
              offsetof(struct agxw_paging_diagnostics,
                   set_root_context_low) == 7508 &&
              offsetof(struct agxw_paging_diagnostics,
                   set_root_desired_low) == 7544 &&
              offsetof(struct agxw_paging_diagnostics,
                   set_root_historical_match) == 7568 &&
              offsetof(struct agxw_paging_diagnostics,
                   set_root_mapper_status) == 7580,
          "SetRoot decision v43 offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   set_root_context_kind) == 7584 &&
              offsetof(struct agxw_paging_diagnostics,
                   set_root_device_low) == 7588 &&
              offsetof(struct agxw_paging_diagnostics,
                   set_root_device_high) == 7592 &&
              offsetof(struct agxw_paging_diagnostics,
                   set_root_device_flags) == 7596,
          "SetRoot wrapper identity v44 offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   backing_pool_lease_count) == 7832 &&
              offsetof(struct agxw_paging_diagnostics,
                   backing_pool_cached_largest_free_run) == 7856 &&
              offsetof(struct agxw_paging_diagnostics,
                   backing_pool_noncached_largest_free_run) == 7868,
          "backing-pool pressure v52 offsets");
    check(offsetof(struct agxw_paging_diagnostics,
                   create_allocation_failure_count) == 7872 &&
              offsetof(struct agxw_paging_diagnostics,
                   create_allocation_failure_status) == 7880 &&
              offsetof(struct agxw_paging_diagnostics,
                   create_allocation_failure_cache_class) == 7892,
          "CreateAllocation failure v52 offsets");
    check(AGXW_CREATE_ALLOCATION_FAILURE_FALLBACK_PROVISION == 6u &&
              AGXW_CREATE_ALLOCATION_FAILURE_ADOPT == 10u &&
              AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_RESOURCE == 11u &&
              AGXW_CREATE_ALLOCATION_FAILURE_ATOMIC_SIZE_MISMATCH == 17u &&
              AGXW_CREATE_ALLOCATION_CACHE_CACHED == 1u &&
              AGXW_CREATE_ALLOCATION_CACHE_NONCACHED == 2u,
          "CreateAllocation failure stage/cache-class v52 ABI");
    check(AGXW_SET_ROOT_STAGE_ENTRY_NOT_READY == 2u &&
              AGXW_SET_ROOT_STAGE_SUCCESS == 12u &&
              AGXW_SET_ROOT_DETAIL_HISTORY_AMBIGUOUS == 21u &&
              AGXW_SET_ROOT_DETAIL_SUCCESS_HISTORY == 27u,
          "SetRoot stage/detail v43 ABI");
    check(AGXW_DISPLAY_GET_OR_MAP_STAGE_REFERENCE_PAGES == 5u &&
              AGXW_DISPLAY_GET_OR_MAP_STAGE_MAP_SCANOUT == 6u &&
              AGXW_DISPLAY_GET_OR_MAP_STAGE_COMPLETE == 7u,
          "display GetOrMap stage ABI");
    check(AGXW_DISPLAY_MAP_SCANOUT_STAGE_CALL == 1u &&
              AGXW_DISPLAY_MAP_SCANOUT_STAGE_RETURNED == 2u &&
              AGXW_DISPLAY_MAP_SCANOUT_STAGE_COMPLETE == 3u &&
              AGXW_DISPLAY_MAP_SCANOUT_STAGE_CLEANUP_ONLY == 4u,
          "display MapScanout stage ABI");
    check(AGXW_DISPLAY_COMPAT_COPY_STAGE_FALLBACK_VALIDATE == 3u &&
              AGXW_DISPLAY_COMPAT_COPY_STAGE_FALLBACK_COPY == 4u &&
              AGXW_DISPLAY_COMPAT_COPY_STAGE_COMPLETE == 7u &&
              AGXW_DISPLAY_COMPAT_COPY_SOURCE_FALLBACK_BACKING == 1u &&
              AGXW_DISPLAY_COMPAT_COPY_SOURCE_APERTURE == 2u,
          "display compatibility-copy v42 stage/source ABI");
    check(offsetof(struct agxw_paging_diagnostics,
                   hardware_completion_poll_armed) == 5792,
          "hardware completion poll diagnostics append at +5792");
    check(offsetof(struct agxw_paging_diagnostics,
                   allocation_count) == 5760,
          "allocation-shadow diagnostics append at +5760");
    check(offsetof(struct agxw_paging_diagnostics,
                   queue_destroy_entry_count) == 1356,
          "queue destroy diagnostics append at +1356");
    check(offsetof(struct agxw_paging_diagnostics,
                   context_destroy_entry_count) == 1276,
          "teardown diagnostics append at +1276");
    check(offsetof(struct agxw_paging_diagnostics,
                   render_generation) == 1380,
          "render diagnostics append at +1380");
    check(offsetof(struct agxw_paging_diagnostics,
                   render_pointer_dva_low) == 1592,
          "render pointer DVAs begin at +1592");
    check(offsetof(struct agxw_paging_diagnostics,
                   render_vdm_word) == 1916,
          "render VDM words begin at +1916");
    check(offsetof(struct agxw_paging_diagnostics,
                   render_block_dva_low) == 2280,
          "render physical-state blocks append at +2280");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_transport_attempts) == 512,
          "publication diagnostics append at +512");
    check(offsetof(struct agxw_paging_diagnostics,
                   completion_notify_status) == 560,
          "completion notify status at +560");
    check(offsetof(struct agxw_paging_diagnostics,
                   tdr_deferred_abandon) == 564,
          "TDR deferred-abandon evidence at +564");
    check(offsetof(struct agxw_paging_diagnostics,
                   completion_message_endpoint) == 568,
          "completion Event intake evidence at +568");
    check(offsetof(struct agxw_paging_diagnostics,
                   completion_progress_status) == 620,
          "completion queue-progress status at +620");
    check(offsetof(struct agxw_paging_diagnostics,
                   completion_pipe_channel_rptr) == 636,
          "pipe-channel progress begins at +636");
    check(offsetof(struct agxw_paging_diagnostics,
                   completion_work_queue_wptr) == 684,
          "work-queue wptrs begin at +684");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_compute_helper_binary) == 696,
          "compute materialization diagnostics append at +696");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_compute_pointer_dva_low) == 732,
          "compute pointer DVAs begin at +732");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_compute_work_head) == 972,
          "compute work head begins at +972");
    check(offsetof(struct agxw_paging_diagnostics,
                   submit_compute_micro_head) == 1180,
          "compute microsequence head begins at +1180");

    /* agxw_sync must stay byte-identical to ntasi_kmd_uapi_sync so the
     * miniport's translation is a field copy. */
    check(offsetof(struct agxw_sync, sync_type) == 0, "sync.sync_type at 0");
    check(offsetof(struct agxw_sync, handle) == 4, "sync.handle at +4");
    check(offsetof(struct agxw_sync, timeline_value) == 8, "sync.timeline at +8");

    /* context_private's tail must overlay queue_create's. */
    check(offsetof(struct agxw_context_private, priority) == 8,
          "ctx.priority where queue_create.priority is");
    check(offsetof(struct agxw_context_private, usc_exec_base) == 16,
          "ctx.usc_exec_base where queue_create's is");
}

static void test_diagnostics_persistence_policy(void)
{
    check(!agxw_diagnostics_should_persist(
              AGXW_DIAG_LEVEL_OFF, AGXW_DIAG_PERSIST_SUCCESS),
          "OFF suppresses successful diagnostic persistence");
    check(!agxw_diagnostics_should_persist(
              AGXW_DIAG_LEVEL_COUNTERS, AGXW_DIAG_PERSIST_SUCCESS),
          "COUNTERS suppresses successful diagnostic persistence");
    check(agxw_diagnostics_should_persist(
              AGXW_DIAG_LEVEL_FULL, AGXW_DIAG_PERSIST_SUCCESS),
          "FULL permits successful diagnostic persistence");

    check(agxw_diagnostics_should_persist(
              AGXW_DIAG_LEVEL_OFF, AGXW_DIAG_PERSIST_FAILURE),
          "OFF preserves forced failure persistence");
    check(agxw_diagnostics_should_persist(
              AGXW_DIAG_LEVEL_COUNTERS, AGXW_DIAG_PERSIST_FAILURE),
          "COUNTERS preserves forced failure persistence");
    check(agxw_diagnostics_should_persist(
              AGXW_DIAG_LEVEL_FULL, AGXW_DIAG_PERSIST_FAILURE),
          "FULL preserves forced failure persistence");

    check(agxw_diagnostics_should_persist(
              AGXW_DIAG_LEVEL_OFF, AGXW_DIAG_PERSIST_LIFECYCLE),
          "OFF preserves lifecycle persistence");
    check(agxw_diagnostics_should_persist(
              AGXW_DIAG_LEVEL_COUNTERS, AGXW_DIAG_PERSIST_LIFECYCLE),
          "COUNTERS preserves lifecycle persistence");
    check(agxw_diagnostics_should_persist(
              AGXW_DIAG_LEVEL_FULL, AGXW_DIAG_PERSIST_LIFECYCLE),
          "FULL preserves lifecycle persistence");

    check(!agxw_diagnostics_should_persist(
              UINT32_MAX,
              (enum agxw_diagnostics_persistence_reason)UINT32_MAX),
          "unknown persistence reason fails closed");
}

static void test_pinned_constants(void)
{
    /* If any of these drift, the miniport and the AGX ABI have diverged. */
    check(AGXW_PAGE_SIZE == 16384, "UAT page is 16 KiB");
    check(AGXW_PAGE_MASK == 16383, "UAT page mask");
    check(AGXW_VA_BITS == 39, "UAT input address size is 39 bits");
    check(AGXW_PAGE_TABLE_LEVELS == 3, "UAT is 3-level");
    check(AGXW_PAGES_PER_UAT_PAGE == 4, "four WDDM pages per UAT page");
    check(AGXW_APERTURE_SEGMENT_SIZE == UINT64_C(0x40000000),
          "initial VidMm aperture is 1 GiB");
    check((AGXW_APERTURE_SEGMENT_SIZE % AGXW_WDDM_PAGE_SIZE) == 0,
          "VidMm aperture is WDDM-page aligned");
    check((AGXW_APERTURE_SEGMENT_SIZE % AGXW_PAGE_SIZE) == 0,
          "VidMm aperture is UAT-page aligned");
    check(AGXW_VM_USER_START == UINT64_C(0x4000), "vm_start");
    check(AGXW_VM_USER_END == UINT64_C(0x7fffff8000), "vm_end");
    check(AGXW_VM_KERNEL_MIN_SIZE == UINT64_C(0x20000000), "vm_kernel_min_size");
    check(AGXW_VM_KERNEL_CARVEOUT_BASE == UINT64_C(0x2000000000), "carve-out base");
    check(AGXW_PARAMS_GLOBAL_SIZE == 592, "params_global is 592 bytes");
    check(AGXW_GET_TIME_SIZE == 16, "get_time is 16 bytes");
    check(AGXW_MAX_SYNCS_PER_SUBMIT == 64, "64 syncs per submit");
    check(AGXW_MAX_CMDBUF_BYTES == 16u * 1024u * 1024u, "16 MiB cmdbuf cap");
    check(AGXW_MAX_DEVICES == 63, "63 user UAT contexts");
    check(AGXW_MAX_CONTEXTS == 256, "256 queues");
    check(AGXW_NODE_COUNT == 5,
          "five engine nodes (3D, Video Decode, Video Encode, Copy, Video Processing)");
    check(AGXW_NODE_3D == 0, "node 0 is 3D/Compute");
    check(AGXW_NODE_VIDEO_DECODE == 1, "node 1 is Video Decode");
    check(AGXW_NODE_VIDEO_ENCODE == 2, "node 2 is Video Encode");
    check(AGXW_NODE_COPY == 3, "node 3 is Copy");
    check(AGXW_NODE_VIDEO_PROCESSING == 4, "node 4 is Video Processing");
    check(sizeof(struct agxw_video_dma_private) == 24,
          "video DMA private data is 24 bytes");
    check(sizeof(struct agxw_video_complete) == 16,
          "video complete escape payload is 16 bytes");
    check(AGXW_CONTRACT_VERSION == 3,
          "contract version 3 publishes submit-private support");

    /* The user VA window must be expressible in the 39-bit space, and the
     * end must be a UAT page boundary. */
    check(AGXW_VM_USER_END <= (UINT64_C(1) << AGXW_VA_BITS), "vm_end fits 39 bits");
    check((AGXW_VM_USER_END & AGXW_PAGE_MASK) == 0, "vm_end is page aligned");
    check((AGXW_VM_USER_START & AGXW_PAGE_MASK) == 0, "vm_start is page aligned");
}

static void test_standard_allocation_descriptor(void)
{
    uint64_t descriptor = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    struct agxw_alloc_private allocation;

    check(agxw_standard_desc_pack(1920, 1080, 21, &descriptor) == 0,
          "standard allocation descriptor packs");
    check(agxw_standard_desc_unpack(descriptor, &width, &height, &format) == 0,
          "standard allocation descriptor unpacks");
    check(width == 1920 && height == 1080 && format == 21,
          "standard allocation geometry round-trips");
    check(agxw_standard_desc_pack(0, 1080, 21, &descriptor) == -1,
          "zero standard width rejected");
    check(agxw_standard_desc_pack(1, AGXW_STANDARD_DESC_DIM_MASK + 1u, 21,
                                  &descriptor) == -1,
          "oversized standard height rejected");
    check(agxw_standard_desc_pack(1, 1,
                                  AGXW_STANDARD_DESC_FORMAT_MASK + 1u,
                                  &descriptor) == -1,
          "oversized standard format rejected");
    check(agxw_standard_desc_unpack(UINT64_C(0xa600000000100001), NULL, NULL,
                                    NULL) == -1,
          "wrong standard descriptor tag rejected");

    memset(&allocation, 0, sizeof(allocation));
    allocation.version = AGXW_ALLOC_PRIVATE_VERSION;
    allocation.struct_size = sizeof(allocation);
    allocation.size = AGXW_PAGE_SIZE;
    allocation.flags = AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_SHAREABLE;
    allocation.align_log2 = AGXW_PAGE_BITS;
    check(agxw_standard_desc_pack(64, 64, 21, &allocation.reserved) == 0,
          "shareable standard descriptor prepared");
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == 0,
          "shareable standard descriptor accepted");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == 0,
          "uncached shareable primary descriptor accepted");
    allocation.flags |= AGXW_ALLOC_WRITEBACK;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "cached primary descriptor rejected");
    allocation.flags = AGXW_ALLOC_PRIMARY;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "unowned primary descriptor rejected");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                       AGXW_ALLOC_NO_CPU_MAP;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "GPU-only primary descriptor rejected");

    /* Scanout backing/adoption (bits 7/8) remains the legacy paired contract.
     * DIRECT_SCANOUT (bit 9) is the distinct one-allocation primary. */
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_SCANOUT_DONOR;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == 0,
          "shareable write-combined scanout donor accepted");
    allocation.flags |= AGXW_ALLOC_WRITEBACK;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "cached scanout donor rejected");
    allocation.flags = AGXW_ALLOC_SCANOUT_DONOR;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "non-shareable scanout donor rejected");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_SCANOUT_DONOR |
                       AGXW_ALLOC_PRIMARY;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "donor identity cannot be overloaded onto a primary");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_SCANOUT_DONOR |
                       AGXW_ALLOC_NO_CPU_MAP;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "GPU-only scanout donor rejected");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_SCANOUT_DONOR |
                       AGXW_ALLOC_PITCH_ALIGN128;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "padded-pitch scanout donor rejected");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                       AGXW_ALLOC_ADOPT_EXISTING;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == 0,
          "adopting primary accepted");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_ADOPT_EXISTING;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "non-primary adopter rejected");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                       AGXW_ALLOC_ADOPT_EXISTING | AGXW_ALLOC_PITCH_ALIGN128;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "padded-pitch adopter rejected");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_SCANOUT_DONOR |
                       AGXW_ALLOC_ADOPT_EXISTING | AGXW_ALLOC_PRIMARY;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "simultaneous donor and adopter rejected");

    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                       AGXW_ALLOC_DIRECT_SCANOUT | AGXW_ALLOC_NO_CPU_MAP;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == 0,
          "non-CPU-visible one-allocation direct scanout primary accepted");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                       AGXW_ALLOC_DIRECT_SCANOUT;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "CPU-visible direct scanout duplicate domain rejected");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_DIRECT_SCANOUT;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "direct scanout without primary rejected");
    allocation.flags = AGXW_ALLOC_PRIMARY | AGXW_ALLOC_DIRECT_SCANOUT;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "direct scanout without resource sharing rejected");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                       AGXW_ALLOC_DIRECT_SCANOUT | AGXW_ALLOC_NO_CPU_MAP |
                       AGXW_ALLOC_WRITEBACK;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "cached direct scanout rejected");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                       AGXW_ALLOC_DIRECT_SCANOUT | AGXW_ALLOC_NO_CPU_MAP |
                       AGXW_ALLOC_SCANOUT_DONOR;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "direct scanout cannot participate in donor pairing");
    allocation.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_PRIMARY |
                       AGXW_ALLOC_DIRECT_SCANOUT | AGXW_ALLOC_NO_CPU_MAP |
                       AGXW_ALLOC_ADOPT_EXISTING;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "direct scanout cannot adopt another allocation");

    allocation.flags = AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_SHAREABLE;
    allocation.flags &= ~(uint32_t)AGXW_ALLOC_SHAREABLE;
    check(agxw_alloc_private_validate(&allocation, sizeof(allocation)) == -1,
          "non-shareable standard descriptor rejected");
}

static void test_va_bindable(void)
{
    check(agxw_va_range_is_bindable(0x4000, 0x4000) == 1, "aligned range binds");
    check(agxw_va_range_is_bindable(0x4000, 0) == 0, "zero size rejected");
    check(agxw_va_range_is_bindable(0x1000, 0x4000) == 0, "4 KiB base rejected");
    check(agxw_va_range_is_bindable(0x4000, 0x1000) == 0, "4 KiB size rejected");
    check(agxw_va_range_is_bindable(0x4000, 0x3fff) == 0, "unaligned size rejected");
    /* Wrap: base is page aligned, size is page aligned, sum overflows. */
    check(agxw_va_range_is_bindable(UINT64_MAX - 0x3fff, 0x8000) == 0,
          "overflowing range rejected");
}

static void test_va_user_window(void)
{
    check(agxw_va_range_is_user(AGXW_VM_USER_START, AGXW_PAGE_SIZE) == 1,
          "first user page accepted");
    check(agxw_va_range_is_user(0, AGXW_PAGE_SIZE) == 0,
          "the null guard page is not user VA");
    check(agxw_va_range_is_user(AGXW_VM_USER_END - AGXW_PAGE_SIZE,
                                AGXW_PAGE_SIZE) == 1,
          "last user page accepted");
    check(agxw_va_range_is_user(AGXW_VM_USER_END, AGXW_PAGE_SIZE) == 0,
          "one page past vm_end rejected");

    /* The carve-out itself, and every way of straddling it. */
    check(agxw_va_range_is_user(AGXW_VM_KERNEL_CARVEOUT_BASE, AGXW_PAGE_SIZE) == 0,
          "the kernel carve-out page is refused");
    check(agxw_va_range_is_user(AGXW_VM_KERNEL_CARVEOUT_BASE - AGXW_PAGE_SIZE,
                                2 * AGXW_PAGE_SIZE) == 0,
          "a range ending inside the carve-out is refused");
    check(agxw_va_range_is_user(AGXW_VM_KERNEL_CARVEOUT_BASE,
                                2 * AGXW_PAGE_SIZE) == 0,
          "a range starting at the carve-out is refused");
    check(agxw_va_range_is_user(AGXW_VM_KERNEL_CARVEOUT_BASE - AGXW_PAGE_SIZE,
                                3 * AGXW_PAGE_SIZE) == 0,
          "a range spanning the carve-out is refused");
    /* Immediately adjacent on both sides must still be fine. */
    check(agxw_va_range_is_user(AGXW_VM_KERNEL_CARVEOUT_BASE - AGXW_PAGE_SIZE,
                                AGXW_PAGE_SIZE) == 1,
          "the page just below the carve-out is usable");
    check(agxw_va_range_is_user(AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_PAGE_SIZE,
                                AGXW_PAGE_SIZE) == 1,
          "the page just above the carve-out is usable");
}

static struct agxw_alloc_private make_alloc(void)
{
    struct agxw_alloc_private a;
    memset(&a, 0, sizeof(a));
    a.version = AGXW_ALLOC_PRIVATE_VERSION;
    a.struct_size = (uint32_t)sizeof(a);
    a.size = AGXW_PAGE_SIZE;
    a.flags = AGXW_ALLOC_WRITEBACK;
    a.align_log2 = 0;
    return a;
}

static void test_alloc_private(void)
{
    struct agxw_alloc_private a;

    a = make_alloc();
    check(agxw_alloc_private_validate(&a, sizeof(a)) == 0, "baseline alloc accepted");
    check(agxw_alloc_private_validate(NULL, sizeof(a)) == -1, "NULL alloc rejected");
    check(agxw_alloc_private_validate(&a, sizeof(a) - 1) == -1,
          "short blob rejected");

    a = make_alloc();
    a.version = AGXW_ALLOC_PRIVATE_VERSION + 1;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == -1, "bad version rejected");

    a = make_alloc();
    a.struct_size = 4;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == -1,
          "undersized struct_size rejected");

    a = make_alloc();
    a.struct_size = (uint32_t)sizeof(a) + 1;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == -1,
          "struct_size past the blob rejected");

    a = make_alloc();
    a.size = 0;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == -1, "zero size rejected");

    a = make_alloc();
    a.size = UINT64_MAX;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == -1,
          "size that overflows page rounding rejected");

    a = make_alloc();
    a.flags = 0x80000000u;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == -1,
          "unknown flag bit rejected");

    a = make_alloc();
    a.flags = AGXW_ALLOC_VM_PRIVATE | AGXW_ALLOC_SHAREABLE;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == -1,
          "VM_PRIVATE and SHAREABLE together rejected");

    /* Contract version 2 retired alloc-flag bit 3. A stale version 1 consumer
     * that still sets it must fail here, not acquire a new meaning silently. */
    a = make_alloc();
    a.flags = AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_FLAG_RETIRED_TIMESTAMP;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == -1,
          "the retired v1 timestamp alloc flag is rejected");

    a = make_alloc();
    a.align_log2 = AGXW_PAGE_BITS - 1;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == -1,
          "sub-UAT-page alignment rejected");

    a = make_alloc();
    a.align_log2 = AGXW_PAGE_BITS;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == 0,
          "exactly UAT-page alignment accepted");

    a = make_alloc();
    a.align_log2 = 64;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == -1,
          "shift-overflowing alignment rejected");

    a = make_alloc();
    a.reserved = 1;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == -1,
          "non-zero reserved rejected");

    /* Every individually-legal flag combination that is not excluded. */
    a = make_alloc();
    a.flags = AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_VM_PRIVATE;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == 0,
          "cached VM-private accepted");
    a.flags = AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_NO_CPU_MAP;
    check(agxw_alloc_private_validate(&a, sizeof(a)) == 0,
          "shareable GPU-only accepted");
}

static void test_va_protection(void)
{
    const uint64_t base = 0x100000;
    const uint64_t size = AGXW_PAGE_SIZE;

    check(agxw_va_protection_validate(0, base, size, 1) == 0,
          "a plain read-write mapping is accepted");
    check(agxw_va_protection_validate(AGXW_VAPROT_TIMESTAMP, base, size, 1) == 0,
          "a timestamp mapping is accepted");
    check(agxw_va_protection_validate(AGXW_VAPROT_SINGLE_PAGE, base, size, 1) == 0,
          "a single-page mapping is accepted");
    check(agxw_va_protection_validate(AGXW_VAPROT_USC, base, size, 1) == 0,
          "a USC mapping is accepted");

    check(agxw_va_protection_validate(UINT64_C(1) << 40, base, size, 1) == -1,
          "an unknown DriverProtection bit is rejected");

    /* Rule G1 still applies to the range carrying the protection. */
    check(agxw_va_protection_validate(0, base + 0x1000, size, 1) == -1,
          "a 4 KiB-offset mapping is rejected");
    check(agxw_va_protection_validate(0, base, 0, 1) == -1,
          "a zero-size mapping is rejected");

    /* Asahi's unbind path requires flags == 0 (file.rs:869-876); accepting
     * them would let a caller think an unmap was selective when it is not. */
    check(agxw_va_protection_validate(0, base, size, 0) == 0,
          "an unmap with no driver protection is accepted");
    check(agxw_va_protection_validate(AGXW_VAPROT_TIMESTAMP, base, size, 0) == -1,
          "an unmap carrying driver protection is rejected");

    /* SINGLE_PAGE aliases every page onto one physical page, which would make
     * every timestamp slot the same slot. */
    check(agxw_va_protection_validate(
              AGXW_VAPROT_TIMESTAMP | AGXW_VAPROT_SINGLE_PAGE, base, size, 1) == -1,
          "timestamp + single-page is rejected");
    check(agxw_va_protection_validate(
              AGXW_VAPROT_TIMESTAMP | AGXW_VAPROT_WRITE_ONLY, base, size, 1) == -1,
          "a timestamp range the CPU cannot read back is rejected");
    check(agxw_va_protection_validate(
              AGXW_VAPROT_TIMESTAMP | AGXW_VAPROT_USC, base, size, 1) == -1,
          "timestamp + USC is rejected");

    /* The retired v1 alloc-flag bit and the new VA bit are numerically the same
     * value in different namespaces. Asserted on purpose, so nobody
     * "helpfully" renumbers one to match the other. */
    check((uint64_t)AGXW_ALLOC_FLAG_RETIRED_TIMESTAMP ==
              (uint64_t)AGXW_VAPROT_TIMESTAMP,
          "the timestamp concept kept its bit number when it changed namespace");
    check((AGXW_ALLOC_FLAGS_ALL & AGXW_ALLOC_FLAG_RETIRED_TIMESTAMP) == 0,
          "the retired bit is not an accepted alloc flag");
}

static void test_handle_density(void)
{
    /* D3DKMT handles are large and sparse. The validator must NOT range-check
     * them: task #11 hit an OOM walk from exactly that assumption
     * (agx_device.c:835, agx_bo.c:245 iterating 0..max_handle). */
    check(agxw_handle_is_plausible(0) == 0, "handle 0 is the null sentinel");
    check(agxw_handle_is_plausible(1) == 1, "a small handle is plausible");
    check(agxw_handle_is_plausible(0x40000000u) == 1,
          "a ~2^30 handle is plausible -- this is the observed magnitude");
    check(agxw_handle_is_plausible(UINT32_MAX) == 1,
          "the largest handle is plausible");

    /* The object-count ceilings bound how many objects exist at once. They are
     * NOT a bound on handle values, and must never be used as one. */
    check(agxw_handle_is_plausible(AGXW_MAX_ALLOCATIONS + 1) == 1,
          "a handle above the allocation ceiling is still plausible");
    check(agxw_handle_is_plausible(AGXW_MAX_CONTEXTS + 1) == 1,
          "a handle above the context ceiling is still plausible");
}

static void test_shared_mapping(void)
{
    const uint32_t cached = AGXW_ALLOC_WRITEBACK;
    const uint32_t uncached = 0;

    /* The rule: every mapping of one allocation must agree on cacheability
     * (CONTRACT.md SS12.10.4). ARM forbids mismatched attributes for the same
     * physical address, and the symptom is stale data, not a fault. */
    check(agxw_shared_mapping_compatible(cached, 1) == 0,
          "a cached allocation mapped cached is compatible");
    check(agxw_shared_mapping_compatible(uncached, 0) == 0,
          "an uncached allocation mapped uncached is compatible");
    check(agxw_shared_mapping_compatible(cached, 0) == -1,
          "a cached allocation mapped uncached is REFUSED");
    check(agxw_shared_mapping_compatible(uncached, 1) == -1,
          "an uncached allocation mapped cached is REFUSED");

    /* Any non-zero value must behave as \"cached\", so a caller passing a raw
     * bitfield rather than a normalised 0/1 cannot silently compare unequal. */
    check(agxw_shared_mapping_compatible(cached, 2) == 0,
          "a non-normalised true value is treated as cached");

    /* Sharing and VM-privacy remain mutually exclusive: a VM_PRIVATE BO cannot
     * be bound in a second VM at all, which is what sharing requires. */
    check(agxw_shared_mapping_compatible(
              AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_SHAREABLE, 1) == 0,
          "a shareable cached allocation is mappable");
    check(agxw_shared_mapping_compatible(
              AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_FLAG_RETIRED_TIMESTAMP, 1) == -1,
          "a retired flag bit is refused here too");
}

static void test_resource_private(void)
{
    struct agxw_resource_private r;

    /* The pinned sizes are a memory-safety property (see the header): assert
     * them here too so weakening a _Static_assert still fails the gate. */
    check(AGXW_ALLOC_PRIVATE_SIZE == sizeof(struct agxw_alloc_private),
          "AGXW_ALLOC_PRIVATE_SIZE agrees with its struct");
    check(AGXW_RESOURCE_PRIVATE_SIZE == sizeof(struct agxw_resource_private),
          "AGXW_RESOURCE_PRIVATE_SIZE agrees with its struct");
    check(AGXW_ALLOC_PRIVATE_SIZE == 32, "alloc private data is 32 bytes");
    check(AGXW_RESOURCE_PRIVATE_SIZE == 16, "resource private data is 16 bytes");

    /* Size 0 is the Honeykrisp case and must be accepted, NULL included. */
    check(agxw_resource_private_validate(NULL, 0) == 0,
          "no resource-level private data is legal");

    memset(&r, 0, sizeof(r));
    r.version = AGXW_RESOURCE_PRIVATE_VERSION;
    r.struct_size = (uint32_t)sizeof(r);
    r.allocation_count = 1;
    check(agxw_resource_private_validate(&r, sizeof(r)) == 0,
          "baseline resource accepted");

    check(agxw_resource_private_validate(NULL, sizeof(r)) == -1,
          "NULL with a non-zero size rejected");
    check(agxw_resource_private_validate(&r, sizeof(r) - 1) == -1,
          "short resource blob rejected");

    r.allocation_count = 0;
    check(agxw_resource_private_validate(&r, sizeof(r)) == -1,
          "zero allocation_count rejected");
    r.allocation_count = AGXW_ATOMIC_SCANOUT_ALLOCATIONS;
    check(agxw_resource_private_validate(&r, sizeof(r)) == 0,
          "atomic donor/adopter resource accepted");
    r.allocation_count = AGXW_ATOMIC_SCANOUT_ALLOCATIONS + 1;
    check(agxw_resource_private_validate(&r, sizeof(r)) == -1,
          "more allocations than the atomic exception supports rejected");
    r.allocation_count = 1;

    r.flags = 1;
    check(agxw_resource_private_validate(&r, sizeof(r)) == -1,
          "non-zero resource flags rejected");
    r.flags = 0;

    r.version = AGXW_RESOURCE_PRIVATE_VERSION + 1;
    check(agxw_resource_private_validate(&r, sizeof(r)) == -1,
          "bad resource version rejected");
}

static void test_umd_registration(void)
{
    /* Registering one DLL at both the DX10 and DX11 runtime indices gives two
     * independent chances for one registry value. Costs nothing. */
    check((AGXW_UMD_REGISTERED_INDEX_MASK & (1u << AGXW_UMD_INDEX_DX10)) != 0,
          "the UMD is registered at the DX10 runtime index");
    check((AGXW_UMD_REGISTERED_INDEX_MASK & (1u << AGXW_UMD_INDEX_DX11)) != 0,
          "the UMD is registered at the DX11 runtime index");
    check((AGXW_UMD_REGISTERED_INDEX_MASK & (1u << AGXW_UMD_INDEX_DX12)) != 0,
          "native DX12 UMD (AuroraD3D12) is registered at index 3");
    check(AGXW_UMD_INDEX_DX9 == 0 && AGXW_UMD_INDEX_DX10 == 1 &&
              AGXW_UMD_INDEX_DX11 == 2 && AGXW_UMD_INDEX_DX12 == 3,
          "the runtime indices match KMTUMDVERSION");
}

static struct agxw_context_private make_ctx(void)
{
    struct agxw_context_private c;
    memset(&c, 0, sizeof(c));
    c.version = AGXW_CONTEXT_PRIVATE_VERSION;
    c.struct_size = (uint32_t)sizeof(c);
    c.priority = AGXW_PRIORITY_MEDIUM;
    c.usc_exec_base = 0x100000;
    return c;
}

static void test_context_private(void)
{
    struct agxw_context_private c;

    c = make_ctx();
    check(agxw_context_private_validate(&c, sizeof(c), 0, 0) == 0,
          "baseline context accepted");
    check(agxw_context_private_validate(NULL, sizeof(c), 0, 0) == -1,
          "NULL context rejected");

    c = make_ctx();
    c.priority = AGXW_PRIORITY_REALTIME;
    check(agxw_context_private_validate(&c, sizeof(c), 0, 0) == 0,
          "REALTIME priority accepted");
    c.priority = AGXW_PRIORITY_REALTIME + 1;
    check(agxw_context_private_validate(&c, sizeof(c), 0, 0) == -1,
          "out-of-range priority rejected");

    c = make_ctx();
    c.flags = AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK;
    check(agxw_context_private_validate(&c, sizeof(c), 0, 0) == 0,
          "VA interlock context flag accepted");
    c.flags = AGXW_CONTEXT_PRIVATE_FLAGS_KNOWN << 1;
    check(agxw_context_private_validate(&c, sizeof(c), 0, 0) == -1,
          "unknown context private flags rejected");

    c = make_ctx();
    c.usc_exec_base = 0x100000 + 0x1000;
    check(agxw_context_private_validate(&c, sizeof(c), 0, 0) == -1,
          "unaligned usc_exec_base rejected");

    c = make_ctx();
    c.usc_exec_base = 0;
    check(agxw_context_private_validate(&c, sizeof(c), 0, 0) == -1,
          "usc_exec_base in the null guard rejected");

    c = make_ctx();
    c.usc_exec_base = AGXW_VM_KERNEL_CARVEOUT_BASE;
    check(agxw_context_private_validate(&c, sizeof(c), 0, 0) == -1,
          "usc_exec_base on the kernel carve-out rejected");

    /* Window containment. */
    c = make_ctx();
    check(agxw_context_private_validate(&c, sizeof(c), 0x100000, 0x100000) == 0,
          "usc_exec_base inside its reservation accepted");
    check(agxw_context_private_validate(&c, sizeof(c), 0x200000, 0x100000) == -1,
          "usc_exec_base below its reservation rejected");
    check(agxw_context_private_validate(&c, sizeof(c), 0x4000, 0x4000) == -1,
          "usc_exec_base above its reservation rejected");
    /* Exactly at the top edge is outside a half-open window. */
    check(agxw_context_private_validate(&c, sizeof(c), 0x80000, 0x80000) == -1,
          "usc_exec_base at the exclusive end rejected");
}

static void test_submit_private(void)
{
    struct agxw_submit_private s;
    unsigned char blob[sizeof(struct agxw_submit_private) +
                       AGXW_MAX_SYNCS_PER_SUBMIT * sizeof(struct agxw_sync)];
    struct agxw_submit_private *p = (struct agxw_submit_private *)blob;
    struct {
        struct agxw_submit_private_v3 header;
        struct agxw_submit_read_range ranges[2];
    } v3;
    struct {
        struct agxw_submit_private_v4 header;
        struct agxw_submit_read_range ranges[2];
        struct agxw_submit_fence_dependency dependencies[2];
    } v4;
    struct {
        struct agxw_submit_private_v5 header;
        struct agxw_submit_read_range read_ranges[2];
        struct agxw_submit_read_range clean_ranges[2];
    } v5;

    memset(&s, 0, sizeof(s));
    s.version = AGXW_SUBMIT_PRIVATE_VERSION_V2;
    s.struct_size = (uint32_t)sizeof(s);

    check(agxw_submit_private_validate(&s, sizeof(s)) == 0,
          "submit with no syncs accepted");
    check(agxw_submit_private_validate(NULL, sizeof(s)) == -1,
          "NULL submit rejected");

    s.flags = AGXW_SUBMIT_FLAGS_ALL << 1;
    check(agxw_submit_private_validate(&s, sizeof(s)) == -1,
          "unknown submit flags rejected");
    s.flags = AGXW_SUBMIT_WRITE_SET_COMPLETE;
    check(agxw_submit_private_validate(&s, sizeof(s)) == 0,
          "version 2 exact write-set declaration accepted");
    s.version = AGXW_SUBMIT_PRIVATE_VERSION_V1;
    check(agxw_submit_private_validate(&s, sizeof(s)) == -1,
          "version 1 keeps the flags word MBZ");
    s.flags = 0;
    check(agxw_submit_private_validate(&s, sizeof(s)) == 0,
          "version 1 zero flags remain backward compatible");
    s.version = AGXW_SUBMIT_PRIVATE_VERSION_V2;

    /* Contract version 1 must refuse input syncs rather than drop them. */
    s.in_sync_count = 1;
    check(agxw_submit_private_validate(&s, sizeof(s)) == -1,
          "in_sync_count != 0 refused in contract v1");
    s.in_sync_count = 0;

    memset(blob, 0, sizeof(blob));
    *p = s;
    p->out_sync_count = AGXW_MAX_SYNCS_PER_SUBMIT;
    check(agxw_submit_private_validate(p, (uint32_t)sizeof(blob)) == 0,
          "the maximum sync count fits exactly");

    p->out_sync_count = AGXW_MAX_SYNCS_PER_SUBMIT + 1;
    check(agxw_submit_private_validate(p, (uint32_t)sizeof(blob)) == -1,
          "one sync over the cap rejected");

    p->out_sync_count = AGXW_MAX_SYNCS_PER_SUBMIT;
    check(agxw_submit_private_validate(p, (uint32_t)sizeof(blob) - 1) == -1,
          "a blob one byte short of its own sync array rejected");

    /* out_sync_count large enough that count * sizeof(sync) would overflow a
     * 32-bit product; the validator promotes to 64-bit before multiplying. */
    p->out_sync_count = 0xFFFFFFFFu;
    check(agxw_submit_private_validate(p, (uint32_t)sizeof(blob)) == -1,
          "a sync count that would overflow 32-bit arithmetic is rejected");

    memset(&v3, 0, sizeof(v3));
    v3.header.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V3;
    v3.header.base.struct_size = (uint32_t)sizeof(v3.header);
    v3.header.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE;
    v3.header.read_range_count = 2u;
    v3.ranges[0].gpu_va = UINT64_C(0x1500000000);
    v3.ranges[0].length = UINT64_C(0x4000);
    v3.ranges[1].gpu_va = UINT64_C(0x1500010000);
    v3.ranges[1].length = UINT64_C(0x10000);
    check(agxw_submit_private_validate(
              &v3.header.base, (uint32_t)sizeof(v3)) == 0,
          "version 3 canonical complete CPU read set accepted");
    check(agxw_submit_private_derived_sync_mode(&v3.header.base) ==
              AGXW_SUBMIT_INPUT_SYNC_PUBLISH,
          "version 3 derived ranges retain publication");
    v3.header.base.flags = 0u;
    check(agxw_submit_private_validate(
              &v3.header.base, (uint32_t)sizeof(v3)) == -1,
          "version 3 missing read-set completeness fails closed");
    v3.header.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE;
    v3.ranges[1].gpu_va = v3.ranges[0].gpu_va + 0x2000u;
    check(agxw_submit_private_validate(
              &v3.header.base, (uint32_t)sizeof(v3)) == -1,
          "version 3 overlapping ranges rejected");
    v3.ranges[1].gpu_va = UINT64_C(0x1500010000);
    v3.header.read_range_count = AGXW_MAX_READ_RANGES_PER_SUBMIT + 1u;
    check(agxw_submit_private_validate(
              &v3.header.base, (uint32_t)sizeof(v3)) == -1,
          "version 3 range count is bounded");
    v3.header.read_range_count = 2u;
    check(agxw_submit_private_validate(
              &v3.header.base, (uint32_t)sizeof(v3) - 1u) == -1,
          "version 3 truncated range vector rejected");

    memset(&v4, 0, sizeof(v4));
    v4.header.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V4;
    v4.header.base.struct_size = (uint32_t)sizeof(v4.header);
    v4.header.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE;
    v4.header.read_range_count = 2u;
    v4.header.fence_dependency_count = 2u;
    v4.ranges[0].gpu_va = UINT64_C(0x1500000000);
    v4.ranges[0].length = UINT64_C(0x4000);
    v4.ranges[1].gpu_va = UINT64_C(0x1500010000);
    v4.ranges[1].length = UINT64_C(0x10000);
    v4.dependencies[0].current_gpu_va = UINT64_C(0x1500100000);
    v4.dependencies[0].monitored_gpu_va = UINT64_C(0x1500100008);
    v4.dependencies[0].value = UINT64_C(0x123456789abcdef0);
    v4.dependencies[0].flags = AGXW_SUBMIT_FENCE_WAIT;
    v4.dependencies[1].current_gpu_va = UINT64_C(0x1500104000);
    v4.dependencies[1].monitored_gpu_va = UINT64_C(0x1500104008);
    v4.dependencies[1].value = 9u;
    v4.dependencies[1].flags = AGXW_SUBMIT_FENCE_SIGNAL |
                               AGXW_SUBMIT_FENCE_BOTTOM_OF_PIPE;
    check(agxw_submit_private_validate(
              &v4.header.base, (uint32_t)sizeof(v4)) == 0,
          "version 4 canonical D3D12 wait and signal accepted");
    check(agxw_submit_private_derived_sync_mode(&v4.header.base) ==
              AGXW_SUBMIT_INPUT_SYNC_PUBLISH,
          "version 4 derived ranges retain publication");
    check(agxw_submit_private_read_range_count(&v4.header.base) == 2u,
          "version 4 exact read-range count is visible");
    check(agxw_submit_private_fence_dependencies(&v4.header.base) ==
              &v4.dependencies[0],
          "version 4 dependency vector follows the read ranges");

    v4.dependencies[0].flags = AGXW_SUBMIT_FENCE_SIGNAL;
    v4.dependencies[1].flags = AGXW_SUBMIT_FENCE_WAIT;
    check(agxw_submit_private_validate(
              &v4.header.base, (uint32_t)sizeof(v4)) == -1,
          "version 4 rejects waits after the signal suffix");
    v4.dependencies[0].flags = AGXW_SUBMIT_FENCE_WAIT;
    v4.dependencies[1].flags = AGXW_SUBMIT_FENCE_SIGNAL;

    v4.dependencies[0].current_gpu_va++;
    check(agxw_submit_private_validate(
              &v4.header.base, (uint32_t)sizeof(v4)) == -1,
          "version 4 rejects an unaligned current fence value");
    v4.dependencies[0].current_gpu_va--;
    v4.dependencies[0].reserved = 1u;
    check(agxw_submit_private_validate(
              &v4.header.base, (uint32_t)sizeof(v4)) == -1,
          "version 4 keeps dependency reserved fields MBZ");
    v4.dependencies[0].reserved = 0u;
    v4.dependencies[0].flags = AGXW_SUBMIT_FENCE_WAIT |
                               AGXW_SUBMIT_FENCE_SIGNAL;
    check(agxw_submit_private_validate(
              &v4.header.base, (uint32_t)sizeof(v4)) == -1,
          "version 4 requires exactly one dependency operation");
    v4.dependencies[0].flags = AGXW_SUBMIT_FENCE_WAIT;
    check(agxw_submit_private_validate(
              &v4.header.base, (uint32_t)sizeof(v4) - 1u) == -1,
          "version 4 truncated dependency vector rejected");
    v4.header.fence_dependency_count =
        AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT + 1u;
    check(agxw_submit_private_validate(
              &v4.header.base, (uint32_t)sizeof(v4)) == -1,
          "version 4 dependency count is bounded");

    memset(&v5, 0, sizeof(v5));
    v5.header.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V5;
    v5.header.base.struct_size = (uint32_t)sizeof(v5.header);
    v5.header.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE |
                           AGXW_SUBMIT_CLEAN_SET_COMPLETE;
    v5.header.read_range_count = 2u;
    v5.header.clean_range_count = 2u;
    v5.read_ranges[0].gpu_va = UINT64_C(0x1500000000);
    v5.read_ranges[0].length = UINT64_C(0x10000);
    v5.read_ranges[1].gpu_va = UINT64_C(0x1500020000);
    v5.read_ranges[1].length = UINT64_C(0x10000);
    v5.clean_ranges[0].gpu_va = UINT64_C(0x1500004000);
    v5.clean_ranges[0].length = UINT64_C(0x4000);
    v5.clean_ranges[1].gpu_va = UINT64_C(0x1500028000);
    v5.clean_ranges[1].length = UINT64_C(0x4000);
    check(agxw_submit_private_validate(
              &v5.header.base, (uint32_t)sizeof(v5)) == 0,
          "version 5 independent canonical read and clean sets accepted");
    check(!agxw_submit_private_host_writes_released(&v5.header.base),
          "version 5 without a producer barrier keeps broadcast publication");
    v5.header.base.flags |= AGXW_SUBMIT_HOST_WRITES_RELEASED;
    check(agxw_submit_private_validate(
              &v5.header.base, (uint32_t)sizeof(v5)) == 0 &&
          agxw_submit_private_host_writes_released(&v5.header.base),
          "version 5 accepts an exact producer release proof");
    check(agxw_submit_private_derived_sync_mode(&v5.header.base) ==
              AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY,
          "version 5 complete clean set makes derived ranges validate-only");
    check(agxw_submit_derived_page_action(
              AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY,
              AGXW_SUBMIT_DIRECT_PROBE_MATCH) ==
              AGXW_SUBMIT_INPUT_PAGE_VALIDATED,
          "v5 exact direct binding skips duplicate publication");
    check(agxw_submit_derived_page_action(
              AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY,
              AGXW_SUBMIT_DIRECT_PROBE_MISSING) ==
              AGXW_SUBMIT_INPUT_PAGE_SHADOW_FALLBACK,
          "v5 direct registry miss retains shadow-copy fallback");
    check(agxw_submit_derived_page_action(
              AGXW_SUBMIT_INPUT_SYNC_VALIDATE_ONLY,
              AGXW_SUBMIT_DIRECT_PROBE_INVALID) ==
              AGXW_SUBMIT_INPUT_PAGE_REJECT,
          "v5 stale or conflicting direct binding fails closed");
    check(agxw_submit_derived_page_action(
              AGXW_SUBMIT_INPUT_SYNC_PUBLISH,
              AGXW_SUBMIT_DIRECT_PROBE_MATCH) ==
              AGXW_SUBMIT_INPUT_PAGE_PUBLISH,
          "legacy direct binding retains full publication");
    check(agxw_submit_private_read_ranges(&v5.header.base) ==
              &v5.read_ranges[0] &&
          agxw_submit_private_clean_ranges(&v5.header.base) ==
              &v5.clean_ranges[0],
          "version 5 vector layout is read then clean");
    v5.header.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE;
    check(agxw_submit_private_validate(
              &v5.header.base, (uint32_t)sizeof(v5)) == -1,
          "version 5 missing complete clean set fails closed");
    check(agxw_submit_private_derived_sync_mode(&v5.header.base) ==
              AGXW_SUBMIT_INPUT_SYNC_PUBLISH,
          "malformed version 5 retains conservative publication");
    v5.header.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE |
                           AGXW_SUBMIT_CLEAN_SET_COMPLETE;
    v5.header.base.flags |= UINT32_C(0x80000000);
    check(agxw_submit_private_derived_sync_mode(&v5.header.base) ==
              AGXW_SUBMIT_INPUT_SYNC_PUBLISH,
          "unknown version 5 flags cannot select validate-only mode");
    v5.header.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE |
                           AGXW_SUBMIT_CLEAN_SET_COMPLETE;
    v5.clean_ranges[1].gpu_va = v5.clean_ranges[0].gpu_va;
    check(agxw_submit_private_validate(
              &v5.header.base, (uint32_t)sizeof(v5)) == -1,
          "version 5 overlapping clean ranges rejected");
    v5.clean_ranges[1].gpu_va = UINT64_C(0x1500040000);
    check(agxw_submit_private_validate(
              &v5.header.base, (uint32_t)sizeof(v5)) == -1,
          "version 5 clean range outside retained read set rejected");
    v5.clean_ranges[1].gpu_va = UINT64_C(0x1500028000);
    v5.header.clean_range_count = AGXW_MAX_READ_RANGES_PER_SUBMIT + 1u;
    check(agxw_submit_private_validate(
              &v5.header.base, (uint32_t)sizeof(v5)) == -1,
          "version 5 clean range count is bounded");
    v5.header.clean_range_count = 2u;
    check(agxw_submit_private_validate(
              &v5.header.base, (uint32_t)sizeof(v5) - 1u) == -1,
          "version 5 truncated clean vector rejected");
    check(agxw_submit_private_derived_sync_mode(NULL) ==
              AGXW_SUBMIT_INPUT_SYNC_PUBLISH,
          "missing submit metadata retains conservative publication");
}

static void test_escape(void)
{
    unsigned char blob[sizeof(struct agxw_escape_header) + AGXW_PARAMS_GLOBAL_SIZE];
    struct agxw_escape_header *e = (struct agxw_escape_header *)blob;
    uint32_t required = 0;

    memset(blob, 0, sizeof(blob));
    e->magic = AGXW_ESCAPE_MAGIC;
    e->version = AGXW_ESCAPE_VERSION;
    e->op = AGXW_ESC_GET_PARAMS;
    e->payload_size = AGXW_PARAMS_GLOBAL_SIZE;

    check(agxw_escape_validate(e, (uint32_t)sizeof(blob), &required) == 0,
          "GET_PARAMS escape accepted");
    check(required == AGXW_PARAMS_GLOBAL_SIZE, "GET_PARAMS payload is 592");

    check(agxw_escape_validate(NULL, (uint32_t)sizeof(blob), &required) == -1,
          "NULL escape rejected");
    check(agxw_escape_validate(e, (uint32_t)sizeof(blob), NULL) == -1,
          "NULL out-param rejected");
    check(agxw_escape_validate(e, (uint32_t)sizeof(blob) - 1, &required) == -1,
          "a blob too small for the payload rejected");

    e->magic = 0;
    check(agxw_escape_validate(e, (uint32_t)sizeof(blob), &required) == -1,
          "wrong magic rejected");
    e->magic = AGXW_ESCAPE_MAGIC;

    e->version = AGXW_ESCAPE_VERSION + 1;
    check(agxw_escape_validate(e, (uint32_t)sizeof(blob), &required) == -1,
          "wrong version rejected");
    e->version = AGXW_ESCAPE_VERSION;

    e->reserved = 1;
    check(agxw_escape_validate(e, (uint32_t)sizeof(blob), &required) == -1,
          "non-zero reserved rejected");
    e->reserved = 0;

    e->op = AGXW_ESC_OP_COUNT;
    check(agxw_escape_validate(e, (uint32_t)sizeof(blob), &required) == -1,
          "unknown op rejected");

    e->op = AGXW_ESC_GET_PARAMS;
    e->payload_size = AGXW_PARAMS_GLOBAL_SIZE - 1;
    check(agxw_escape_validate(e, (uint32_t)sizeof(blob), &required) == -1,
          "a GET_PARAMS payload of the wrong size rejected");

    e->op = AGXW_ESC_GET_TIME;
    e->payload_size = AGXW_GET_TIME_SIZE;
    check(agxw_escape_validate(e, (uint32_t)sizeof(blob), &required) == 0,
          "GET_TIME escape accepted");
    check(required == AGXW_GET_TIME_SIZE, "GET_TIME payload is 16");

    /* A GET_TIME payload sized like GET_PARAMS must not be waved through. */
    e->payload_size = AGXW_PARAMS_GLOBAL_SIZE;
    check(agxw_escape_validate(e, (uint32_t)sizeof(blob), &required) == -1,
          "GET_TIME with a GET_PARAMS-sized payload rejected");

    e->op = AGXW_ESC_VIDEO_COMPLETE;
    e->payload_size = (uint32_t)sizeof(struct agxw_video_complete);
    check(agxw_escape_validate(e, (uint32_t)sizeof(blob), &required) == 0,
          "VIDEO_COMPLETE escape accepted");
    check(required == sizeof(struct agxw_video_complete),
          "VIDEO_COMPLETE payload is 16");

    e->payload_size = (uint32_t)sizeof(struct agxw_video_complete) - 1u;
    check(agxw_escape_validate(e, (uint32_t)sizeof(blob), &required) == -1,
          "VIDEO_COMPLETE wrong payload size rejected");

    {
        struct agxw_video_complete vc;
        uint32_t node;

        check(agxw_video_complete_validate(NULL) == -1,
              "NULL video_complete rejected");
        for (node = 1u; node < AGXW_NODE_COUNT; node++) {
            vc.node_ordinal = node;
            vc.flags = 0u;
            vc.tag = 0x100u + node;
            check(agxw_video_complete_validate(&vc) == 0,
                  "auxiliary node video_complete accepted");
        }
        vc.node_ordinal = AGXW_NODE_3D;
        vc.flags = 0u;
        vc.tag = 1u;
        check(agxw_video_complete_validate(&vc) == -1,
              "node 0 rejected by video_complete");
        vc.node_ordinal = AGXW_NODE_COUNT;
        check(agxw_video_complete_validate(&vc) == -1,
              "out-of-range node rejected by video_complete");
        vc.node_ordinal = AGXW_NODE_VIDEO_DECODE;
        vc.flags = 1u;
        check(agxw_video_complete_validate(&vc) == -1,
              "non-zero flags rejected by video_complete");
        vc.flags = 0u;
        vc.tag = 0u;
        check(agxw_video_complete_validate(&vc) == -1,
              "zero tag rejected by video_complete");
    }
}

static void test_clean_set_proof(void)
{
    struct {
        struct agxw_submit_private_v5 header;
        struct agxw_submit_read_range read_ranges[2];
        struct agxw_submit_read_range clean_ranges[3];
    } packet, other;
    struct agxw_submit_clean_set_proof proof;
    const uintptr_t vm = (uintptr_t)UINT64_C(0x12345000);
    const uint64_t generation = UINT64_C(0x55);
    const uint64_t ttbat = UINT64_C(0x90000000);

    memset(&packet, 0, sizeof(packet));
    packet.header.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V5;
    packet.header.base.struct_size = (uint32_t)sizeof(packet.header);
    packet.header.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE |
                               AGXW_SUBMIT_CLEAN_SET_COMPLETE |
                               AGXW_SUBMIT_HOST_WRITES_RELEASED;
    packet.header.read_range_count = 2u;
    packet.header.clean_range_count = 3u;
    packet.read_ranges[0].gpu_va = UINT64_C(0x1500000000);
    packet.read_ranges[0].length = UINT64_C(0x10000);
    packet.read_ranges[1].gpu_va = UINT64_C(0x1500020000);
    packet.read_ranges[1].length = UINT64_C(0x20000);
    packet.clean_ranges[0].gpu_va = UINT64_C(0x1500004000);
    packet.clean_ranges[0].length = UINT64_C(0x4000);
    packet.clean_ranges[1].gpu_va = UINT64_C(0x1500008000);
    packet.clean_ranges[1].length = UINT64_C(0x4000);
    packet.clean_ranges[2].gpu_va = UINT64_C(0x1500028000);
    packet.clean_ranges[2].length = UINT64_C(0x4000);
    check(agxw_submit_private_validate(
              &packet.header.base, (uint32_t)sizeof(packet)) == 0,
          "clean-set proof fixture is valid strict v5 metadata");
    check(agxw_submit_clean_set_proof_arm(
              &proof, &packet.header.base, vm, generation, ttbat, 3u, 1) == 0 &&
              proof.armed == 1u,
          "a synchronized strict v5 vector arms its VM-epoch proof");
    check(agxw_submit_clean_set_proof_covers(
              &proof, &packet.header.base, vm, generation, ttbat, 3u,
              UINT64_C(0x1500004000), UINT64_C(0x4000)) == 1,
          "proof covers an exact clean range");
    check(agxw_submit_clean_set_proof_covers(
              &proof, &packet.header.base, vm, generation, ttbat, 3u,
              UINT64_C(0x1500005000), UINT64_C(0x6000)) == 1,
          "proof joins contiguous clean ranges without a page walk");
    check(agxw_submit_clean_set_proof_covers(
              &proof, &packet.header.base, vm, generation, ttbat, 3u,
              UINT64_C(0x1500000000), UINT64_C(0x4000)) == 0,
          "read-only bytes outside the clean vector take exact fallback");
    check(agxw_submit_clean_set_proof_covers(
              &proof, &packet.header.base, vm, generation, ttbat, 3u,
              UINT64_C(0x1500008000), UINT64_C(0x20000)) == 0,
          "a range crossing a clean-set gap takes exact fallback");
    check(agxw_submit_clean_set_proof_covers(
              &proof, &packet.header.base, vm, generation + 1u, ttbat, 3u,
              UINT64_C(0x1500004000), UINT64_C(0x1000)) == 0 &&
          agxw_submit_clean_set_proof_covers(
              &proof, &packet.header.base, vm + 1u, generation, ttbat, 3u,
              UINT64_C(0x1500004000), UINT64_C(0x1000)) == 0 &&
          agxw_submit_clean_set_proof_covers(
              &proof, &packet.header.base, vm, generation, ttbat + 0x4000u, 3u,
              UINT64_C(0x1500004000), UINT64_C(0x1000)) == 0 &&
          agxw_submit_clean_set_proof_covers(
              &proof, &packet.header.base, vm, generation, ttbat, 4u,
              UINT64_C(0x1500004000), UINT64_C(0x1000)) == 0,
          "every VM-epoch key mismatch takes exact fallback");
    memcpy(&other, &packet, sizeof(other));
    check(agxw_submit_clean_set_proof_covers(
              &proof, &other.header.base, vm, generation, ttbat, 3u,
              UINT64_C(0x1500004000), UINT64_C(0x1000)) == 0,
          "proof cannot validate a different submit packet");

    packet.header.base.flags &= ~AGXW_SUBMIT_HOST_WRITES_RELEASED;
    check(agxw_submit_clean_set_proof_covers(
              &proof, &packet.header.base, vm, generation, ttbat, 3u,
              UINT64_C(0x1500004000), UINT64_C(0x1000)) == 0,
          "revoked producer release takes exact fallback");
    check(agxw_submit_clean_set_proof_arm(
              &proof, &packet.header.base, vm, generation, ttbat, 3u, 1) == -1 &&
              proof.armed == 0u,
          "a missing producer release clears an earlier proof");

    packet.header.base.flags |= AGXW_SUBMIT_HOST_WRITES_RELEASED;
    check(agxw_submit_clean_set_proof_arm(
              &proof, &packet.header.base, vm, generation, ttbat, 3u, 0) == -1 &&
              proof.armed == 0u,
          "one unmapped clean page prevents proof arming");
}

static void test_page_conversion(void)
{
    uint64_t index = 0;
    uint64_t count = 0;

    check(agxw_wddm_pages_to_uat_pages(0, 4, &index, &count) == 0,
          "one UAT page converts");
    check(index == 0 && count == 1, "0..4 WDDM pages is UAT page 0, count 1");

    check(agxw_wddm_pages_to_uat_pages(8, 12, &index, &count) == 0,
          "an offset range converts");
    check(index == 2 && count == 3, "8..20 WDDM pages is UAT page 2, count 3");

    check(agxw_wddm_pages_to_uat_pages(0, 0, &index, &count) == -1,
          "zero size rejected");
    check(agxw_wddm_pages_to_uat_pages(1, 4, &index, &count) == -1,
          "an offset off a UAT boundary is rejected");
    check(agxw_wddm_pages_to_uat_pages(0, 3, &index, &count) == -1,
          "a size off a UAT boundary is rejected");
    check(agxw_wddm_pages_to_uat_pages(0, 4, NULL, &count) == -1,
          "NULL index out-param rejected");
    check(agxw_wddm_pages_to_uat_pages(0, 4, &index, NULL) == -1,
          "NULL count out-param rejected");
    check(agxw_wddm_pages_to_uat_pages(UINT64_MAX - 3, 4, &index, &count) == -1,
          "an overflowing page range is rejected");

    /* The largest legal extent: the whole 39-bit space in WDDM pages. */
    check(agxw_wddm_pages_to_uat_pages(
              0, (UINT64_C(1) << AGXW_VA_BITS) / AGXW_WDDM_PAGE_SIZE, &index,
              &count) == 0,
          "the full 39-bit space converts");
    check(count == (UINT64_C(1) << AGXW_VA_BITS) / AGXW_PAGE_SIZE,
          "the full space is 2^25 UAT pages");
    check(agxw_wddm_pages_to_uat_pages(
              4, (UINT64_C(1) << AGXW_VA_BITS) / AGXW_WDDM_PAGE_SIZE, &index,
              &count) == -1,
          "one UAT page past the 39-bit space is rejected");
}

static void account_perf_interval(
    const struct agxw_perf_interval *interval,
    uint64_t calls[AGXW_SUBMIT_PERF_PHASE_COUNT],
    uint64_t ticks[AGXW_SUBMIT_PERF_PHASE_COUNT])
{
    check(interval != NULL &&
              interval->phase < AGXW_SUBMIT_PERF_PHASE_COUNT,
          "performance interval names a valid phase");
    ticks[interval->phase] += interval->ticks;
    calls[interval->phase] += interval->first_sample;
}

static void test_perf_attribution(void)
{
    struct agxw_perf_scope scope;
    struct agxw_perf_scope before_failure;
    struct agxw_perf_interval interval;
    struct agxw_perf_interval unchanged;
    uint64_t calls[AGXW_SUBMIT_PERF_PHASE_COUNT];
    uint64_t ticks[AGXW_SUBMIT_PERF_PHASE_COUNT];
    uint64_t elapsed = UINT64_MAX;
    uint32_t index;

    memset(&scope, 0, sizeof(scope));
    memset(&interval, 0, sizeof(interval));
    memset(calls, 0, sizeof(calls));
    memset(ticks, 0, sizeof(ticks));

    check(agxw_perf_elapsed(10u, 25u, &elapsed) == 0 && elapsed == 15u,
          "QPC elapsed accepts a monotonic interval");
    check(agxw_perf_elapsed(25u, 24u, &elapsed) == -1 && elapsed == 15u,
          "QPC elapsed rejects a backwards clock without changing output");
    check(agxw_perf_elapsed(0u, UINT64_MAX, &elapsed) == 0 &&
              elapsed == UINT64_MAX,
          "QPC elapsed preserves the full unsigned range");
    check(agxw_perf_elapsed(0u, 1u, NULL) == -1,
          "QPC elapsed rejects a NULL output");

    check(agxw_perf_scope_begin(
              &scope, 100u, AGXW_SUBMIT_PERF_PHASE_SETUP) == 0,
          "performance scope begins in setup");
#define TRANSITION(Now, Next)                                                \
    do {                                                                      \
        check(agxw_perf_scope_transition(                                    \
                  &scope, (Now), (Next), &interval) == 0,                    \
              "performance scope accepts a monotonic phase transition");   \
        account_perf_interval(&interval, calls, ticks);                      \
    } while (0)
    TRANSITION(110u, AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_WAIT);
    TRANSITION(125u, AGXW_SUBMIT_PERF_PHASE_PREFLIGHT_PLAN);
    TRANSITION(200u, AGXW_SUBMIT_PERF_PHASE_BACKING_RETENTION);
    TRANSITION(230u, AGXW_SUBMIT_PERF_PHASE_SHADOW_GATE_WAIT);
    TRANSITION(250u, AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_REACQUIRE_WAIT);
    TRANSITION(260u, AGXW_SUBMIT_PERF_PHASE_BACKING_RETENTION);
    TRANSITION(300u, AGXW_SUBMIT_PERF_PHASE_FINAL_SYNC);
#undef TRANSITION

    before_failure = scope;
    unchanged.ticks = UINT64_C(0x1111111111111111);
    unchanged.phase = UINT32_C(0x22222222);
    unchanged.first_sample = UINT32_C(0x33333333);
    interval = unchanged;
    check(agxw_perf_scope_transition(
              &scope, 299u, AGXW_SUBMIT_PERF_PHASE_MATERIALIZATION,
              &interval) == -1,
          "performance scope rejects a backwards transition");
    check(memcmp(&scope, &before_failure, sizeof(scope)) == 0 &&
              memcmp(&interval, &unchanged, sizeof(interval)) == 0,
          "a rejected backwards transition changes no state");
    check(agxw_perf_scope_transition(
              &scope, 301u, AGXW_SUBMIT_PERF_PHASE_COUNT,
              &interval) == -1,
          "performance scope rejects an invalid next phase");
    check(memcmp(&scope, &before_failure, sizeof(scope)) == 0,
          "an invalid phase changes no scope state");

#define TRANSITION(Now, Next)                                                \
    do {                                                                      \
        check(agxw_perf_scope_transition(                                    \
                  &scope, (Now), (Next), &interval) == 0,                    \
              "performance scope resumes after a rejected transition");    \
        account_perf_interval(&interval, calls, ticks);                      \
    } while (0)
    TRANSITION(360u, AGXW_SUBMIT_PERF_PHASE_MATERIALIZATION);
    TRANSITION(390u, AGXW_SUBMIT_PERF_PHASE_PUBLICATION);
    TRANSITION(440u, AGXW_SUBMIT_PERF_PHASE_CLEANUP);
#undef TRANSITION
    check(agxw_perf_scope_finish(&scope, 500u, &interval) == 0,
          "performance scope finishes cleanup");
    account_perf_interval(&interval, calls, ticks);
    check(agxw_perf_scope_finish(&scope, 501u, &interval) == -1,
          "performance scope cannot finish twice");

    for (index = 0u; index < AGXW_SUBMIT_PERF_PHASE_COUNT; index++) {
        check(calls[index] == 1u,
              "each visited phase counts one submit, not interval entries");
    }
    check(ticks[AGXW_SUBMIT_PERF_PHASE_SETUP] == 10u,
          "setup owns its exact interval");
    check(ticks[AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_WAIT] == 15u,
          "initial lock wait owns its exact interval");
    check(ticks[AGXW_SUBMIT_PERF_PHASE_PREFLIGHT_PLAN] == 75u,
          "preflight and plan own their exact interval");
    check(ticks[AGXW_SUBMIT_PERF_PHASE_BACKING_RETENTION] == 70u,
          "split backing intervals accumulate under one submit call");
    check(ticks[AGXW_SUBMIT_PERF_PHASE_SHADOW_GATE_WAIT] == 20u,
          "shadow gate wait owns its exact interval");
    check(ticks[AGXW_SUBMIT_PERF_PHASE_DEVICE_LOCK_REACQUIRE_WAIT] == 10u,
          "lock reacquire wait owns its exact interval");
    check(ticks[AGXW_SUBMIT_PERF_PHASE_FINAL_SYNC] == 60u,
          "final sync owns its exact interval");
    check(ticks[AGXW_SUBMIT_PERF_PHASE_MATERIALIZATION] == 30u,
          "materialization owns its exact interval");
    check(ticks[AGXW_SUBMIT_PERF_PHASE_PUBLICATION] == 50u,
          "publication owns its exact interval");
    check(ticks[AGXW_SUBMIT_PERF_PHASE_CLEANUP] == 60u,
          "cleanup owns its exact interval");

    check(agxw_perf_scope_begin(
              NULL, 0u, AGXW_SUBMIT_PERF_PHASE_SETUP) == -1,
          "performance scope rejects NULL state");
    check(agxw_perf_scope_begin(
              &scope, 0u, AGXW_SUBMIT_PERF_PHASE_COUNT) == -1,
          "performance scope rejects an invalid initial phase");
}

static void test_direct_page_census(void)
{
    struct agxw_direct_page_seen_entry entries[4];
    uint64_t candidates = 0u;
    uint64_t unique = 0u;
    uint64_t duplicates = 0u;
    uint64_t overflow = 0u;

    memset(entries, 0, sizeof(entries));
    check(agxw_direct_page_census_add(
              entries, 4u, 1u, UINT64_C(0x4000),
              &candidates, &unique, &duplicates, &overflow) == 0,
          "direct-page census accepts its first unique page");
    check(agxw_direct_page_census_add(
              entries, 4u, 1u, UINT64_C(0x4000),
              &candidates, &unique, &duplicates, &overflow) == 1,
          "direct-page census identifies an exact duplicate");
    check(agxw_direct_page_census_add(
              entries, 4u, 1u, UINT64_C(0x8000),
              &candidates, &unique, &duplicates, &overflow) == 0 &&
          agxw_direct_page_census_add(
              entries, 4u, 1u, UINT64_C(0xc000),
              &candidates, &unique, &duplicates, &overflow) == 0 &&
          agxw_direct_page_census_add(
              entries, 4u, 1u, UINT64_C(0x10000),
              &candidates, &unique, &duplicates, &overflow) == 0,
          "direct-page census fills every set slot");
    check(agxw_direct_page_census_add(
              entries, 4u, 1u, UINT64_C(0x14000),
              &candidates, &unique, &duplicates, &overflow) == 0 &&
              candidates == 6u && unique == 5u && duplicates == 1u &&
              overflow == 1u,
          "full direct-page set reports overflow without losing a candidate");
    check(agxw_direct_page_census_add(
              entries, 4u, 2u, UINT64_C(0x4000),
              &candidates, &unique, &duplicates, &overflow) == 0 &&
              candidates == 7u && unique == 6u,
          "new census epoch reuses the table without clearing it");
}

static void test_submit_exec_failure_boundary(void)
{
    struct agxw_submit_exec_failure_evidence evidence;

    memset(&evidence, 0, sizeof(evidence));
    check(agxw_submit_exec_failure_classify(NULL) ==
              AGXW_SUBMIT_EXEC_BOUNDARY_UNATTRIBUTED,
          "executable discriminator rejects absent evidence");
    check(agxw_submit_exec_failure_classify(&evidence) ==
              AGXW_SUBMIT_EXEC_BOUNDARY_MAPPING_OR_LIFETIME,
          "an unproven live mapping stops at the mapping/lifetime boundary");

    evidence.mapping_live = 1u;
    check(agxw_submit_exec_failure_classify(&evidence) ==
              AGXW_SUBMIT_EXEC_BOUNDARY_OWNER_PROVENANCE,
          "a mapped page without a live owner stops at provenance");
    evidence.owner_valid = 1u;
    check(agxw_submit_exec_failure_classify(&evidence) ==
              AGXW_SUBMIT_EXEC_BOUNDARY_REPUBLICATION_REJECTED,
          "a rejected exact republish is not called an upload bug");

    evidence.republish_succeeded = 1u;
    evidence.post_nonzero = 1u;
    check(agxw_submit_exec_failure_classify(&evidence) ==
              AGXW_SUBMIT_EXEC_BOUNDARY_DIRECT_PUBLICATION,
          "publish mode repaired by a second clean names direct publication");
    evidence.validate_only = 1u;
    check(agxw_submit_exec_failure_classify(&evidence) ==
              AGXW_SUBMIT_EXEC_BOUNDARY_CLEAN_SET_OMISSION,
          "an uncovered direct page repaired by publication names omission");
    evidence.clean_code_covered = 1u;
    check(agxw_submit_exec_failure_classify(&evidence) ==
              AGXW_SUBMIT_EXEC_BOUNDARY_CLEAN_PUBLICATION,
          "a covered direct page repaired by publication names the handoff");

    evidence.shadow_owner = 1u;
    evidence.clean_code_covered = 0u;
    evidence.source_nonzero = 1u;
    evidence.shadow_nonzero = 0u;
    check(agxw_submit_exec_failure_classify(&evidence) ==
              AGXW_SUBMIT_EXEC_BOUNDARY_SHADOW_PUBLICATION,
          "nonzero source copied into a zero shadow names shadow publication");
    evidence.post_nonzero = 0u;
    check(agxw_submit_exec_failure_classify(&evidence) ==
              AGXW_SUBMIT_EXEC_BOUNDARY_PHYSICAL_READBACK,
          "nonzero shadow source that remains unreadable names readback");
    evidence.source_nonzero = 0u;
    check(agxw_submit_exec_failure_classify(&evidence) ==
              AGXW_SUBMIT_EXEC_BOUNDARY_PRODUCER_OR_PLAN_ZERO,
          "a live owner whose source remains zero preserves producer/plan ambiguity");
}

static void test_submit_compute_exec_failure_boundary(void)
{
    static const uint32_t expected_range[] = {
        AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CDM,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CDM,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CDM,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CDM,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CDM,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CDM,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CDM,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_PIPELINE,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_PIPELINE,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_PIPELINE,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_PIPELINE,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE,
        AGXW_SUBMIT_COMPUTE_EXEC_RANGE_CODE,
    };

    for (uint32_t boundary = 0u;
         boundary < sizeof(expected_range) / sizeof(expected_range[0]);
         boundary++) {
        check(agxw_submit_compute_exec_failure_range(
                  (enum agxw_submit_compute_exec_failure_boundary)boundary) ==
                  expected_range[boundary],
              "every stage-1003 boundary names its exact failing range");
        check(agxw_submit_compute_exec_failure_republishes(
                  (enum agxw_submit_compute_exec_failure_boundary)boundary) ==
                  (boundary ==
                   AGXW_SUBMIT_COMPUTE_EXEC_BOUNDARY_CODE_ALL_ZERO),
              "only all-zero compute code forces diagnostic publication");
    }
    check(agxw_submit_compute_exec_failure_range(
              (enum agxw_submit_compute_exec_failure_boundary)UINT32_MAX) ==
              AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT,
          "unknown stage-1003 boundary has no guessed failing range");
}

/* The layout-free validators are the G14 layout; the J813 layout comes from
 * GET_PARAMS and admits the 2^40 USC window the G14 window cannot. */
static void test_va_layouts(void)
{
    struct agxw_va_layout g14, j813, bad;
    static const uint64_t probes[] = {
        0, AGXW_PAGE_SIZE, AGXW_VM_USER_START, AGXW_VM_KERNEL_CARVEOUT_BASE,
        AGXW_VM_KERNEL_CARVEOUT_BASE - AGXW_PAGE_SIZE,
        AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_PAGE_SIZE,
        AGXW_VM_USER_END - AGXW_PAGE_SIZE, AGXW_VM_USER_END,
        UINT64_C(0x100000000), UINT64_C(0x10000000000), UINT64_C(0x123),
        UINT64_MAX - AGXW_PAGE_MASK};
    static const uint64_t sizes[] = {0, AGXW_PAGE_SIZE, 2 * AGXW_PAGE_SIZE,
                                     UINT64_C(0x100000000), UINT64_C(0x4001)};
    unsigned i, j;

    agxw_va_layout_g14(&g14);
    for (i = 0; i < sizeof(probes) / sizeof(probes[0]); i++)
        for (j = 0; j < sizeof(sizes) / sizeof(sizes[0]); j++)
            check(agxw_va_layout_range_is_user(&g14, probes[i], sizes[j]) ==
                      agxw_va_range_is_user(probes[i], sizes[j]),
                  "G14 layout equals the layout-free predicate");

    /* Generations before 17 keep the fixed G14 layout whatever params say. */
    check(agxw_va_layout_from_params(14u, 0, 0, 0, &bad) == 0 &&
              memcmp(&bad, &g14, sizeof(g14)) == 0,
          "G14 params give the G14 layout");

    /* The J813 GET_PARAMS reply (agxw_agx3_params.c): Linux's window. */
    check(agxw_va_layout_from_params(17u, UINT64_C(0x4000),
                                     (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                     UINT64_C(0x20000000), &j813) == 0,
          "J813 params give a layout");
    check(j813.internal_start == UINT64_C(0x1000400000) &&
              j813.internal_end == UINT64_C(0x1800000000) &&
              j813.user_start == UINT64_C(0x4000),
          "J813 internal range is the fixed driver range");
    /* The earlier KMD's reply (vm_start 0x10_0000_0000, the driver range's
     * size as vm_kernel_min_size) names the same driver range. */
    check(agxw_va_layout_from_params(17u, UINT64_C(0x1000000000),
                                     (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                     UINT64_C(0x7ffc00000), &bad) == 0 &&
              bad.internal_start == j813.internal_start &&
              bad.internal_end == j813.internal_end,
          "the earlier J813 reply names the same driver range");
    check(agxw_va_layout_range_is_user(&j813, UINT64_C(0x10000000000),
                                       UINT64_C(0x100000000)) == 1,
          "J813 USC window is user VA");
    check(agxw_va_range_is_user(UINT64_C(0x10000000000), AGXW_PAGE_SIZE) == 0,
          "the G14 window refuses the J813 USC window");
    check(agxw_va_layout_range_is_user(&j813, UINT64_C(0x4000000000),
                                       UINT64_C(0x4000000000)) == 1,
          "J813 data window is user VA");
    check(agxw_va_layout_range_is_user(&j813, UINT64_C(0x1000000000),
                                       UINT64_C(0x400000)) == 1,
          "J813 user pages below the driver range");
    check(agxw_va_layout_range_is_user(&j813, UINT64_C(0x17ffffc000),
                                       2 * AGXW_PAGE_SIZE) == 0 &&
              agxw_va_layout_range_is_user(&j813, UINT64_C(0x1000400000),
                                           AGXW_PAGE_SIZE) == 0 &&
              agxw_va_layout_range_is_user(&j813, UINT64_C(0x17ffffc000),
                                           AGXW_PAGE_SIZE) == 0 &&
              agxw_va_layout_range_is_user(&j813, UINT64_C(0x1000000000),
                                           UINT64_C(0x404000)) == 0,
          "J813 driver range and anything straddling it refused");
    check(agxw_va_layout_range_is_user(&j813, UINT64_C(0x100000000),
                                       UINT64_C(0x20000)) == 1 &&
              agxw_va_layout_range_is_user(&j813, UINT64_C(0x4000),
                                           AGXW_PAGE_SIZE) == 1,
          "J813 admits the zero and scratch pages at 4 GiB and vm_start");
    check(agxw_va_layout_range_is_user(&j813, 0, AGXW_PAGE_SIZE) == 0 &&
              agxw_va_layout_range_is_user(&j813, 0, 2 * AGXW_PAGE_SIZE) == 0,
          "J813 refuses VA below vm_start");
    check(agxw_va_layout_range_is_user(&j813,
                                       (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                       AGXW_PAGE_SIZE) == 0,
          "J813 refuses VA at vm_end");

    /* Malformed G17 replies are refused and zero the layout. */
    check(agxw_va_layout_from_params(17u, 0, UINT64_C(0x100000000), 0x4000,
                                     &bad) == -1 && bad.user_end == 0,
          "G17 vm_start 0 refused");
    check(agxw_va_layout_from_params(17u, UINT64_C(0x1000000000),
                                     UINT64_C(0x1700000000), 0x4000, &bad) == -1,
          "G17 window ending inside the driver range refused");
    check(agxw_va_layout_from_params(17u, UINT64_C(0x1000000000),
                                     (UINT64_C(1) << 43), 0x4000, &bad) == -1,
          "G17 window past 2^42 refused");
    check(agxw_va_layout_from_params(17u, UINT64_C(0x4000),
                                     (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                     UINT64_C(0x7ffc04000), &bad) == -1,
          "G17 vm_kernel_min_size beyond the driver range refused");
    check(agxw_va_layout_from_params(17u, UINT64_C(0x1000404000),
                                     (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                     UINT64_C(0x20000000), &bad) == -1,
          "G17 window starting inside the driver range refused");
    check(agxw_va_layout_from_params(17u, UINT64_C(0x1000000000),
                                     (UINT64_C(1) << 42) - UINT64_C(0x8000),
                                     0x1234, &bad) == -1,
          "G17 unaligned driver range refused");

    /* Context and submit validation through the layout. */
    {
        struct agxw_context_private ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.version = AGXW_CONTEXT_PRIVATE_VERSION;
        ctx.struct_size = (uint32_t)sizeof(ctx);
        ctx.usc_exec_base = UINT64_C(0x10000000000);
        check(agxw_context_private_validate_layout(
                  &ctx, sizeof(ctx), UINT64_C(0x10000000000),
                  UINT64_C(0x100000000), &j813) == 0,
              "J813 context with the USC window at 2^40 admitted");
        check(agxw_context_private_validate(&ctx, sizeof(ctx),
                                            UINT64_C(0x10000000000),
                                            UINT64_C(0x100000000)) == -1,
              "G14 context validator refuses it");
        check(agxw_context_private_validate_layout(
                  &ctx, sizeof(ctx), UINT64_C(0x10000000000),
                  UINT64_C(0x100000000), &g14) == -1,
              "G14 layout refuses it");
    }
    {
        struct {
            struct agxw_submit_private_v3 header;
            struct agxw_submit_read_range ranges[3];
        } v3;
        memset(&v3, 0, sizeof(v3));
        v3.header.base.version = AGXW_SUBMIT_PRIVATE_VERSION_V3;
        v3.header.base.struct_size = (uint32_t)sizeof(v3.header);
        v3.header.base.flags = AGXW_SUBMIT_READ_SET_COMPLETE;
        v3.header.read_range_count = 3;
        v3.ranges[0].gpu_va = UINT64_C(0x4000000000);
        v3.ranges[0].length = UINT64_C(0x10000);
        v3.ranges[1].gpu_va = UINT64_C(0x7ffff00000);
        v3.ranges[1].length = UINT64_C(0x8000);
        v3.ranges[2].gpu_va = UINT64_C(0x10000000000);
        v3.ranges[2].length = UINT64_C(0x4000);
        check(agxw_submit_private_validate_layout(&v3.header.base, sizeof(v3),
                                                  &j813) == 0,
              "J813 submit reading the USC window admitted");
        check(agxw_submit_private_validate(&v3.header.base, sizeof(v3)) == -1,
              "G14 submit validator refuses the USC window");
        v3.ranges[2].gpu_va = UINT64_C(0x1000400000);
        check(agxw_submit_private_validate_layout(&v3.header.base, sizeof(v3),
                                                  &j813) == -1,
              "J813 submit reading the driver range refused");
    }
}

int main(void)
{
    test_layout();
    test_diagnostics_persistence_policy();
    test_pinned_constants();
    test_standard_allocation_descriptor();
    test_va_bindable();
    test_va_user_window();
    test_alloc_private();
    test_va_protection();
    test_shared_mapping();
    test_handle_density();
    test_resource_private();
    test_umd_registration();
    test_context_private();
    test_submit_private();
    test_clean_set_proof();
    test_escape();
    test_page_conversion();
    test_perf_attribution();
    test_direct_page_census();
    test_submit_exec_failure_boundary();
    test_submit_compute_exec_failure_boundary();
    test_va_layouts();

    printf("agxw-contract: OK (%d checks)\n", g_checks);
    return 0;
}
