#include "mc_diag.h"

#include <stdio.h>
#include <string.h>

mc_diag_counters_t g_mc_diag;

void mc_diag_reset(mc_diag_counters_t *c)
{
    if (c) memset(c, 0, sizeof(*c));
}

int mc_diag_format_json(char *buf, size_t cap, const mc_diag_counters_t *c,
                        uint32_t uptime_ms, uint32_t boot_count, int last_reset_reason,
                        uint32_t lp_rx, uint32_t lp_filtered, uint32_t lp_rx_dropped,
                        uint32_t lp_ring_used_bytes, uint32_t lp_ack_sent, uint32_t lp_ack_fail,
                        uint32_t lp_fram_msg_count, uint32_t lp_fram_pending_drain,
                        uint32_t heap_int_free, uint32_t heap_int_min_ever, uint32_t heap_psram_free)
{
    if (!buf || cap == 0) return -1;
    mc_diag_counters_t zero;
    if (!c) {
        memset(&zero, 0, sizeof(zero));
        c = &zero;
    }
    int n = snprintf(buf, cap,
        "{\"uptime_ms\":%lu,\"boot_count\":%lu,\"last_reset_reason\":%d,"
        "\"rx_stored\":%lu,\"rx_adverts_processed\":%lu,\"rx_skipped_dup\":%lu,\"rx_skipped_decrypt_or_invalid\":%lu,\"rx_skipped_other\":%lu,"
        "\"storage_retry_events\":%lu,\"storage_write_errors\":%lu,\"storage_queue_full_rejections\":%lu,"
        "\"storage_backpressure_events\":%lu,\"storage_meta_save_errors\":%lu,\"storage_unmount_errors\":%lu,"
        "\"sd_mount_count\":%lu,\"sd_unmount_count\":%lu,\"sd_last_err\":%ld,"
        "\"lp_cmd_timeouts\":%lu,\"lp_peek_retries\":%lu,\"lp_commit_retries\":%lu,\"lp_commit_errors\":%lu,"
        "\"drain_batches\":%lu,\"drain_items_committed\":%lu,\"rx_buf_corrupt_skips\":%lu,"
        "\"meta_bak_recoveries\":%lu,\"lp_unexpected_recoveries\":%lu,"
        "\"wakes_buffer_full\":%lu,\"wakes_sleep_button\":%lu,\"wakes_new_contact\":%lu,\"wakes_other\":%lu,"
        "\"headless_cycles\":%lu,\"headless_ui_aborts\":%lu,\"last_headless_duration_ms\":%lu,\"max_headless_duration_ms\":%lu,"
        "\"tx_queued\":%lu,\"tx_radio_ok\":%lu,\"tx_radio_fail\":%lu,\"tx_ack_delivered\":%lu,\"tx_no_ack_failed\":%lu,"
        "\"lp_rx\":%lu,\"lp_filtered\":%lu,\"lp_filtered_drop\":%lu,\"lp_ring_used_bytes\":%lu,"
        "\"lp_ack_sent\":%lu,\"lp_ack_fail\":%lu,\"lp_fram_msg_count\":%lu,\"lp_fram_pending_drain\":%lu,"
        "\"heap_int_free\":%lu,\"heap_int_min_ever\":%lu,\"heap_psram_free\":%lu}",
        (unsigned long)uptime_ms, (unsigned long)boot_count, last_reset_reason,
        (unsigned long)c->rx_stored, (unsigned long)c->rx_adverts_processed, (unsigned long)c->rx_skipped_dup,
        (unsigned long)c->rx_skipped_decrypt_or_invalid, (unsigned long)c->rx_skipped_other,
        (unsigned long)c->storage_retry_events, (unsigned long)c->storage_write_errors,
        (unsigned long)c->storage_queue_full_rejections, (unsigned long)c->storage_backpressure_events,
        (unsigned long)c->storage_meta_save_errors, (unsigned long)c->storage_unmount_errors,
        (unsigned long)c->sd_mount_count, (unsigned long)c->sd_unmount_count, (long)c->sd_last_err,
        (unsigned long)c->lp_cmd_timeouts, (unsigned long)c->lp_peek_retries,
        (unsigned long)c->lp_commit_retries, (unsigned long)c->lp_commit_errors,
        (unsigned long)c->drain_batches, (unsigned long)c->drain_items_committed,
        (unsigned long)c->rx_buf_corrupt_skips, (unsigned long)c->meta_bak_recoveries,
        (unsigned long)c->lp_unexpected_recoveries,
        (unsigned long)c->wakes_buffer_full, (unsigned long)c->wakes_sleep_button,
        (unsigned long)c->wakes_new_contact, (unsigned long)c->wakes_other,
        (unsigned long)c->headless_cycles, (unsigned long)c->headless_ui_aborts,
        (unsigned long)c->last_headless_duration_ms, (unsigned long)c->max_headless_duration_ms,
        (unsigned long)c->tx_queued, (unsigned long)c->tx_radio_ok, (unsigned long)c->tx_radio_fail,
        (unsigned long)c->tx_ack_delivered, (unsigned long)c->tx_no_ack_failed,
        (unsigned long)lp_rx, (unsigned long)lp_filtered, (unsigned long)lp_rx_dropped,
        (unsigned long)lp_ring_used_bytes, (unsigned long)lp_ack_sent, (unsigned long)lp_ack_fail,
        (unsigned long)lp_fram_msg_count, (unsigned long)lp_fram_pending_drain,
        (unsigned long)heap_int_free, (unsigned long)heap_int_min_ever, (unsigned long)heap_psram_free);
    if (n < 0 || (size_t)n >= cap) return -1;
    return n;
}
