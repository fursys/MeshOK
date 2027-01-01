#include "mc_core_service.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"

#include "meshcore_storage.h"
#include "meshcore_manager.h"
#include "sleep_manager.h"
#include "mc_lp_gateway.h"
#include "mc_protocol.h"
#include "mc_crypto_esp.h"
#include "mc_ingest.h"
#include "mc_repository.h"
#include "mc_diag.h"

static const char *TAG = "mc_core";

/* Константы сервиса */
#define MC_CORE_TICK_MS              20u
#define MC_CORE_RX_POLL_INTERVAL_MS  50u
#define MC_CORE_TX_POOL_SLOTS        32u
#define MC_CORE_CMD_POOL_SLOTS       32u
#define MC_CORE_CMD_TRACK_SLOTS      16u
#define MC_CORE_RETRY_SLOTS          4u
#define MC_CORE_ADV_QUEUE            8u
#define MC_CORE_BATCH_TRACK_MAX      8u
#define MC_CORE_PRIO_RING_CAP        64u
#define MC_CORE_MAX_WIN_RECS         (MC_DUMP_BUFFER_SIZE / (MC_BUF_ENTRY_HDR_SIZE + 1) + 2)
#define MC_CORE_LP_WIN_TIMEOUT_MS    (CONFIG_MESHOK_LP_CMD_TIMEOUT_MS)
#define MC_CORE_LP_COMMIT_TIMEOUT_MS 5000u
#define MC_CORE_RADIO_TICKET_TIMEOUT 12000u
#define MC_CORE_RADIO_WATCHDOG_MS    15000u
#define MC_CORE_STORE_TIMEOUT_MS     ((uint32_t)CONFIG_MESHOK_STORE_BATCH_TIMEOUT_MS)
#define MC_CORE_RX_TICKETS_TIMEOUT   (CONFIG_MESHOK_LP_CMD_TIMEOUT_MS + 1000u)

enum {
    EV_MODE_EVENT = 1,
    EV_USER_CMD   = 2
};

typedef struct {
    uint16_t type;
    uint16_t aux;
    uint32_t request_id;
    uint32_t v1;
    uint32_t v2;
} mc_core_ev_t;

typedef struct {
    uint8_t sub;
    uint32_t open_gen;
    uint8_t priority;
    bool has_dm_sec;
    uint8_t dm_sec[32];
    bool initial_submitted;
    mc_store_async_handle_t initial_h;
    uint64_t initial_deadline_ms;
    mc_store_async_handle_t status_h;
    uint64_t status_deadline_ms;
} mc_tx_sidecar_t;

typedef struct {
    uint8_t head, tail, count;
    uint8_t slots[MC_CORE_PRIO_RING_CAP];
} mc_prio_ring_t;

enum {
    RX_PH_IDLE = 0,
    RX_PH_PEEK_TICKET,
    RX_PH_STORE_WAIT,
    RX_PH_COMMIT_START,
    RX_PH_COMMIT_TICKET,
    RX_PH_ABORT_START,
    RX_PH_ABORT_TICKET
};

enum {
    ABORT_FOR_RETRY = 0,
    ABORT_FOR_STORE_TIMEOUT,
    ABORT_FOR_COMMIT_FAIL,
    ABORT_FOR_CORRUPT_HDR,
    ABORT_FOR_BAD_WIN
};

typedef struct {
    uint8_t phase;
    uint8_t abort_reason;
    bool window_open;
    bool peek_ticket_active;
    mc_lp_ticket_t peek_ticket;
    uint64_t peek_deadline_ms;
    mc_store_async_handle_t store_h;
    uint64_t store_deadline_ms;
    mc_lp_ticket_t close_ticket;
    uint64_t close_deadline_ms;
    uint64_t commit_start_deadline_ms;
    uint64_t next_peek_after_ms;
    uint16_t cb_val;
    uint16_t ci_val;
    uint16_t serr_val;
    uint16_t win_len;
    uint16_t win_msgs;
    uint16_t win_flags;
    int total_committed;

    uint8_t *win_buf;
    mc_win_rec_info_t *win_recs;
    uint8_t head32[32];

    int consec_err;
    uint32_t backoff_ms;
    uint32_t flagged_empty_streak;
    uint32_t flagged_last_sig;
    uint64_t p4_pause_until_ms;

    bool quiet_valid;
    uint64_t quiet_since_ms;
    uint32_t q_head, q_fram, q_total;
} mc_rx_ctx_t;

typedef struct {
    bool used;
    mc_client_cmd_t cmd;
    mc_store_async_handle_t h;
    uint64_t deadline_ms;
    uint16_t next_id;
    uint16_t removed;
    bool any_not_found;
    bool any_fail;
    bool started;
    uint8_t aux_u8;
    char text_copy[MC_STORE_MAX_MSG_TEXT];
} mc_cmd_track_t;

typedef struct {
    bool active;
    uint32_t request_id;
    int remaining;
    int code;
    int detail;
    uint8_t sub;
    uint32_t open_gen;
} mc_batch_acc_t;

typedef struct {
    bool used;
    uint64_t deadline_ms;
    mc_store_async_handle_t h;
    mc_message_t msg;
    mc_chat_key_t chat;
    uint32_t request_id;
    uint8_t sub;
    uint32_t open_gen;
} mc_retry_job_t;

typedef struct {
    bool used;
    uint32_t request_id;
    uint8_t sub;
    uint32_t open_gen;
} mc_adv_req_t;

typedef struct {
    bool active;
    bool ticket_active;
    bool rollback;
    uint8_t stage; /* 0 = wait start, 1 = ticket running */
    mc_lora_config_t cfg;
    mc_lora_config_t old_cfg;
    uint8_t sx_err_before;
    mc_lp_ticket_t ticket;
    uint64_t deadline_ms;
    uint32_t request_id;
    uint8_t sub;
    uint32_t open_gen;
} mc_lora_reconfig_job_t;

/* ---- Состояние модуля ---- */
static TaskHandle_t s_task = NULL;
static QueueHandle_t s_ev_q = NULL;
static StaticSemaphore_t s_p3_sem_buf;
static SemaphoreHandle_t s_p3_sem = NULL;
static SemaphoreHandle_t s_pool_mu = NULL;
static StaticSemaphore_t s_pool_mu_buf;
static StaticSemaphore_t s_init_mu_buf;
static SemaphoreHandle_t s_init_mu = NULL;

static volatile bool s_started = false;
static volatile bool s_running = false;
static volatile mc_core_mode_t s_mode = MC_CORE_MODE_BOOT;

static mc_tx_item_t *s_tx = NULL;
static mc_tx_sidecar_t *s_tx_side = NULL;
static mc_ack_table_t s_ack_table;
static mc_contact_t *s_path_contacts = NULL;
static mc_channel_t *s_ch_snap_psram = NULL;
static int s_path_contact_count = 0;
static mc_prio_ring_t s_prio_q[3];

typedef struct {
    uint8_t kind; /* 0 idle, 1 item, 2 advert */
    bool ticket_active;
    uint8_t slot;
    uint32_t airtime_ms;
    uint8_t route;
    uint8_t path_hash_count;
    bool is_flood;
    mc_lp_ticket_t ticket;
    mc_adv_req_t adv_meta;
} mc_radio_state_t;

static mc_radio_state_t s_radio;
static uint8_t s_radio_last_pkt[256];
static uint16_t s_radio_last_pkt_len = 0;
static mc_adv_req_t s_adv_q[MC_CORE_ADV_QUEUE];
static uint8_t s_adv_q_r = 0, s_adv_q_w = 0, s_adv_q_n = 0;

static mc_rx_ctx_t s_rx;
static mc_cmd_track_t *s_tracks = NULL;
static mc_batch_acc_t s_batches[MC_CORE_BATCH_TRACK_MAX];
static mc_retry_job_t *s_retry_jobs = NULL;

static mc_client_cmd_t *s_cmd_pool = NULL;
static uint32_t s_cmd_pool_gen[MC_CORE_CMD_POOL_SLOTS];
static bool s_cmd_pool_used[MC_CORE_CMD_POOL_SLOTS];
static uint32_t s_cmd_tag_ctr = 0;
static mc_client_cmd_t *s_cur_cmd = NULL;

static mc_lora_reconfig_job_t s_lora_job;

static volatile bool s_drain_force = false;
static volatile bool s_p3_done_flag = false;
static volatile int s_p3_result_count = 0;
static volatile uint32_t s_p3_epoch = 0;
static uint32_t s_drain_base_epoch = 0;

static mc_store_async_handle_t s_ret_h;
static bool s_ret_h_active = false;
static uint64_t s_ret_next_ms = 20000ULL;
static uint8_t s_ret_slot = 0;
static uint64_t s_next_radio_try_ms = 0;
static uint8_t s_ret_rr = 0;

static mc_core_service_stats_t s_stats;
static uint64_t s_last_loop_ms = 0;
static uint64_t s_next_mc_diag_ms = 12000ULL;
static uint64_t s_next_rx_log_ms = 30000ULL;
static uint64_t s_next_lp_wd_ms = 10000ULL;
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
static uint64_t s_next_pwr_chk_ms = 2000ULL;
static uint8_t s_last_axp_irq_cnt = 0;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
static uint64_t s_lp_wd_busy_since_ms = 0;
static uint32_t s_contacts_gen_ctr = 1;
static uint32_t s_channels_gen_ctr = 1;

#if CONFIG_MESHOK_MC_TEST_FAULTS
static mc_core_test_hook_fn s_test_hook = NULL;
static void *s_test_hook_ud = NULL;
static volatile int s_test_freeze_pt = 0;
static volatile int s_test_reached_pt = 0;
static volatile bool s_test_rx_hold = false;
#endif

static inline uint64_t core_now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000LL);
}

static void test_hook_fire(int point)
{
#if CONFIG_MESHOK_MC_TEST_FAULTS
    mc_core_test_hook_fn cb = __atomic_load_n(&s_test_hook, __ATOMIC_ACQUIRE);
    if (cb) cb(point, s_test_hook_ud);
    int fz = __atomic_load_n(&s_test_freeze_pt, __ATOMIC_ACQUIRE);
    if (fz != 0 && point == fz) {
        __atomic_store_n(&s_test_reached_pt, point, __ATOMIC_RELEASE);
        /* Только явно вооружённая тестовая точка: ждём внешний esp_restart или снятие вооружения */
        while (__atomic_load_n(&s_test_freeze_pt, __ATOMIC_RELAXED) != 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
#else
    (void)point;
#endif
}

/* ---- События клиенту ---- */

static void emit_req_completed(uint8_t sub, uint32_t open_gen, uint32_t request_id,
                               mc_client_err_t code, int32_t detail, uint8_t slot, bool has_slot)
{
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.hdr.type = (uint16_t)MC_EV_REQUEST_COMPLETED;
    ev.u.request_completed.request_id = request_id;
    ev.u.request_completed.code = (int32_t)code;
    ev.u.request_completed.detail = detail;
    ev.u.request_completed.slot = slot;
    ev.u.request_completed.has_slot = has_slot ? 1 : 0;
    if (sub < MC_CLIENT_MAX_SUBSCRIBERS) mc_client_publish_event_to(sub, open_gen, &ev);
    else mc_client_publish_event(&ev);
}

static void emit_msg_stored(uint8_t sub, uint32_t open_gen, const mc_chat_key_t *chat,
                            uint32_t seq, uint64_t uid, uint32_t request_id)
{
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.hdr.type = (uint16_t)MC_EV_MESSAGE_STORED;
    ev.u.message_stored.chat_key = *chat;
    ev.u.message_stored.seq = seq;
    ev.u.message_stored.record_uid = uid;
    ev.u.message_stored.request_id = request_id;
    if (sub < MC_CLIENT_MAX_SUBSCRIBERS) mc_client_publish_event_to(sub, open_gen, &ev);
    else mc_client_publish_event(&ev);
}

static void emit_msg_status(uint8_t sub, uint32_t open_gen, const mc_chat_key_t *chat,
                            uint32_t seq, uint8_t status, uint8_t reason, uint32_t request_id)
{
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.hdr.type = (uint16_t)MC_EV_MESSAGE_STATUS_CHANGED;
    ev.u.message_status.chat_key = *chat;
    ev.u.message_status.seq = seq;
    ev.u.message_status.status = status;
    ev.u.message_status.reason = reason;
    ev.u.message_status.request_id = request_id;
    if (sub < MC_CLIENT_MAX_SUBSCRIBERS) mc_client_publish_event_to(sub, open_gen, &ev);
    else mc_client_publish_event(&ev);
}

static void emit_summary_now(void)
{
    uint16_t c_cnt = 0;
    meshcore_storage_snapshot_contacts(NULL, 0, &c_cnt, NULL, 100);
    uint8_t ch_cnt = 0;
    meshcore_storage_snapshot_channels(NULL, 0, &ch_cnt);
    int ur = meshcore_storage_total_unread();

    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.hdr.type = (uint16_t)MC_EV_SUMMARY_CHANGED;
    ev.u.summary_changed.total_unread = (ur > 0) ? (uint32_t)ur : 0u;
    ev.u.summary_changed.contact_count = c_cnt;
    ev.u.summary_changed.channel_count = ch_cnt;
    mc_client_publish_event(&ev);
}

static void emit_contacts_changed(const uint8_t *pk_or_null, uint8_t reason)
{
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.hdr.type = (uint16_t)MC_EV_CONTACTS_CHANGED;
    ev.u.contacts_changed.generation = __atomic_add_fetch(&s_contacts_gen_ctr, 1u, __ATOMIC_RELAXED);
    ev.u.contacts_changed.reason = reason;
    if (pk_or_null) memcpy(ev.u.contacts_changed.contact_id.pub_key, pk_or_null, 32);
    mc_client_publish_event(&ev);
}

static void emit_channels_changed(uint8_t slot)
{
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.hdr.type = (uint16_t)MC_EV_CHANNELS_CHANGED;
    ev.u.channels_changed.generation = __atomic_add_fetch(&s_channels_gen_ctr, 1u, __ATOMIC_RELAXED);
    ev.u.channels_changed.slot = slot;
    mc_client_publish_event(&ev);
}

static void emit_radio_status_changed(void)
{
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.hdr.type = (uint16_t)MC_EV_RADIO_STATUS_CHANGED;
    mc_client_publish_event(&ev);
}

static void emit_summary_and_lists_for_chat(const mc_chat_key_t *chat)
{
    if (chat->kind == MC_CHAT_DM) emit_contacts_changed(chat->u.contact.pub_key, 0);
    else emit_channels_changed(chat->u.channel_slot);
    emit_summary_now();
}

/* ---- Приоритетные FIFO колец TX ---- */

static void prio_push(uint8_t prio, uint8_t slot)
{
    if (prio > 2u) prio = 1u;
    mc_prio_ring_t *r = &s_prio_q[prio];
    if (r->count >= MC_CORE_PRIO_RING_CAP) return;
    r->slots[r->tail] = slot;
    r->tail = (uint8_t)((r->tail + 1u) % MC_CORE_PRIO_RING_CAP);
    r->count++;
}

static int prio_pop_next(void)
{
    for (uint8_t p = 0; p < 3u; p++) {
        mc_prio_ring_t *r = &s_prio_q[p];
        while (r->count > 0u) {
            uint8_t s = r->slots[r->head];
            r->head = (uint8_t)((r->head + 1u) % MC_CORE_PRIO_RING_CAP);
            r->count--;
            if (s < MC_CORE_TX_POOL_SLOTS && s_tx[s].used && s_tx[s].state == MC_TX_ST_QUEUED) {
                return (int)s;
            }
        }
    }
    return -1;
}

/* ---- TX item status flush и обработка флагов автомата ---- */

static void apply_tx_flags(uint8_t slot, uint32_t flags, uint64_t now_ms);

static void try_flush_item_status(uint8_t slot)
{
    if (slot >= MC_CORE_TX_POOL_SLOTS) return;
    mc_tx_item_t *it = &s_tx[slot];
    mc_tx_sidecar_t *side = &s_tx_side[slot];
    if (side->status_h.active || it->status_in_flight) return;
    if (!it->status_dirty) return;

    uint8_t st = 0, rsn = 0;
    if (!mc_tx_item_next_store_status(it, &st, &rsn)) return;

    bool is_dm = (it->chat_key.kind == MC_CHAT_DM);
    const uint8_t *pk = is_dm ? it->chat_key.u.contact.pub_key : NULL;
    uint8_t ch_slot = is_dm ? 0u : it->chat_key.u.channel_slot;
    bool sub_ok = meshcore_storage_async_update_status(&side->status_h, is_dm, pk, ch_slot,
                                                       it->record_uid, it->store_seq, st, rsn);
    if (!sub_ok) {
        it->status_in_flight = false;
        if (it->status_attempts > 0) it->status_attempts--;
        it->status_dirty = true;
        return;
    }
    side->status_deadline_ms = core_now_ms() + MC_CORE_STORE_TIMEOUT_MS;
}

static void free_tx_slot(uint8_t slot)
{
    mc_tx_item_t *it = &s_tx[slot];
    mc_tx_sidecar_t *side = &s_tx_side[slot];
    if (side->status_h.active || side->initial_h.active) return;
    mc_ack_table_remove_for_item(&s_ack_table, slot);
    memset(it, 0, sizeof(*it));
    memset(side, 0, sizeof(*side));
}

static void apply_tx_flags(uint8_t slot, uint32_t flags, uint64_t now_ms)
{
    if (slot >= MC_CORE_TX_POOL_SLOTS) return;
    mc_tx_item_t *it = &s_tx[slot];
    mc_tx_sidecar_t *side = &s_tx_side[slot];
    if (!it->used) return;

    if (flags & MC_TEV_REQUEUE) {
        mc_ack_table_remove_for_item(&s_ack_table, slot);
        prio_push(it->priority, slot);
    }
    if (flags & MC_TEV_EMIT_STORED) {
        emit_msg_stored(side->sub, side->open_gen, &it->chat_key, it->store_seq, it->record_uid, it->request_id);
    }
    if (flags & MC_TEV_EMIT_STATUS) {
        emit_msg_status(side->sub, side->open_gen, &it->chat_key, it->store_seq,
                        it->synced_status, it->reason, it->request_id);
        emit_summary_now();
    }
    if (flags & (MC_TEV_EMIT_REQ_OK | MC_TEV_EMIT_REQ_ERR)) {
        mc_client_err_t code = MC_CLIENT_OK;
        if (flags & MC_TEV_EMIT_REQ_ERR) {
            code = (it->reason == MC_MSG_REASON_NO_ACK || it->reason == MC_MSG_REASON_TIMEOUT)
                   ? MC_CLIENT_ERR_TIMEOUT : MC_CLIENT_ERR_INTERNAL;
        }
        emit_req_completed(side->sub, side->open_gen, it->request_id, code, 0, 0, false);
    }
    if (flags & MC_TEV_STATUS_FLUSH) {
        try_flush_item_status(slot);
    }
    if ((flags & MC_TEV_FREE_READY) && !it->status_in_flight && !side->status_h.active) {
        free_tx_slot(slot);
    }
    (void)now_ms;
}

/* Создаёт TX item с исходным PENDING (но запись на SD выполняется асинхронно на тиках). */
static bool start_outgoing_item(mc_chat_key_t chat_key, const char *text, uint32_t request_id,
                                uint8_t sub, uint32_t open_gen, uint8_t priority)
{
    int free_slot = -1;
    for (uint8_t i = 0; i < MC_CORE_TX_POOL_SLOTS; i++) {
        if (!s_tx[i].used) { free_slot = (int)i; break; }
    }
    if (free_slot < 0) {
        emit_req_completed(sub, open_gen, request_id, MC_CLIENT_ERR_QUEUE_FULL, -1, 0, false);
        return false;
    }
    uint8_t slot = (uint8_t)free_slot;
    mc_tx_item_t *it = &s_tx[slot];
    mc_tx_item_start(it, chat_key, text, mc_lp_gw_get_timestamp(), request_id, true);
    it->priority = priority;

    mc_tx_sidecar_t *side = &s_tx_side[slot];
    memset(side, 0, sizeof(*side));
    side->sub = sub;
    side->open_gen = open_gen;
    side->priority = priority;
    side->initial_deadline_ms = core_now_ms() + MC_CORE_STORE_TIMEOUT_MS;
    if (chat_key.kind == MC_CHAT_DM) {
        side->has_dm_sec = mc_repo_dm_shared_secret(chat_key.u.contact.pub_key, side->dm_sec);
    }
    return true;
}

static void drive_initial_store(uint8_t slot, uint64_t now_ms)
{
    mc_tx_item_t *it = &s_tx[slot];
    mc_tx_sidecar_t *side = &s_tx_side[slot];
    if (!it->used || it->state != MC_TX_ST_STORE_PENDING) return;

    if (!side->initial_submitted) {
        bool is_dm = (it->chat_key.kind == MC_CHAT_DM);
        const uint8_t *pk = is_dm ? it->chat_key.u.contact.pub_key : NULL;
        uint8_t ch_slot = is_dm ? 0u : it->chat_key.u.channel_slot;
        if (meshcore_storage_async_append_outgoing(&side->initial_h, is_dm, pk, NULL, ch_slot, it->text,
                                                   MC_MSG_STATUS_PENDING, it->msg_ts, it->request_id)) {
            side->initial_submitted = true;
        } else if (now_ms >= side->initial_deadline_ms) {
            uint32_t f = mc_tx_item_on_initial_store_done(it, false, 0);
            apply_tx_flags(slot, f, now_ms);
        }
        return;
    }

    mc_async_store_result_t res;
    int prc = meshcore_storage_async_poll(&side->initial_h, &res);
    if (prc == 1) {
        bool ok = (res.err == ESP_OK && res.out_seq > 0);
        uint64_t uid = res.rec_uid;
        uint32_t f = mc_tx_item_on_initial_store_done(it, ok, res.out_seq);
        if (ok) {
            it->record_uid = uid;
            prio_push(it->priority, slot);
        }
        apply_tx_flags(slot, f, now_ms);
    } else if (prc == -1 || now_ms >= side->initial_deadline_ms) {
        meshcore_storage_async_cancel(&side->initial_h);
        s_stats.store_timeouts++;
        uint32_t f = mc_tx_item_on_initial_store_done(it, false, 0);
        apply_tx_flags(slot, f, now_ms);
    }
}

/* ---- RX окно: обработка ACK и автомат транзакции ---- */

static void signal_p3_barrier(int result_count, bool ok)
{
    s_p3_result_count = result_count;
    s_p3_done_flag = ok;
    if (s_p3_sem) xSemaphoreGive(s_p3_sem);
}

static void end_forced_drain_with_p4_error(uint64_t now_ms)
{
    s_drain_force = false;
    s_rx.p4_pause_until_ms = now_ms + 5000ULL;
    signal_p3_barrier(s_rx.total_committed, false);
}

static void p4_error_step(uint64_t now_ms, uint32_t *out_delay_ms)
{
    s_rx.consec_err++;
    s_stats.store_timeouts++;
    uint32_t delay_ms = s_rx.backoff_ms;
    if (delay_ms < (uint32_t)CONFIG_MESHOK_STORE_ERR_BACKOFF_MS) delay_ms = CONFIG_MESHOK_STORE_ERR_BACKOFF_MS;
    s_rx.backoff_ms = mc_backoff_next_ms(delay_ms, CONFIG_MESHOK_STORE_ERR_BACKOFF_MS,
                                        CONFIG_MESHOK_STORE_ERR_MAX_BACKOFF_MS);
    *out_delay_ms = delay_ms;
    if (s_rx.consec_err >= CONFIG_MESHOK_STORE_ERR_MAX_RETRIES) {
        end_forced_drain_with_p4_error(now_ms);
    }
}

static void go_abort_start(uint8_t reason, uint64_t now_ms)
{
    s_rx.abort_reason = reason;
    s_rx.phase = RX_PH_ABORT_START;
    (void)now_ms;
}

static void apply_ack4_match(const uint8_t ack4[4], uint64_t now_ms)
{
    int idx = mc_ack_table_find(&s_ack_table, ack4, now_ms);
    if (idx < 0) {
        s_stats.unknown_acks++;
        return;
    }
    uint8_t slot = s_ack_table.entries[idx].item_slot;
    mc_ack_table_remove(&s_ack_table, idx);
    if (slot < MC_CORE_TX_POOL_SLOTS && s_tx[slot].used) {
        uint32_t f = mc_tx_item_on_matching_ack(&s_tx[slot], now_ms);
        mc_ack_table_remove_for_item(&s_ack_table, slot);
        s_stats.acks_matched++;
        ESP_LOGI(TAG, "ACK matched: slot=%u seq=%lu -> DELIVERED", (unsigned)slot, (unsigned long)s_tx[slot].store_seq);
        apply_tx_flags(slot, f, now_ms);
    }
}

typedef struct {
    mc_contact_t *contacts;
    int count;
} path_key_ctx_t;

static int path_key_cand_cb(void *ud, const uint8_t *src_hash, uint8_t hash_size,
                            uint32_t cand_idx, uint8_t out_secret32[32], uint8_t out_pub32[32])
{
    path_key_ctx_t *ctx = (path_key_ctx_t *)ud;
    if (!ctx || !ctx->contacts || hash_size < 1 || hash_size > 3) return 0;
    uint32_t seen = 0;
    for (int i = 0; i < ctx->count; i++) {
        const mc_contact_t *c = &ctx->contacts[i];
        uint8_t nz = 0;
        for (int b = 0; b < 32; b++) nz |= c->pub_key[b];
        if (!nz) continue;
        if (memcmp(c->pub_key, src_hash, hash_size) != 0) continue;
        if (seen == cand_idx) {
            if (!mc_repo_dm_shared_secret(c->pub_key, out_secret32)) return 0;
            memcpy(out_pub32, c->pub_key, 32);
            return 1;
        }
        seen++;
    }
    return 0;
}

static void handle_ack_packet(const uint8_t *raw, uint16_t raw_len, uint64_t now_ms)
{
    mc_proto_hdr_t hdr;
    if (mc_proto_parse_header(raw, raw_len, &hdr) != MC_PROTO_OK) return;

    if (hdr.ptype == MC_TYPE_ACK || hdr.ptype == MC_TYPE_MULTIPART) {
        uint8_t hashes[MC_PROTO_MAX_ACKS_PER_PKT][4];
        int n = mc_proto_extract_ack_hashes(hdr.payload, hdr.payload_len, hdr.ptype, hashes, MC_PROTO_MAX_ACKS_PER_PKT);
        if (n <= 0) return;
        for (int i = 0; i < n; i++) apply_ack4_match(hashes[i], now_ms);
        return;
    }

    if (hdr.ptype == MC_TYPE_PATH && s_path_contacts) {
        /* Референс BaseChatMesh: на flood DM ответ идёт PATH_RETURN с inner extra_type == PAYLOAD_TYPE_ACK */
        uint16_t n16 = 0;
        int n = meshcore_storage_snapshot_contacts(s_path_contacts, MC_STORE_MAX_CONTACTS, &n16, NULL, 100);
        if (n < 0) return;
        path_key_ctx_t pctx = { .contacts = s_path_contacts, .count = n };
        uint8_t ack4[4];
        int drc = mc_proto_decrypt_path_ack(mc_crypto_esp_ops(), &hdr, path_key_cand_cb, &pctx, ack4);
        if (drc == MC_PROTO_OK) {
            apply_ack4_match(ack4, now_ms);
        }
    }
}

static void process_window_copied(uint64_t now_ms)
{
    test_hook_fire(MC_CORE_TEST_PT_PEEK_COPIED);

    uint16_t flags = s_rx.win_flags;
    uint16_t len = s_rx.win_len;
    uint16_t msgs = s_rx.win_msgs;

    if (flags & MC_RX_DIAG_FRAM_HDR_CORRUPT) {
        ESP_LOGE(TAG, "FRAM_HDR_CORRUPT header=%02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X %02X%02X%02X%02X",
                 s_rx.head32[0], s_rx.head32[1], s_rx.head32[2], s_rx.head32[3],
                 s_rx.head32[4], s_rx.head32[5], s_rx.head32[6], s_rx.head32[7],
                 s_rx.head32[8], s_rx.head32[9], s_rx.head32[10], s_rx.head32[11],
                 s_rx.head32[12], s_rx.head32[13], s_rx.head32[14], s_rx.head32[15]);
        MC_DIAG_INC(rx_buf_corrupt_skips);
        go_abort_start(ABORT_FOR_CORRUPT_HDR, now_ms);
        return;
    }

    uint16_t nrec = mc_core_parse_window_records(s_rx.win_buf, len, msgs, s_rx.win_recs, MC_CORE_MAX_WIN_RECS);
    for (uint16_t i = 0; i < nrec; i++) {
        const mc_win_rec_info_t *r = &s_rx.win_recs[i];
        handle_ack_packet(s_rx.win_buf + r->raw_off, r->raw_len, now_ms);
    }

    if (len == 0 && msgs == 0) {
        s_rx.window_open = false;
        s_rx.phase = RX_PH_IDLE;

        if (flags & (MC_RX_DIAG_PEEK_RETRY_LORA | MC_RX_DIAG_CORRUPT_RESYNC)) {
            if (flags & MC_RX_DIAG_PEEK_RETRY_LORA) MC_DIAG_INC(lp_peek_retries);
            if (flags & MC_RX_DIAG_CORRUPT_RESYNC) MC_DIAG_INC(rx_buf_corrupt_skips);
            meshcore_shared_t *sh = mc_lp_gw_shared();
            uint32_t sig = (uint32_t)sh->fram_msg_count ^ ((uint32_t)sh->buf_head << 16);
            if (sig == s_rx.flagged_last_sig) s_rx.flagged_empty_streak++;
            else { s_rx.flagged_last_sig = sig; s_rx.flagged_empty_streak = 1; }
            if (s_rx.flagged_empty_streak > 200u) {
                ESP_LOGE(TAG, "Persistent empty error-flagged LP window (flags=0x%04x)", (unsigned)flags);
                s_drain_force = false;
                signal_p3_barrier(s_rx.total_committed, false);
                s_rx.next_peek_after_ms = now_ms + 5000ULL;
            } else {
                s_rx.next_peek_after_ms = now_ms + (uint32_t)CONFIG_MESHOK_DRAIN_RETRY_PAUSE_MS;
            }
            return;
        }

        meshcore_shared_t *sh = mc_lp_gw_shared();
        uint32_t fcount = sh->fram_msg_count;
        uint8_t fpending = sh->fram_pending_drain;
        uint16_t head = sh->buf_head, tail = sh->buf_tail;
        bool lp_empty = (fcount == 0 && !fpending && head == tail);
        if (!lp_empty) {
            s_rx.quiet_valid = false;
            s_rx.next_peek_after_ms = now_ms + 50ULL;
            return;
        }

        uint32_t h0 = head, f0 = fcount, t0 = sh->fram_msg_total_stored;
        if (!s_rx.quiet_valid || s_rx.q_head != h0 || s_rx.q_fram != f0 || s_rx.q_total != t0) {
            s_rx.quiet_valid = true;
            s_rx.q_head = h0;
            s_rx.q_fram = f0;
            s_rx.q_total = t0;
            s_rx.quiet_since_ms = now_ms;
            s_rx.next_peek_after_ms = now_ms + MC_CORE_TICK_MS;
            return;
        }
        if ((now_ms - s_rx.quiet_since_ms) < (uint64_t)CONFIG_MESHOK_DRAIN_QUIET_WINDOW_MS) {
            s_rx.next_peek_after_ms = now_ms + MC_CORE_TICK_MS;
            return;
        }

        /* P3: полный дренаж FRAM+RAM и тихое окно достигнуты */
        s_rx.quiet_valid = false;
        ESP_LOGI(TAG, "P3 full drain complete: committed_items=%d", s_rx.total_committed);
        int committed_this_session = s_rx.total_committed;
        s_rx.total_committed = 0;
        s_rx.consec_err = 0;
        s_rx.backoff_ms = CONFIG_MESHOK_STORE_ERR_BACKOFF_MS;
        s_drain_force = false;
        s_p3_done_flag = true;
        __atomic_add_fetch(&s_p3_epoch, 1u, __ATOMIC_RELAXED);
        signal_p3_barrier(committed_this_session, true);
        s_stats.p3_full_drains++;

        if (s_mode == MC_CORE_MODE_HEADLESS_MAINT) {
            mc_core_mode_t nm = mc_core_mode_transition(s_mode, MC_CORE_MEV_DRAIN_QUIET_OK);
            __atomic_store_n(&s_mode, nm, __ATOMIC_RELEASE);
            ESP_LOGI(TAG, "Mode transition on P3 drain -> %u", (unsigned)nm);
        }
        return;
    }

    s_rx.quiet_valid = false;
    if (nrec == 0) {
        MC_DIAG_INC(rx_buf_corrupt_skips);
        go_abort_start(ABORT_FOR_BAD_WIN, now_ms);
        return;
    }

    int bidx = -1;
    uint16_t bgen = 0;
    if (!meshcore_storage_batch_alloc(&bidx, &bgen, 0)) {
        uint32_t delay_ms = 0;
        p4_error_step(now_ms, &delay_ms);
        go_abort_start(ABORT_FOR_RETRY, now_ms);
        s_rx.next_peek_after_ms = now_ms + delay_ms;
        return;
    }
    meshcore_storage_batch_fill(bidx, s_rx.win_buf, len, msgs, 0);
    if (!meshcore_storage_batch_submit_async(bidx, bgen)) {
        uint32_t delay_ms = 0;
        p4_error_step(now_ms, &delay_ms);
        go_abort_start(ABORT_FOR_RETRY, now_ms);
        s_rx.next_peek_after_ms = now_ms + delay_ms;
        return;
    }

    s_rx.store_h.index = (int16_t)bidx;
    s_rx.store_h.gen = bgen;
    s_rx.store_h.is_batch = 1;
    s_rx.store_h.active = 1;
    s_rx.window_open = true;
    s_rx.store_deadline_ms = now_ms + MC_CORE_STORE_TIMEOUT_MS;
    s_rx.phase = RX_PH_STORE_WAIT;
}

static void process_rx(uint64_t now_ms)
{
    meshcore_shared_t *sh = mc_lp_gw_shared();

    switch (s_rx.phase) {
    case RX_PH_IDLE: {
#if CONFIG_MESHOK_MC_TEST_FAULTS
        if (s_test_rx_hold) break;
#endif
        if (now_ms < s_rx.next_peek_after_ms) break;
        if (now_ms < s_rx.p4_pause_until_ms) break;
        bool pending = mc_core_lp_has_pending(sh->fram_pending_drain, sh->fram_msg_count, sh->buf_head, sh->buf_tail);
        if (!pending && !s_drain_force) {
            s_rx.quiet_valid = false;
            break;
        }
        mc_lp_ticket_t ticket = 0;
        if (mc_lp_rx_peek_start(&ticket, MC_CORE_LP_WIN_TIMEOUT_MS) == ESP_OK) {
            s_rx.peek_ticket = ticket;
            s_rx.peek_ticket_active = true;
            s_rx.peek_deadline_ms = now_ms + (uint32_t)MC_CORE_RX_TICKETS_TIMEOUT;
            s_rx.phase = RX_PH_PEEK_TICKET;
            s_stats.lp_peek_starts++;
        } else {
            s_rx.next_peek_after_ms = now_ms + 20ULL;
        }
        break;
    }

    case RX_PH_PEEK_TICKET: {
        mc_lp_result_t res;
        int prc = mc_lp_poll(s_rx.peek_ticket, &res);
        if (prc == MC_LP_POLL_PENDING) {
            if (now_ms >= s_rx.peek_deadline_ms) {
                s_rx.peek_ticket_active = false;
                s_rx.phase = RX_PH_IDLE;
                s_rx.next_peek_after_ms = now_ms + 100ULL;
            }
            break;
        }
        s_rx.peek_ticket_active = false;
        if (prc == MC_LP_POLL_DONE && res.status == MC_LP_TICKET_OK && res.dump_state == DUMP_STATE_READY) {
            uint16_t dlen = 0, mcnt = 0, fl = 0;
            uint8_t h32[32] = {0};
            if (mc_lp_rx_window_copy(s_rx.win_buf, MC_DUMP_BUFFER_SIZE, &dlen, &mcnt, &fl, h32) == ESP_OK) {
                s_rx.win_len = dlen;
                s_rx.win_msgs = mcnt;
                s_rx.win_flags = fl;
                memcpy(s_rx.head32, h32, 32);
                process_window_copied(now_ms);
            } else {
                s_rx.phase = RX_PH_IDLE;
                s_rx.next_peek_after_ms = now_ms + 20ULL;
            }
        } else {
            MC_DIAG_INC(lp_peek_retries);
            s_rx.phase = RX_PH_IDLE;
            s_rx.next_peek_after_ms = now_ms + 50ULL;
        }
        break;
    }

    case RX_PH_STORE_WAIT: {
        mc_async_store_result_t res;
        int prc = meshcore_storage_async_poll(&s_rx.store_h, &res);
        if (prc == 1) {
            s_rx.cb_val = res.commit_bytes;
            s_rx.ci_val = res.commit_items;
            s_rx.serr_val = res.store_err;
            test_hook_fire(MC_CORE_TEST_PT_STORE_DONE);
            if (res.commit_bytes == 0) {
                uint32_t delay_ms = 0;
                p4_error_step(now_ms, &delay_ms);
                go_abort_start(ABORT_FOR_STORE_TIMEOUT, now_ms);
                s_rx.next_peek_after_ms = now_ms + delay_ms;
            } else {
                s_rx.commit_start_deadline_ms = now_ms + 10000ULL;
                s_rx.phase = RX_PH_COMMIT_START;
            }
        } else if (prc == -1 || now_ms >= s_rx.store_deadline_ms) {
            meshcore_storage_async_cancel(&s_rx.store_h);
            uint32_t delay_ms = 0;
            p4_error_step(now_ms, &delay_ms);
            go_abort_start(ABORT_FOR_STORE_TIMEOUT, now_ms);
            s_rx.next_peek_after_ms = now_ms + delay_ms;
        }
        break;
    }

    case RX_PH_COMMIT_START: {
        mc_lp_ticket_t ticket = 0;
        if (mc_lp_rx_commit_start(s_rx.cb_val, &ticket, MC_CORE_LP_COMMIT_TIMEOUT_MS) == ESP_OK) {
            s_rx.close_ticket = ticket;
            s_rx.close_deadline_ms = now_ms + (uint32_t)MC_CORE_LP_COMMIT_TIMEOUT_MS + 2000u;
            s_rx.phase = RX_PH_COMMIT_TICKET;
        } else if (now_ms >= s_rx.commit_start_deadline_ms) {
            go_abort_start(ABORT_FOR_COMMIT_FAIL, now_ms);
        }
        break;
    }

    case RX_PH_COMMIT_TICKET: {
        mc_lp_result_t res;
        int prc = mc_lp_poll(s_rx.close_ticket, &res);
        if (prc == MC_LP_POLL_PENDING) {
            if (now_ms < s_rx.close_deadline_ms) break;
            /* Таймаут ожидания COMMIT: идемпотентный повтор RX_COMMIT проверит LP (не сдвинет дважды) */
            s_rx.commit_start_deadline_ms = now_ms + 5000ULL;
            s_rx.phase = RX_PH_COMMIT_START;
            break;
        }
        if (prc == MC_LP_POLL_DONE && res.status == MC_LP_TICKET_OK) {
            s_rx.window_open = false;
            s_rx.phase = RX_PH_IDLE;
            s_rx.total_committed += s_rx.ci_val;
            s_stats.rx_commits_ok++;
            __atomic_add_fetch(&g_mc_diag.drain_items_committed, s_rx.ci_val, __ATOMIC_RELAXED);
            MC_DIAG_INC(drain_batches);
            s_rx.consec_err = 0;
            s_rx.backoff_ms = CONFIG_MESHOK_STORE_ERR_BACKOFF_MS;
            test_hook_fire(MC_CORE_TEST_PT_COMMIT_DONE);
            uint32_t pause_ms = (s_rx.serr_val != 0) ? (uint32_t)CONFIG_MESHOK_DRAIN_RETRY_PAUSE_MS : 0u;
            s_rx.next_peek_after_ms = now_ms + pause_ms;
        } else {
            /* COMMIT вернул ошибку/таймаут — закрываем окно ABORT без сдвига незакоммиченного остатка */
            uint32_t delay_ms = 0;
            p4_error_step(now_ms, &delay_ms);
            go_abort_start(ABORT_FOR_COMMIT_FAIL, now_ms);
            s_rx.next_peek_after_ms = now_ms + delay_ms;
        }
        break;
    }

    case RX_PH_ABORT_START: {
        mc_lp_ticket_t ticket = 0;
        if (mc_lp_rx_abort_start(&ticket, MC_CORE_LP_WIN_TIMEOUT_MS) == ESP_OK) {
            s_rx.close_ticket = ticket;
            s_rx.close_deadline_ms = now_ms + (uint32_t)MC_CORE_RX_TICKETS_TIMEOUT;
            s_rx.phase = RX_PH_ABORT_TICKET;
        }
        break;
    }

    case RX_PH_ABORT_TICKET: {
        mc_lp_result_t res;
        int prc = mc_lp_poll(s_rx.close_ticket, &res);
        if (prc == MC_LP_POLL_PENDING) {
            if (now_ms < s_rx.close_deadline_ms) break;
            s_rx.phase = RX_PH_ABORT_START; /* повтор идемпотентного ABORT до закрытия окна */
            break;
        }
        s_rx.window_open = false;
        s_rx.phase = RX_PH_IDLE;
        s_stats.rx_aborts++;
        if (s_rx.abort_reason == ABORT_FOR_CORRUPT_HDR) {
            s_rx.next_peek_after_ms = now_ms + 5000ULL;
        } else if (now_ms >= s_rx.next_peek_after_ms) {
            s_rx.next_peek_after_ms = now_ms + 50ULL;
        }
        break;
    }

    default:
        s_rx.phase = RX_PH_IDLE;
        break;
    }
}

/* ---- Таймауты store статусов и общий тик TX-автоматов ---- */

static volatile bool s_sleep_quiesce = false;
static volatile bool s_sleep_hold_new_tx = false;
static volatile bool s_sleep_abort_unsent = false;
static volatile uint32_t s_q_unsent = 0, s_q_radio_busy = 0, s_q_status_writes = 0;

static void process_sleep_quiesce(uint64_t now_ms)
{
    (void)now_ms;
    uint32_t unsent = 0, status_w = 0;
    if (s_tx) {
        for (uint8_t i = 0; i < MC_CORE_TX_POOL_SLOTS; i++) {
            mc_tx_item_t *it = &s_tx[i];
            mc_tx_sidecar_t *side = &s_tx_side[i];
            if (!it->used) continue;

            if (s_sleep_abort_unsent) {
                if (it->state == MC_TX_ST_QUEUED) {
                    uint32_t f = mc_tx_item_abort_for_sleep(it);
                    apply_tx_flags(i, f, now_ms);
                } else if (it->state == MC_TX_ST_STORE_PENDING && !side->initial_submitted && !side->initial_h.active) {
                    /* PENDING запись на SD ещё даже не поставлена — строки в файле нет, отменяем без записи статуса */
                    emit_req_completed(side->sub, side->open_gen, it->request_id, MC_CLIENT_ERR_INTERNAL, 0, 0, false);
                    free_tx_slot(i);
                    continue;
                }
                if (!it->used) continue;
            }

            if (it->state == MC_TX_ST_STORE_PENDING || it->state == MC_TX_ST_QUEUED || it->state == MC_TX_ST_RADIO) {
                unsent++;
            }
            if (it->status_dirty || it->status_in_flight || side->status_h.active || side->initial_h.active) {
                status_w++;
            }
        }
    }
    meshcore_shared_t *sh = mc_lp_gw_shared();
    uint32_t radio_busy = (s_radio.kind != 0) ? 1u : 0u;
    if (sh && sh->lp_tx_step != 0) radio_busy = 1;
    __atomic_store_n(&s_q_unsent, unsent, __ATOMIC_RELAXED);
    __atomic_store_n(&s_q_radio_busy, radio_busy, __ATOMIC_RELAXED);
    __atomic_store_n(&s_q_status_writes, status_w, __ATOMIC_RELAXED);
}

void mc_core_service_begin_quiesce(bool auto_sleep)
{
    s_sleep_abort_unsent = false;
    s_sleep_hold_new_tx = auto_sleep;
    s_sleep_quiesce = true;
    mc_core_service_post_mode_event(MC_CORE_MEV_SLEEP_BEGIN);
}

void mc_core_service_end_quiesce(bool user_mode)
{
    s_sleep_quiesce = false;
    s_sleep_hold_new_tx = false;
    s_sleep_abort_unsent = false;
    mc_core_service_post_mode_event(user_mode ? MC_CORE_MEV_SLEEP_PREP_FAILED : MC_CORE_MEV_BOOT_SERVICE);
}

void mc_core_service_abort_unsent_for_sleep(void)
{
    s_sleep_hold_new_tx = true;
    s_sleep_abort_unsent = true;
    s_sleep_quiesce = true;
}

void mc_core_service_get_quiesce_state(uint32_t *out_unsent, uint32_t *out_radio_busy, uint32_t *out_status_writes)
{
    if (out_unsent) *out_unsent = __atomic_load_n(&s_q_unsent, __ATOMIC_RELAXED);
    if (out_radio_busy) *out_radio_busy = __atomic_load_n(&s_q_radio_busy, __ATOMIC_RELAXED);
    if (out_status_writes) *out_status_writes = __atomic_load_n(&s_q_status_writes, __ATOMIC_RELAXED);
}

static void process_tx_pool_tick(uint64_t now_ms)
{
    for (uint8_t i = 0; i < MC_CORE_TX_POOL_SLOTS; i++) {
        if (!s_tx[i].used) continue;
        mc_tx_item_t *it = &s_tx[i];
        mc_tx_sidecar_t *side = &s_tx_side[i];

        drive_initial_store(i, now_ms);
        if (!it->used) continue;

        uint32_t f = mc_tx_item_tick(it, now_ms);
        if (f != MC_TEV_NONE) apply_tx_flags(i, f, now_ms);
        if (!it->used) continue;

        if (side->status_h.active && it->status_in_flight) {
            mc_async_store_result_t res;
            int prc = meshcore_storage_async_poll(&side->status_h, &res);
            if (prc == 1) {
                bool ok = (res.err == ESP_OK);
                uint32_t sf = mc_tx_item_on_store_status_done(it, ok, it->status_writing, now_ms);
                apply_tx_flags(i, sf, now_ms);
            } else if (prc == -1 || now_ms >= side->status_deadline_ms) {
                meshcore_storage_async_cancel(&side->status_h);
                uint32_t sf = mc_tx_item_on_store_status_done(it, false, it->status_writing, now_ms);
                apply_tx_flags(i, sf, now_ms);
            }
        } else if (it->used && it->status_dirty && !it->status_in_flight) {
            try_flush_item_status(i);
        }
        if (it->used && it->state == MC_TX_ST_TERMINAL && !it->status_in_flight &&
            !side->status_h.active && !it->status_dirty) {
            free_tx_slot(i);
        }
    }
}

static void process_radio_tx(uint64_t now_ms)
{
    if (s_radio.kind != 0) {
        if (s_radio.ticket_active) {
            mc_lp_result_t res;
            int prc = mc_lp_poll(s_radio.ticket, &res);
            if (prc == MC_LP_POLL_PENDING) return;
            s_radio.ticket_active = false;

            if (s_radio.kind == 1) {
                uint8_t slot = s_radio.slot;
                if (slot < MC_CORE_TX_POOL_SLOTS && s_tx[slot].used && s_tx[slot].state == MC_TX_ST_RADIO) {
                    mc_tx_item_t *it = &s_tx[slot];
                    bool ok = (prc == MC_LP_POLL_DONE && res.status == MC_LP_TICKET_OK &&
                               res.tx_result == TX_RESULT_SUCCESS);
                    meshcore_shared_t *sh_diag = mc_lp_gw_shared();
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
                    uint16_t last_irq_diag = sh_diag->lp_last_irq;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
#if !(defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG)
                    uint16_t last_irq_diag = 0;
#endif
                    ESP_LOGI(TAG, "TX_END slot=%u kind=%d att=%u prc=%d st=%d txres=%u el_ms=%lu sh_txlen=%u cmd=%u lp_txstep=%u last_irq=%04x",
                             (unsigned)slot, (int)it->chat_key.kind, (unsigned)it->attempt, prc, (int)res.status,
                             (unsigned)res.tx_result, (unsigned long)res.elapsed_ms, (unsigned)sh_diag->tx_len,
                             (unsigned)sh_diag->command, (unsigned)sh_diag->lp_tx_step,
                             (unsigned)last_irq_diag);
                    uint32_t f = mc_tx_item_on_radio_done(it, ok, now_ms, s_radio.is_flood,
                                                          s_radio.airtime_ms, s_radio.path_hash_count);
                    if (!ok && it->used) {
                        if (res.status == MC_LP_TICKET_TIMEOUT && it->reason == MC_MSG_REASON_TX_FAIL) {
                            it->reason = MC_MSG_REASON_TIMEOUT;
                        }
                        s_stats.tx_radio_fail++;
                    } else if (ok) {
                        s_stats.tx_radio_ok++;
                    }
                    if (ok && s_radio_last_pkt_len > 0) {
                        meshcore_storage_note_tx_packet_seen(s_radio_last_pkt, (uint8_t)s_radio_last_pkt_len);
                    }
                    if (it->used && it->state == MC_TX_ST_WAIT_ACK && it->ack_armed) {
                        mc_ack_table_add(&s_ack_table, it->expected_ack, slot, it->store_seq,
                                         it->attempt, it->ack_deadline_ms + 2000ULL);
                    }
                    if (!it->used || it->state != MC_TX_ST_QUEUED) {
                        /* apply ниже; при рестарте/terminal таблица обновлена */
                    }
                    apply_tx_flags(slot, f, now_ms);
                    /* Если повтор не нужен и слот завершён терминально — чистим старые записи ack таблицы */
                    if (s_tx[slot].used && s_tx[slot].state == MC_TX_ST_TERMINAL) {
                        mc_ack_table_remove_for_item(&s_ack_table, slot);
                    }
                }
            } else if (s_radio.kind == 2) {
                mc_adv_req_t meta = s_radio.adv_meta;
                bool ok = (prc == MC_LP_POLL_DONE && res.status == MC_LP_TICKET_OK &&
                           res.tx_result == TX_RESULT_SUCCESS);
                if (ok) { s_stats.tx_radio_ok++; MC_DIAG_INC(tx_radio_ok); }
                else { s_stats.tx_radio_fail++; MC_DIAG_INC(tx_radio_fail); }
                if (meta.request_id != 0) {
                    emit_req_completed(meta.sub, meta.open_gen, meta.request_id,
                                       ok ? MC_CLIENT_OK : MC_CLIENT_ERR_INTERNAL, 0, 0, false);
                }
            }
        }
        s_radio.kind = 0;
        return;
    }

    if (now_ms < s_next_radio_try_ms) return;

    /* Слот радио свободен. 1) пользовательские сообщения (priority 0..1), 2) фоновые/ручные ADVERT не вытесняют их */
    int slot = s_sleep_hold_new_tx ? -1 : prio_pop_next();
    if (slot >= 0) {
        mc_tx_item_t *it = &s_tx[slot];
        mc_tx_sidecar_t *side = &s_tx_side[slot];
        uint8_t pkt[256];
        uint16_t pkt_len = 0;

        uint8_t scope_key[16] = {0};
        uint8_t chan_hash = 0, ch_psk[32] = {0};
        const uint8_t *ch_psk_p = NULL;
        uint8_t path_hs = meshcore_storage_get_hash_size();
        mc_identity_t id;
        memset(&id, 0, sizeof(id));
        if (!meshcore_storage_snapshot_identity(&id)) return;

        int prc;
        uint32_t ts = it->msg_ts;
        if (it->chat_key.kind == MC_CHAT_DM) {
            meshcore_storage_get_flood_scope_key(scope_key);
            prc = mc_proto_build_txt(mc_crypto_esp_ops(), pkt, sizeof(pkt), &pkt_len,
                                     it->chat_key.u.contact.pub_key, id.pub_key,
                                     side->has_dm_sec ? side->dm_sec : NULL, it->text, ts, it->attempt,
                                     scope_key, it->expected_ack);
            if (prc == MC_PROTO_ERR_CRYPTO || (prc != MC_PROTO_OK && !side->has_dm_sec)) {
                /* fallback: пересчитать shared через repository */
                uint8_t sec[32];
                if (mc_repo_dm_shared_secret(it->chat_key.u.contact.pub_key, sec)) {
                    memcpy(side->dm_sec, sec, 32);
                    side->has_dm_sec = true;
                    memset(sec, 0, sizeof(sec));
                    prc = mc_proto_build_txt(mc_crypto_esp_ops(), pkt, sizeof(pkt), &pkt_len,
                                             it->chat_key.u.contact.pub_key, id.pub_key,
                                             side->dm_sec, it->text, ts, it->attempt,
                                             scope_key, it->expected_ack);
                }
            }
        } else {
            mc_channel_t ch;
            if (!mc_repo_find_channel(it->chat_key.u.channel_slot, &ch)) {
                prc = MC_PROTO_ERR_ARG;
            } else {
                chan_hash = ch.hash;
                memcpy(ch_psk, ch.psk, 32);
                ch_psk_p = ch_psk;
                meshcore_storage_resolve_channel_scope_key(&ch, scope_key);
                prc = mc_proto_build_grp(mc_crypto_esp_ops(), pkt, sizeof(pkt), &pkt_len,
                                         chan_hash, ch_psk_p, id.name, it->text, ts, path_hs,
                                         scope_key, false);
            }
        }

        mc_lora_config_t lc;
        bool lc_ok = meshcore_get_lora_config_snapshot(&lc);
        memset(&id, 0, sizeof(id));
        memset(ch_psk, 0, sizeof(ch_psk));

        if (prc != MC_PROTO_OK || pkt_len == 0 || !lc_ok) {
            mc_tx_item_on_radio_started(it, now_ms, 100);
            uint32_t f = mc_tx_item_on_radio_done(it, false, now_ms, true, 100, 0);
            apply_tx_flags((uint8_t)slot, f, now_ms);
            return;
        }

        mc_lp_ticket_t ticket = 0;
        esp_err_t trc = mc_lp_tx_start(pkt, (uint8_t)(pkt_len > 255u ? 255u : pkt_len),
                                       &ticket, MC_CORE_RADIO_TICKET_TIMEOUT);
        if (trc != ESP_OK) {
            if (trc == ESP_ERR_INVALID_STATE) {
                /* Радио/LP занято — не ошибка доставки, вернём в очередь без блокировки задачи */
                prio_push(it->priority, (uint8_t)slot);
                s_next_radio_try_ms = now_ms + 40ULL;
                return;
            }
            /* Внешний/тестовый отказ enqueue/TX (например forced TX fail) — сразу FAILED */
            mc_tx_item_on_radio_started(it, now_ms, 100);
            uint32_t f = mc_tx_item_on_radio_done(it, false, now_ms, true, 100, 0);
            apply_tx_flags((uint8_t)slot, f, now_ms);
            return;
        }

        mc_proto_hdr_t ph;
        uint8_t route = MC_ROUTE_FLOOD;
        uint8_t phc = 0;
        bool is_flood = true;
        if (mc_proto_parse_header(pkt, pkt_len, &ph) == MC_PROTO_OK) {
            route = ph.route;
            is_flood = (route == MC_ROUTE_FLOOD || route == MC_ROUTE_TRANSPORT_FLOOD);
            phc = (ph.path_hash_size > 0) ? (uint8_t)(ph.path_bytes_len / ph.path_hash_size) : 0u;
        }
        uint32_t air_ms = mc_proto_est_airtime_ms(lc.spreading_factor, lc.bandwidth, lc.coding_rate,
                                                  lc.preamble_length, pkt_len);

        uint16_t saved_len = (pkt_len > sizeof(s_radio_last_pkt)) ? sizeof(s_radio_last_pkt) : pkt_len;
        memcpy(s_radio_last_pkt, pkt, saved_len);
        s_radio_last_pkt_len = saved_len;
        mc_tx_item_on_radio_started(it, now_ms, MC_CORE_RADIO_WATCHDOG_MS);
        s_stats.tx_attempts_total++;
        s_radio.kind = 1;
        s_radio.slot = (uint8_t)slot;
        s_radio.airtime_ms = air_ms;
        s_radio.route = route;
        s_radio.path_hash_count = phc;
        s_radio.is_flood = is_flood;
        s_radio.ticket = ticket;
        s_radio.ticket_active = true;
        ESP_LOGI(TAG, "TX_START slot=%d kind=%d att=%u len=%u el_air_ms=%u hex0=%02X%02X%02X%02X%02X%02X%02X%02X",
                 slot, (int)it->chat_key.kind, (unsigned)it->attempt, (unsigned)pkt_len, (unsigned)air_ms,
                 pkt[0], pkt[1], pkt[2], pkt[3], pkt[4], pkt[5], pkt[6], pkt[7]);
        return;
    }

    /* Нет готовых пользовательских сообщений — проверим очередь ADVERT (в quiesce новые ADVERT не стартуют) */
    if (s_adv_q_n > 0 && !s_sleep_quiesce) {
        mc_adv_req_t meta = s_adv_q[s_adv_q_r];

        uint8_t pkt[256];
        uint16_t pkt_len = 0;
        if (mc_repo_build_advert_pkt(pkt, sizeof(pkt), &pkt_len) != MC_PROTO_OK || pkt_len == 0 || pkt_len > 255u) {
            s_adv_q_r = (uint8_t)((s_adv_q_r + 1u) % MC_CORE_ADV_QUEUE);
            s_adv_q_n--;
            emit_req_completed(meta.sub, meta.open_gen, meta.request_id, MC_CLIENT_ERR_INTERNAL, -1, 0, false);
            return;
        }
        mc_lp_ticket_t ticket = 0;
        esp_err_t trc = mc_lp_tx_start(pkt, (uint8_t)pkt_len, &ticket, MC_CORE_RADIO_TICKET_TIMEOUT);
        if (trc != ESP_OK) {
            if (trc == ESP_ERR_INVALID_STATE) {
                s_next_radio_try_ms = now_ms + 40ULL;
                return;
            }
            s_adv_q_r = (uint8_t)((s_adv_q_r + 1u) % MC_CORE_ADV_QUEUE);
            s_adv_q_n--;
            emit_req_completed(meta.sub, meta.open_gen, meta.request_id, MC_CLIENT_ERR_INTERNAL, -2, 0, false);
            return;
        }
        s_adv_q_r = (uint8_t)((s_adv_q_r + 1u) % MC_CORE_ADV_QUEUE);
        s_adv_q_n--;
        MC_DIAG_INC(tx_queued);
        s_radio_last_pkt_len = 0;
        s_radio.kind = 2;
        s_radio.ticket = ticket;
        s_radio.ticket_active = true;
        s_radio.adv_meta = meta;
    }
}

/* ---- LoRa reconfig без блокировки mc_core_task ---- */

static bool lora_try_start_ticket(uint64_t now_ms)
{
    mc_lp_ticket_t ticket = 0;
    if (mc_lp_reconfig_start(&s_lora_job.cfg, &ticket, 5000u) != ESP_OK) return false;
    s_lora_job.ticket = ticket;
    s_lora_job.ticket_active = true;
    s_lora_job.stage = 1;
    s_lora_job.deadline_ms = now_ms + 8000ULL;
    return true;
}

static void process_lora_job(uint64_t now_ms)
{
    if (!s_lora_job.active) return;

    if (s_lora_job.stage == 0) {
        if (lora_try_start_ticket(now_ms)) return;
        if (now_ms >= s_lora_job.deadline_ms) {
            s_lora_job.active = false;
            emit_req_completed(s_lora_job.sub, s_lora_job.open_gen, s_lora_job.request_id,
                               MC_CLIENT_ERR_TIMEOUT, ESP_ERR_TIMEOUT, 0, false);
        }
        return;
    }

    mc_lp_result_t res;
    int prc = mc_lp_poll(s_lora_job.ticket, &res);
    if (prc == MC_LP_POLL_PENDING) {
        if (now_ms < s_lora_job.deadline_ms) return;
        res.status = MC_LP_TICKET_TIMEOUT;
        prc = MC_LP_POLL_DONE;
    }

    if (!s_lora_job.rollback) {
        uint8_t err_after = res.sx_err;
        bool lp_ready = (res.lp_initialized != 0);
        if (prc == MC_LP_POLL_DONE && res.status == MC_LP_TICKET_OK && err_after == s_lora_job.sx_err_before && lp_ready) {
            meshcore_manager_persist_lora_config(&s_lora_job.cfg);
            emit_radio_status_changed();
            emit_req_completed(s_lora_job.sub, s_lora_job.open_gen, s_lora_job.request_id, MC_CLIENT_OK, 0, 0, false);
            s_lora_job.active = false;
            return;
        }
        /* Rollback на старую конфигурацию */
        ESP_LOGW(TAG, "LoRa reconfig via ticket failed (st=%d sx %02X->%02X init=%d) — rollback",
                 (int)res.status, (unsigned)s_lora_job.sx_err_before, (unsigned)err_after, (int)res.lp_initialized);
        s_lora_job.rollback = true;
        s_lora_job.cfg = s_lora_job.old_cfg;
        s_lora_job.stage = 0;
        s_lora_job.deadline_ms = now_ms + 5000ULL;
        return;
    }

    /* Rollback завершён */
    emit_req_completed(s_lora_job.sub, s_lora_job.open_gen, s_lora_job.request_id,
                       MC_CLIENT_ERR_INTERNAL, ESP_FAIL, 0, false);
    s_lora_job.active = false;
}

/* ---- Команды клиента и трекеры асинхронных store-операций ---- */

static void batch_acc_record(uint8_t sub, uint32_t open_gen, uint32_t request_id, uint16_t part_total,
                             mc_client_err_t code, int removed_delta)
{
    mc_batch_acc_t *b = NULL;
    mc_batch_acc_t *empty = NULL;
    for (int i = 0; i < MC_CORE_BATCH_TRACK_MAX; i++) {
        if (s_batches[i].active && s_batches[i].request_id == request_id) { b = &s_batches[i]; break; }
        if (!s_batches[i].active && !empty) empty = &s_batches[i];
    }
    if (!b) {
        if (!empty) {
            emit_req_completed(sub, open_gen, request_id, MC_CLIENT_ERR_INTERNAL, -1, 0, false);
            return;
        }
        memset(empty, 0, sizeof(*empty));
        b = empty;
        b->active = true;
        b->request_id = request_id;
        b->remaining = (int)part_total;
        b->code = (int)MC_CLIENT_OK;
        b->sub = sub;
        b->open_gen = open_gen;
    }
    if (code != MC_CLIENT_OK && b->code == (int)MC_CLIENT_OK) b->code = (int)code;
    b->detail += removed_delta;
    b->remaining--;

    if (b->remaining <= 0) {
        uint8_t esub = b->sub;
        uint32_t egen = b->open_gen;
        uint32_t ereq = b->request_id;
        int32_t ecode = b->code;
        int32_t edetail = b->detail;
        b->active = false;
        emit_req_completed(esub, egen, ereq, (mc_client_err_t)ecode, edetail, 0, false);
        emit_contacts_changed(NULL, 0);
        emit_summary_now();
    }
}

static void free_track(mc_cmd_track_t *t)
{
    memset(t, 0, sizeof(*t));
}

static mc_cmd_track_t *alloc_track(const mc_client_cmd_t *c, uint64_t now_ms)
{
    mc_cmd_track_t *empty = NULL;
    for (int i = 0; i < MC_CORE_CMD_TRACK_SLOTS; i++) {
        if (!s_tracks[i].used) { empty = &s_tracks[i]; break; }
    }
    if (!empty) return NULL;
    memset(empty, 0, sizeof(*empty));
    empty->used = true;
    empty->cmd = *c;
    empty->deadline_ms = now_ms + MC_CORE_STORE_TIMEOUT_MS;
    return empty;
}

static void track_emit_completed(mc_cmd_track_t *t, mc_client_err_t code, int32_t detail, uint8_t slot, bool has_slot)
{
    emit_req_completed(t->cmd.sub_index, t->cmd.open_gen, t->cmd.request_id, code, detail, slot, has_slot);
}

static void finish_track(mc_cmd_track_t *t, mc_client_err_t code, int32_t detail, uint8_t slot, bool has_slot)
{
    track_emit_completed(t, code, detail, slot, has_slot);
    free_track(t);
}

static bool submit_upsert_save(mc_cmd_track_t *t, uint8_t slot)
{
    t->cmd.u.upsert_channel.slot_or_auto = slot;
    if (!meshcore_storage_set_channel_ram(slot, t->text_copy,
                                          t->cmd.u.upsert_channel.psk, t->cmd.u.upsert_channel.psk_len)) {
        track_emit_completed(t, MC_CLIENT_ERR_STORAGE_UNAVAILABLE, -1, slot, true);
        return false;
    }
    if (!meshcore_storage_async_save_channels(&t->h)) {
        track_emit_completed(t, MC_CLIENT_ERR_STORAGE_UNAVAILABLE, -2, slot, true);
        return false;
    }
    t->started = true;
    return true;
}

static void drive_track(mc_cmd_track_t *t, uint64_t now_ms)
{
    if (!t->used) return;
    const mc_client_cmd_t *c = &t->cmd;

    if (t->h.active) {
        mc_async_store_result_t res;
        int prc = meshcore_storage_async_poll(&t->h, &res);
        if (prc == 0) {
            if (now_ms < t->deadline_ms) return;
            meshcore_storage_async_cancel(&t->h);
            finish_track(t, MC_CLIENT_ERR_STORAGE_UNAVAILABLE, ESP_ERR_TIMEOUT, 0, false);
            return;
        }
        /* Завершён очередной шаг store */
        bool ok = (prc == 1 && res.err == ESP_OK);

        switch (c->type) {
        case MC_CMD_MARK_READ:
        case MC_CMD_MARK_READ_UPTO: {
            mc_client_err_t code = ok ? MC_CLIENT_OK : (res.err == ESP_ERR_NOT_FOUND ? MC_CLIENT_ERR_NOT_FOUND : MC_CLIENT_ERR_STORAGE_UNAVAILABLE);
            if (code == MC_CLIENT_OK) emit_summary_and_lists_for_chat(&c->u.mark_read.chat);
            finish_track(t, code, (int32_t)res.err, 0, false);
            return;
        }
        case MC_CMD_CLEAR_CHAT: {
            mc_chat_key_t ck = c->u.clear_chat.chat;
            mc_client_err_t code = ok ? MC_CLIENT_OK : (res.err == ESP_ERR_NOT_FOUND ? MC_CLIENT_ERR_NOT_FOUND : MC_CLIENT_ERR_STORAGE_UNAVAILABLE);
            if (code == MC_CLIENT_OK) emit_summary_and_lists_for_chat(&ck);
            finish_track(t, code, (int32_t)res.err, 0, false);
            return;
        }
        case MC_CMD_REMOVE_CONTACT: {
            mc_client_err_t code = MC_CLIENT_ERR_STORAGE_UNAVAILABLE;
            if (ok) code = (res.result == -1) ? MC_CLIENT_ERR_NOT_FOUND : MC_CLIENT_OK;
            if (code == MC_CLIENT_OK) {
                emit_contacts_changed(c->u.remove_contact.id.pub_key, 0);
                emit_summary_now();
            }
            finish_track(t, code, 0, 0, false);
            return;
        }
        case MC_CMD_REMOVE_CONTACTS: {
            int r = res.result;
            if (!ok) t->any_fail = true;
            else if (r == -1) t->any_not_found = true;
            else if (r == 0) t->removed++;
            t->next_id++;
            break; /* продолжаем следующий элемент ниже */
        }
        case MC_CMD_CLEAR_CONTACTS: {
            uint16_t rem = 0;
            meshcore_storage_snapshot_contacts(NULL, 0, &rem, NULL, 200);
            mc_client_err_t code = (ok && rem == 0) ? MC_CLIENT_OK : MC_CLIENT_ERR_STORAGE_UNAVAILABLE;
            if (code == MC_CLIENT_OK) {
                emit_contacts_changed(NULL, 0);
                emit_summary_now();
            }
            finish_track(t, code, 0, 0, false);
            return;
        }
        case MC_CMD_UPSERT_CHANNEL: {
            uint8_t slot = t->aux_u8;
            mc_channel_t after;
            bool vok = ok && mc_repo_find_channel(slot, &after) && strcmp(after.name, t->text_copy) == 0;
            if (vok) {
                emit_channels_changed(slot);
                emit_summary_now();
            }
            finish_track(t, vok ? MC_CLIENT_OK : MC_CLIENT_ERR_STORAGE_UNAVAILABLE,
                         vok ? 0 : (int32_t)res.err, slot, true);
            return;
        }
        case MC_CMD_REMOVE_CHANNEL: {
            uint8_t slot = c->u.remove_channel.slot;
            meshcore_storage_sync_channel_hashes();
            bool vok = ok && !meshcore_storage_find_channel_by_slot(slot, NULL, NULL);
            if (vok) {
                emit_channels_changed(slot);
                emit_summary_now();
            }
            finish_track(t, vok ? MC_CLIENT_OK : MC_CLIENT_ERR_STORAGE_UNAVAILABLE, (int32_t)res.err, slot, true);
            return;
        }
        case MC_CMD_SET_CHANNEL_SCOPE: {
            uint8_t slot = c->u.channel_scope.slot;
            const char *sc = c->u.channel_scope.scope;
            char expect[MC_CLIENT_SCOPE_NAME_LEN] = {0};
            if (strcmp(sc, "*") == 0) snprintf(expect, sizeof(expect), "*");
            else if (sc[0] != '\0') snprintf(expect, sizeof(expect), "#%s", (sc[0] == '#') ? sc + 1 : sc);
            mc_channel_t after;
            bool vok = ok && mc_repo_find_channel(slot, &after) && strncmp(after.scope, expect, MC_CLIENT_SCOPE_NAME_LEN) == 0;
            if (vok) emit_channels_changed(slot);
            finish_track(t, vok ? MC_CLIENT_OK : MC_CLIENT_ERR_INVALID_ARG, (int32_t)res.err, slot, true);
            return;
        }
        case MC_CMD_SET_CHANNEL_RETENTION: {
            uint8_t slot = c->u.channel_retention.slot;
            mc_channel_t after;
            bool vok = ok && mc_repo_find_channel(slot, &after) &&
                       after.retention_sec == c->u.channel_retention.retention_sec;
            if (vok) emit_channels_changed(slot);
            finish_track(t, vok ? MC_CLIENT_OK : MC_CLIENT_ERR_STORAGE_UNAVAILABLE, (int32_t)res.err, slot, true);
            return;
        }
        case MC_CMD_SET_NAME: {
            mc_identity_t idt;
            memset(&idt, 0, sizeof(idt));
            bool vok = ok && meshcore_storage_snapshot_identity(&idt) &&
                       strcmp(idt.name, c->u.set_name.name) == 0;
            memset(&idt, 0, sizeof(idt));
            finish_track(t, vok ? MC_CLIENT_OK : MC_CLIENT_ERR_STORAGE_UNAVAILABLE, (int32_t)res.err, 0, false);
            return;
        }
        default:
            finish_track(t, MC_CLIENT_ERR_UNSUPPORTED, 0, 0, false);
            return;
        }
        return;
    }

    /* Не активный store handle: старт следующего шага (для REMOVE_CONTACTS — следующего id) */
    if (c->type == MC_CMD_REMOVE_CONTACTS) {
        uint16_t count = c->u.remove_contacts.count;
        while (t->next_id < count) {
            uint16_t idx = t->next_id;
            if (meshcore_storage_async_remove_contact(&t->h, c->u.remove_contacts.ids[idx].pub_key)) {
                t->deadline_ms = now_ms + MC_CORE_STORE_TIMEOUT_MS;
                return;
            }
            /* Пул временно занят — попробуем на следующем тике */
            if (now_ms >= t->deadline_ms) {
                t->any_fail = true;
                t->next_id++;
                continue;
            }
            return;
        }

        mc_client_err_t pcode = t->any_fail ? MC_CLIENT_ERR_STORAGE_UNAVAILABLE
                                            : (t->any_not_found ? MC_CLIENT_ERR_NOT_FOUND : MC_CLIENT_OK);
        if (c->part_total > 1) {
            batch_acc_record(c->sub_index, c->open_gen, c->request_id, c->part_total, pcode, t->removed);
            free_track(t);
            return;
        }
        if (t->removed > 0) {
            emit_contacts_changed(NULL, 0);
            emit_summary_now();
        }
        finish_track(t, pcode, t->removed, 0, false);
        return;
    }

    bool started = false;
    switch (c->type) {
    case MC_CMD_MARK_READ:
    case MC_CMD_MARK_READ_UPTO: {
        bool upto = (c->type == MC_CMD_MARK_READ_UPTO);
        const mc_chat_key_t *ck = &c->u.mark_read.chat;
        started = meshcore_storage_async_mark_read(&t->h, ck->kind == MC_CHAT_DM,
                                                   ck->kind == MC_CHAT_DM ? ck->u.contact.pub_key : NULL,
                                                   ck->kind == MC_CHAT_DM ? 0 : ck->u.channel_slot,
                                                   !upto, upto ? c->u.mark_read.last_read_seq : 0u);
        break;
    }
    case MC_CMD_CLEAR_CHAT: {
        const mc_chat_key_t *ck = &c->u.clear_chat.chat;
        started = meshcore_storage_async_clear_chat(&t->h, ck->kind == MC_CHAT_DM,
                                                    ck->kind == MC_CHAT_DM ? ck->u.contact.pub_key : NULL,
                                                    ck->kind == MC_CHAT_DM ? 0 : ck->u.channel_slot);
        break;
    }
    case MC_CMD_REMOVE_CONTACT:
        started = meshcore_storage_async_remove_contact(&t->h, c->u.remove_contact.id.pub_key);
        break;
    case MC_CMD_CLEAR_CONTACTS:
        started = meshcore_storage_async_clear_contacts(&t->h);
        break;
    case MC_CMD_UPSERT_CHANNEL: {
        uint8_t slot = c->u.upsert_channel.slot_or_auto;
        uint8_t psk[32];
        uint8_t psk_len = c->u.upsert_channel.psk_len;
        mc_channel_t exist;
        if (slot == MC_CHANNEL_SLOT_AUTO) {
            bool used[MC_CLIENT_MAX_CHANNELS] = {false};
            uint8_t ch_cnt = 0;
            if (!s_ch_snap_psram) {
                finish_track(t, MC_CLIENT_ERR_STORAGE_UNAVAILABLE, 0, 0, false);
                return;
            }
            int copied = meshcore_storage_snapshot_channels(s_ch_snap_psram, MC_STORE_MAX_CHANNELS, &ch_cnt);
            if (copied < 0) {
                finish_track(t, MC_CLIENT_ERR_STORAGE_UNAVAILABLE, 0, 0, false);
                return;
            }
            for (int i = 0; i < copied; i++) {
                if (s_ch_snap_psram[i].index < MC_CLIENT_MAX_CHANNELS) used[s_ch_snap_psram[i].index] = true;
            }
            int chosen = -1;
            for (int s = 0; s < MC_CLIENT_MAX_CHANNELS; s++) {
                if (!used[s]) { chosen = s; break; }
            }
            if (chosen < 0) {
                finish_track(t, MC_CLIENT_ERR_STORAGE_FULL, 0, 0, false);
                return;
            }
            slot = (uint8_t)chosen;
        }
        if (psk_len == 0) {
            if (!mc_repo_find_channel(slot, &exist) || exist.psk_len == 0) {
                finish_track(t, MC_CLIENT_ERR_INVALID_ARG, -1, slot, true);
                return;
            }
            memcpy(psk, exist.psk, sizeof(psk));
            psk_len = exist.psk_len;
        } else {
            memcpy(psk, c->u.upsert_channel.psk, sizeof(psk));
        }

        t->aux_u8 = slot;
        const char *name = c->u.upsert_channel.name;
        if (name[0] == '\0') {
            if (mc_repo_find_channel(slot, &exist)) name = exist.name;
        }
        snprintf(t->text_copy, sizeof(t->text_copy), "%s", name);

        t->cmd.u.upsert_channel.psk_len = psk_len;
        memcpy(t->cmd.u.upsert_channel.psk, psk, 32);
        t->cmd.u.upsert_channel.slot_or_auto = slot;
        t->cmd.u.upsert_channel.name[0] = '\0';
        memcpy(t->cmd.u.upsert_channel.name, t->text_copy, sizeof(t->cmd.u.upsert_channel.name) - 1u);
        t->cmd.u.upsert_channel.name[sizeof(t->cmd.u.upsert_channel.name) - 1u] = '\0';

        started = submit_upsert_save(t, slot);
        if (!started) { free_track(t); return; }
        return;
    }
    case MC_CMD_REMOVE_CHANNEL:
        if (!meshcore_storage_find_channel_by_slot(c->u.remove_channel.slot, NULL, NULL)) {
            finish_track(t, MC_CLIENT_ERR_NOT_FOUND, 0, c->u.remove_channel.slot, true);
            return;
        }
        started = meshcore_storage_async_remove_channel(&t->h, c->u.remove_channel.slot);
        break;
    case MC_CMD_SET_CHANNEL_SCOPE:
        if (!meshcore_storage_find_channel_by_slot(c->u.channel_scope.slot, NULL, NULL)) {
            finish_track(t, MC_CLIENT_ERR_NOT_FOUND, 0, c->u.channel_scope.slot, true);
            return;
        }
        if (!meshcore_storage_set_channel_scope_ram(c->u.channel_scope.slot, c->u.channel_scope.scope)) {
            finish_track(t, MC_CLIENT_ERR_INVALID_ARG, 0, c->u.channel_scope.slot, true);
            return;
        }
        started = meshcore_storage_async_save_channels(&t->h);
        break;
    case MC_CMD_SET_CHANNEL_RETENTION:
        if (!meshcore_storage_find_channel_by_slot(c->u.channel_retention.slot, NULL, NULL)) {
            finish_track(t, MC_CLIENT_ERR_NOT_FOUND, 0, c->u.channel_retention.slot, true);
            return;
        }
        if (!meshcore_storage_set_channel_retention_ram(c->u.channel_retention.slot, c->u.channel_retention.retention_sec)) {
            finish_track(t, MC_CLIENT_ERR_NOT_FOUND, 0, c->u.channel_retention.slot, true);
            return;
        }
        started = meshcore_storage_async_save_channels(&t->h);
        break;
    case MC_CMD_SET_NAME:
        if (!meshcore_storage_set_name_ram(c->u.set_name.name)) {
            finish_track(t, MC_CLIENT_ERR_STORAGE_UNAVAILABLE, 0, 0, false);
            return;
        }
        started = meshcore_storage_async_save_identity(&t->h);
        break;
    default:
        finish_track(t, MC_CLIENT_ERR_UNSUPPORTED, 0, 0, false);
        return;
    }

    if (started) {
        t->started = true;
        t->deadline_ms = now_ms + MC_CORE_STORE_TIMEOUT_MS;
    } else if (now_ms >= t->deadline_ms) {
        finish_track(t, MC_CLIENT_ERR_STORAGE_UNAVAILABLE, ESP_ERR_TIMEOUT, 0, false);
    }
}

static void process_tracks(uint64_t now_ms)
{
    for (int i = 0; i < MC_CORE_CMD_TRACK_SLOTS; i++) {
        if (s_tracks[i].used) drive_track(&s_tracks[i], now_ms);
    }
}

static void process_retry_jobs(uint64_t now_ms)
{
    for (int i = 0; i < MC_CORE_RETRY_SLOTS; i++) {
        mc_retry_job_t *j = &s_retry_jobs[i];
        if (!j->used) continue;
        mc_async_store_result_t res;
        int prc = meshcore_storage_async_poll(&j->h, &res);
        if (prc == 1) {
            bool found = (res.err == ESP_OK && res.result == 1);
            if (found) {
                char txt[MC_STORE_MAX_MSG_TEXT];
                memcpy(txt, j->msg.text, sizeof(txt) - 1u);
                txt[sizeof(txt) - 1u] = '\0';
                int max_lim = 0;
                if (mc_repo_validate_text_for_chat(&j->chat, txt, &max_lim)) {
                    start_outgoing_item(j->chat, txt, j->request_id, j->sub, j->open_gen, 1);
                } else {
                    emit_req_completed(j->sub, j->open_gen, j->request_id, MC_CLIENT_ERR_INVALID_ARG, -1, 0, false);
                }
            } else {
                mc_client_err_t code = (res.err == ESP_OK) ? MC_CLIENT_ERR_NOT_FOUND : MC_CLIENT_ERR_STORAGE_UNAVAILABLE;
                emit_req_completed(j->sub, j->open_gen, j->request_id, code, (int32_t)res.err, 0, false);
            }
            memset(j, 0, sizeof(*j));
        } else if (prc == -1 || now_ms >= j->deadline_ms) {
            meshcore_storage_async_cancel(&j->h);
            emit_req_completed(j->sub, j->open_gen, j->request_id, MC_CLIENT_ERR_STORAGE_UNAVAILABLE,
                               ESP_ERR_TIMEOUT, 0, false);
            memset(j, 0, sizeof(*j));
        }
    }
}

static void handle_client_cmd(const mc_client_cmd_t *c, uint64_t now_ms)
{
    if (s_mode == MC_CORE_MODE_QUIESCING_SLEEP) {
        emit_req_completed(c->sub_index, c->open_gen, c->request_id, MC_CLIENT_ERR_BUSY_QUIESCING, 0, 0, false);
        return;
    }
    switch (c->type) {
    case MC_CMD_SEND_DM: {
        if (s_mode == MC_CORE_MODE_QUIESCING_SLEEP) {
            emit_req_completed(c->sub_index, c->open_gen, c->request_id, MC_CLIENT_ERR_BUSY_QUIESCING, 0, 0, false);
            return;
        }
        mc_chat_key_t chat = mc_chat_key_dm(c->u.send_dm.to.pub_key);
        int max_lim = 0;
        if (!mc_repo_validate_text_for_chat(&chat, c->u.send_dm.text, &max_lim)) {
            emit_req_completed(c->sub_index, c->open_gen, c->request_id, MC_CLIENT_ERR_INVALID_ARG, 0, 0, false);
            return;
        }
        start_outgoing_item(chat, c->u.send_dm.text, c->request_id, c->sub_index, c->open_gen, 1);
        return;
    }
    case MC_CMD_SEND_CHANNEL: {
        if (s_mode == MC_CORE_MODE_QUIESCING_SLEEP) {
            emit_req_completed(c->sub_index, c->open_gen, c->request_id, MC_CLIENT_ERR_BUSY_QUIESCING, 0, 0, false);
            return;
        }
        mc_chat_key_t chat = mc_chat_key_channel(c->u.send_channel.slot);
        int max_lim = 0;
        if (!mc_repo_validate_text_for_chat(&chat, c->u.send_channel.text, &max_lim)) {
            emit_req_completed(c->sub_index, c->open_gen, c->request_id, MC_CLIENT_ERR_INVALID_ARG, 0, 0, false);
            return;
        }
        start_outgoing_item(chat, c->u.send_channel.text, c->request_id, c->sub_index, c->open_gen, 1);
        return;
    }
    case MC_CMD_SEND_ADVERT: {
        if (s_adv_q_n >= MC_CORE_ADV_QUEUE) {
            emit_req_completed(c->sub_index, c->open_gen, c->request_id, MC_CLIENT_ERR_QUEUE_FULL, 0, 0, false);
            return;
        }
        mc_adv_req_t *m = &s_adv_q[s_adv_q_w];
        m->used = true;
        m->request_id = c->request_id;
        m->sub = c->sub_index;
        m->open_gen = c->open_gen;
        s_adv_q_w = (uint8_t)((s_adv_q_w + 1u) % MC_CORE_ADV_QUEUE);
        s_adv_q_n++;
        return;
    }
    case MC_CMD_RETRY_MSG: {
        mc_chat_key_t ck = c->u.retry_msg.chat;
        for (int i = 0; i < MC_CORE_RETRY_SLOTS; i++) {
            if (!s_retry_jobs[i].used) {
                mc_retry_job_t *j = &s_retry_jobs[i];
                memset(j, 0, sizeof(*j));
                j->chat = ck;
                j->request_id = c->request_id;
                j->sub = c->sub_index;
                j->open_gen = c->open_gen;
                j->deadline_ms = now_ms + MC_CORE_STORE_TIMEOUT_MS;
                if (meshcore_storage_async_load_by_seq(&j->h, ck.kind == MC_CHAT_DM,
                                                       ck.kind == MC_CHAT_DM ? ck.u.contact.pub_key : NULL,
                                                       ck.kind == MC_CHAT_DM ? 0 : ck.u.channel_slot,
                                                       c->u.retry_msg.seq, &j->msg)) {
                    j->used = true;
                    return;
                }
            }
        }
        emit_req_completed(c->sub_index, c->open_gen, c->request_id, MC_CLIENT_ERR_QUEUE_FULL, 0, 0, false);
        return;
    }
    case MC_CMD_SET_LORA: {
        if (s_lora_job.active) {
            emit_req_completed(c->sub_index, c->open_gen, c->request_id, MC_CLIENT_ERR_QUEUE_FULL, -1, 0, false);
            return;
        }
        memset(&s_lora_job, 0, sizeof(s_lora_job));
        s_lora_job.cfg.frequency_hz = c->u.set_lora.cfg.frequency_hz;
        s_lora_job.cfg.spreading_factor = c->u.set_lora.cfg.spreading_factor;
        s_lora_job.cfg.bandwidth = c->u.set_lora.cfg.bandwidth;
        s_lora_job.cfg.coding_rate = c->u.set_lora.cfg.coding_rate;
        s_lora_job.cfg.preamble_length = c->u.set_lora.cfg.preamble_length;
        s_lora_job.cfg.sync_word = c->u.set_lora.cfg.sync_word;
        s_lora_job.cfg.tx_power = c->u.set_lora.cfg.tx_power;
        if (!meshcore_get_lora_config_snapshot(&s_lora_job.old_cfg)) {
            emit_req_completed(c->sub_index, c->open_gen, c->request_id, MC_CLIENT_ERR_INTERNAL, 0, 0, false);
            return;
        }
        s_lora_job.sx_err_before = mc_lp_gw_shared()->sx1262_error;
        s_lora_job.active = true;
        s_lora_job.stage = 0;
        s_lora_job.rollback = false;
        s_lora_job.deadline_ms = now_ms + 10000ULL;
        s_lora_job.request_id = c->request_id;
        s_lora_job.sub = c->sub_index;
        s_lora_job.open_gen = c->open_gen;
        return;
    }

    case MC_CMD_SET_HASH_SIZE: {
        meshcore_storage_set_hash_size(c->u.set_hash.size);
        mc_client_err_t code = (meshcore_storage_get_hash_size() == c->u.set_hash.size)
                               ? MC_CLIENT_OK : MC_CLIENT_ERR_INTERNAL;
        emit_req_completed(c->sub_index, c->open_gen, c->request_id, code, 0, 0, false);
        return;
    }
    case MC_CMD_SET_AUTO_ADD: {
        meshcore_storage_set_auto_add_mode(c->u.set_auto_add.mode);
        meshcore_shared_t *sh = mc_lp_gw_shared();
        sh->config_auto_add_mode = c->u.set_auto_add.mode;
        mc_client_err_t code = (meshcore_storage_get_auto_add_mode() == c->u.set_auto_add.mode)
                               ? MC_CLIENT_OK : MC_CLIENT_ERR_INTERNAL;
        emit_req_completed(c->sub_index, c->open_gen, c->request_id, code, 0, 0, false);
        return;
    }
    case MC_CMD_SET_PROMISC: {
        bool en = (c->u.set_promisc.enable != 0);
        meshcore_set_promisc(en);
        emit_req_completed(c->sub_index, c->open_gen, c->request_id,
                           (meshcore_get_promisc() == en) ? MC_CLIENT_OK : MC_CLIENT_ERR_INTERNAL, 0, 0, false);
        return;
    }
    case MC_CMD_SET_FLOOD_SCOPE: {
        const char *sc = c->u.set_scope.scope;
        meshcore_storage_set_flood_scope_name(sc);
        bool active = false;
        meshcore_storage_snapshot_settings_ram(NULL, NULL, NULL, 0, &active);
        bool want_unscoped = (sc[0] == '\0' || strcmp(sc, "*") == 0);
        mc_client_err_t code = (!want_unscoped && !active) ? MC_CLIENT_ERR_INVALID_ARG : MC_CLIENT_OK;
        emit_req_completed(c->sub_index, c->open_gen, c->request_id, code, 0, 0, false);
        emit_channels_changed(0xFF);
        return;
    }
    case MC_CMD_ADD_REGION: {
        bool added = meshcore_storage_add_region(c->u.region_name.name);
        mc_client_err_t code = MC_CLIENT_OK;
        if (!added) {
            if (meshcore_storage_find_region_index(c->u.region_name.name) >= 0) code = MC_CLIENT_OK;
            else {
                uint8_t rcount = 0;
                meshcore_storage_snapshot_regions(NULL, 0, &rcount);
                code = (rcount >= MC_CLIENT_MAX_KNOWN_REGIONS) ? MC_CLIENT_ERR_STORAGE_FULL : MC_CLIENT_ERR_INVALID_ARG;
            }
        }
        emit_req_completed(c->sub_index, c->open_gen, c->request_id, code, 0, 0, false);
        return;
    }
    case MC_CMD_REMOVE_REGION: {
        int ridx = meshcore_storage_find_region_index(c->u.region_name.name);
        mc_client_err_t code = MC_CLIENT_OK;
        if (ridx < 0) code = MC_CLIENT_ERR_NOT_FOUND;
        else if (!meshcore_storage_remove_region(ridx)) code = MC_CLIENT_ERR_STORAGE_UNAVAILABLE;
        emit_req_completed(c->sub_index, c->open_gen, c->request_id, code, 0, 0, false);
        return;
    }
    case MC_CMD_SET_CONTACT_FAV: {
        bool ok = meshcore_storage_set_contact_favorite_by_key(c->u.contact_fav.id.pub_key,
                                                               c->u.contact_fav.favorite != 0);
        if (ok) emit_contacts_changed(c->u.contact_fav.id.pub_key, 0);
        emit_req_completed(c->sub_index, c->open_gen, c->request_id,
                           ok ? MC_CLIENT_OK : MC_CLIENT_ERR_NOT_FOUND, 0, 0, false);
        return;
    }

    case MC_CMD_MARK_READ:
    case MC_CMD_MARK_READ_UPTO:
    case MC_CMD_CLEAR_CHAT:
    case MC_CMD_REMOVE_CONTACT:
    case MC_CMD_REMOVE_CONTACTS:
    case MC_CMD_CLEAR_CONTACTS:
    case MC_CMD_UPSERT_CHANNEL:
    case MC_CMD_REMOVE_CHANNEL:
    case MC_CMD_SET_CHANNEL_SCOPE:
    case MC_CMD_SET_CHANNEL_RETENTION:
    case MC_CMD_SET_NAME: {
        mc_cmd_track_t *t = alloc_track(c, now_ms);
        if (!t) {
            emit_req_completed(c->sub_index, c->open_gen, c->request_id, MC_CLIENT_ERR_QUEUE_FULL, 0, 0, false);
            return;
        }
        drive_track(t, now_ms);
        return;
    }

    default:
        emit_req_completed(c->sub_index, c->open_gen, c->request_id, MC_CLIENT_ERR_UNSUPPORTED, 0, 0, false);
        return;
    }
}

/* ---- Retention по решению core ---- */

static void process_retention(uint64_t now_ms)
{
    if (s_ret_h_active) {
        mc_async_store_result_t res;
        int prc = meshcore_storage_async_poll(&s_ret_h, &res);
        if (prc == 1) {
            s_ret_h_active = false;
            meshcore_storage_core_retention_set_busy(false);
            if (res.result > 0) {
                emit_channels_changed(s_ret_slot);
                emit_summary_now();
            }
        } else if (prc == -1) {
            s_ret_h_active = false;
            meshcore_storage_core_retention_set_busy(false);
        }
        return;
    }

    if (now_ms < s_ret_next_ms) return;
    s_ret_next_ms = now_ms + 60000ULL;

    meshcore_shared_t *sh = mc_lp_gw_shared();
    bool screen_awake = sleep_manager_is_screen_awake();
    bool quiescing = (s_mode == MC_CORE_MODE_QUIESCING_SLEEP || s_mode == MC_CORE_MODE_BOOT);
    bool allowed = mc_core_retention_allowed(screen_awake, sh->hp_core_active != 0, sh->wakeup_reason,
                                             sh->fram_msg_count, sh->fram_pending_drain,
                                             sh->buf_head, sh->buf_tail, s_rx.window_open, quiescing);
    if (!allowed || meshcore_is_drain_session_active()) return;

    if (!s_ch_snap_psram) return;
    uint8_t ch_cnt = 0;
    if (meshcore_storage_snapshot_channels(s_ch_snap_psram, MC_STORE_MAX_CHANNELS, &ch_cnt) < 0) return;
    if (ch_cnt > MC_STORE_MAX_CHANNELS) ch_cnt = MC_STORE_MAX_CHANNELS;
    mc_channel_t *chs = s_ch_snap_psram;
    if (ch_cnt == 0) return;

    uint32_t now_ts = mc_lp_gw_get_timestamp();
    for (uint8_t off = 0; off < ch_cnt; off++) {
        uint8_t i = (uint8_t)((s_ret_rr + off) % ch_cnt);
        uint32_t rsec = chs[i].retention_sec;
        uint8_t slot = chs[i].index;
        if (rsec == 0 || now_ts < 1700000000UL || now_ts <= rsec) continue;
        uint32_t cutoff = now_ts - rsec;
        mc_store_async_handle_t h;
        if (meshcore_storage_async_clean_retention(&h, slot, cutoff)) {
            s_ret_h = h;
            s_ret_h_active = true;
            s_ret_rr = (uint8_t)((i + 1u) % ch_cnt);
            meshcore_storage_core_retention_set_busy(true);
            s_ret_slot = slot;
            return;
        }
        break;
    }
}

/* ---- Обработка очереди событий ---- */

static void handle_ev(const mc_core_ev_t *ev, uint64_t now_ms)
{
    switch (ev->type) {
    case EV_MODE_EVENT: {
        mc_core_mode_ev_t mev = (mc_core_mode_ev_t)ev->v1;
        mc_core_mode_t nm = mc_core_mode_transition(s_mode, mev);
        if (nm != s_mode) {
            ESP_LOGI(TAG, "Core mode %u -> %u (ev=%d)", (unsigned)s_mode, (unsigned)nm, (int)mev);
            __atomic_store_n(&s_mode, nm, __ATOMIC_RELEASE);
        }
        break;
    }
    case EV_USER_CMD: {
        int idx = (int)(ev->v1 & 0xFFu);
        uint32_t gen = ev->v2;
        if (idx < 0 || idx >= (int)MC_CORE_CMD_POOL_SLOTS) break;
        xSemaphoreTake(s_pool_mu, pdMS_TO_TICKS(20));
        if (!s_cmd_pool_used[idx] || s_cmd_pool_gen[idx] != gen) {
            xSemaphoreGive(s_pool_mu);
            break;
        }
        *s_cur_cmd = s_cmd_pool[idx];
        s_cmd_pool_used[idx] = false;
        xSemaphoreGive(s_pool_mu);
        handle_client_cmd(s_cur_cmd, now_ms);
        break;
    }
    default:
        break;
    }
}

static void mc_core_task_main(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "mc_core_task started on core %d (mode=%u)", (int)xPortGetCoreID(), (unsigned)s_mode);
    s_running = true;
    s_last_loop_ms = core_now_ms();

    for (;;) {
        mc_core_ev_t ev;
        TickType_t wait_ticks = pdMS_TO_TICKS(MC_CORE_TICK_MS);
        if (xQueueReceive(s_ev_q, &ev, wait_ticks) == pdTRUE) {
            uint64_t now0 = core_now_ms();
            handle_ev(&ev, now0);
            /* Быстро разбираем ещё несколько накопленных команд до перехода к таймерам */
            int burst = 0;
            while (burst < 8 && xQueueReceive(s_ev_q, &ev, 0) == pdTRUE) {
                handle_ev(&ev, core_now_ms());
                burst++;
            }
        }

        uint64_t now_ms = core_now_ms();
        uint32_t gap = (uint32_t)(now_ms - s_last_loop_ms);
        if (gap > s_stats.max_loop_gap_ms) s_stats.max_loop_gap_ms = gap;
        s_last_loop_ms = now_ms;

        /* Небольшая ограниченная пачка очереди событий за тик — не дольше ~2 мс работы */
        int processed = 0;
        while (processed < 8 && xQueueReceive(s_ev_q, &ev, 0) == pdTRUE) {
            handle_ev(&ev, now_ms);
            processed++;
        }

        process_rx(now_ms);
        process_tx_pool_tick(now_ms);
        process_sleep_quiesce(now_ms);
        process_radio_tx(now_ms);
        process_lora_job(now_ms);
        process_tracks(now_ms);
        process_retry_jobs(now_ms);
        process_retention(now_ms);

        /* Сервисный мониторинг (бывший обязанности drain_task): AXP202 IRQ (diag), MC-DIAG, RX сводка, LP stall watchdog */
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        if (now_ms >= s_next_pwr_chk_ms) {
            s_next_pwr_chk_ms = now_ms + 2000ULL;
            meshcore_shared_t *shp = mc_lp_gw_shared();
            if (shp->axp202_irq_count != s_last_axp_irq_cnt) {
                s_last_axp_irq_cnt = shp->axp202_irq_count;
                ESP_LOGW(TAG, "AXP202 Power Event! Status [48-4C]: %02X %02X %02X %02X %02X",
                         shp->axp202_irq_status[0], shp->axp202_irq_status[1], shp->axp202_irq_status[2],
                         shp->axp202_irq_status[3], shp->axp202_irq_status[4]);
            }
        }
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
        if (now_ms >= s_next_rx_log_ms) {
            s_next_rx_log_ms = now_ms + 30000ULL;
            meshcore_shared_t *shr = mc_lp_gw_shared();
            uint32_t h = shr->buf_head, t = shr->buf_tail;
            uint32_t used = (h >= t) ? (h - t) : (MC_MSG_BUFFER_SIZE - t + h);
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
            ESP_LOGI(TAG, "RX status: rx=%u filt=%u drop=%u fram_msgs=%u ram_used_B=%lu ack_lp(sent/fail)=%u/%u",
                     (unsigned)shr->rx_packet_count, (unsigned)shr->filtered_count, (unsigned)shr->rx_dropped,
                     (unsigned)shr->fram_msg_count, (unsigned long)used,
                     (unsigned)shr->lp_ack_sent, (unsigned)shr->lp_ack_fail);
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
#if !(defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG)
            ESP_LOGI(TAG, "RX status: rx=%u filt=%u fram_msgs=%u ram_used_B=%lu",
                     (unsigned)shr->rx_packet_count, (unsigned)shr->filtered_count,
                     (unsigned)shr->fram_msg_count, (unsigned long)used);
#endif
        }
        if (now_ms >= s_next_mc_diag_ms) {
            s_next_mc_diag_ms = now_ms + 60000ULL;
            meshcore_manager_mc_diag_now();
        }
        if (now_ms >= s_next_lp_wd_ms) {
            s_next_lp_wd_ms = now_ms + 2000ULL;
            /* Признак зависания LP — непрерывно незавершённая команда или TX дольше 20 с (причём только когда HP
             * должен быть активен). */
            meshcore_shared_t *shw = mc_lp_gw_shared();
            bool busy = (shw->command != LP_CMD_NONE) || (shw->lp_tx_step != 0);
            if (busy && shw->hp_core_active) {
                if (s_lp_wd_busy_since_ms == 0u) s_lp_wd_busy_since_ms = now_ms;
                uint64_t busy_ms = now_ms - s_lp_wd_busy_since_ms;
                if (busy_ms >= 20000ULL) {
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
                    ESP_LOGE(TAG, "LP STALL confirmed (%lu ms busy): cmd=%u lp_state=%u tx_step=%u crash=0x%lx loops=%lu",
                             (unsigned long)busy_ms, (unsigned)shw->command, (unsigned)shw->lp_main_state,
                             (unsigned)shw->lp_tx_step,
                             (unsigned long)shw->lp_crash_cause, (unsigned long)shw->lp_loop_count);
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
#if !(defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG)
                    ESP_LOGE(TAG, "LP STALL confirmed (%lu ms busy): cmd=%u tx_step=%u crash=0x%lx loops=%lu",
                             (unsigned long)busy_ms, (unsigned)shw->command,
                             (unsigned)shw->lp_tx_step,
                             (unsigned long)shw->lp_crash_cause, (unsigned long)shw->lp_loop_count);
#endif
                    meshcore_manager_lp_watchdog_restart();
                    s_lp_wd_busy_since_ms = now_ms + 5000ULL; /* защита от повторного срабатывания во время boot LP */
                }
            } else {
                s_lp_wd_busy_since_ms = 0u;
            }
        }
    }
}

/* ---- Публичные функции сервиса ---- */

esp_err_t mc_core_service_submit_cmd(const mc_client_cmd_t *cmd)
{
    if (!cmd) return ESP_ERR_INVALID_ARG;
    return mc_core_service_submit_cmd_batch(cmd, 1);
}

esp_err_t mc_core_service_submit_cmd_batch(const mc_client_cmd_t *cmds, uint16_t n)
{
    if (!cmds || n == 0 || n > MC_CORE_CMD_POOL_SLOTS || !s_started || !s_ev_q || !s_cmd_pool) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Число слотов пула (32) строго меньше ёмкости очереди (192) — после резервирования слотов
     * в очереди гарантированно есть место для всех n дескрипторов. */
    xSemaphoreTake(s_pool_mu, pdMS_TO_TICKS(20));
    int chosen[MC_CORE_CMD_POOL_SLOTS];
    uint32_t gens[MC_CORE_CMD_POOL_SLOTS];
    int found = 0;
    for (int i = 0; i < (int)MC_CORE_CMD_POOL_SLOTS && found < (int)n; i++) {
        if (!s_cmd_pool_used[i]) {
            chosen[found] = i;
            uint32_t tag = __atomic_add_fetch(&s_cmd_tag_ctr, 1u, __ATOMIC_RELAXED);
            if (tag == 0) tag = __atomic_add_fetch(&s_cmd_tag_ctr, 1u, __ATOMIC_RELAXED);
            gens[found] = tag;
            s_cmd_pool_used[i] = true;
            s_cmd_pool_gen[i] = tag;
            s_cmd_pool[i] = cmds[found];
            found++;
        }
    }
    if (found < (int)n) {
        for (int k = 0; k < found; k++) {
            if (s_cmd_pool_gen[chosen[k]] == gens[k]) s_cmd_pool_used[chosen[k]] = false;
        }
        xSemaphoreGive(s_pool_mu);
        return ESP_ERR_NO_MEM;
    }

    bool qok = true;
    for (uint16_t k = 0; k < n; k++) {
        mc_core_ev_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = EV_USER_CMD;
        ev.v1 = (uint32_t)chosen[k];
        ev.v2 = gens[k];
        if (xQueueSend(s_ev_q, &ev, 0) != pdTRUE) {
            qok = false;
            break;
        }
    }
    if (!qok) {
        /* Крайне маловероятно (инвариант 32 << 192); уже поставленные дескрипторы увидят used=false и пропустят слоты */
        for (uint16_t k = 0; k < n; k++) {
            if (s_cmd_pool_gen[chosen[k]] == gens[k]) s_cmd_pool_used[chosen[k]] = false;
        }
        xSemaphoreGive(s_pool_mu);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_pool_mu);
    return ESP_OK;
}

void mc_core_service_post_mode_event(mc_core_mode_ev_t mev)
{
    if (!s_started || !s_ev_q) return;
    mc_core_ev_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = EV_MODE_EVENT;
    ev.v1 = (uint32_t)mev;
    xQueueSend(s_ev_q, &ev, 0);
}

int mc_core_service_drain_full_sync(uint32_t timeout_ms)
{
    if (!s_started || !s_p3_sem) return -1;
    xSemaphoreTake(s_p3_sem, 0);
    s_p3_done_flag = false;
    s_drain_force = true;
    s_rx.p4_pause_until_ms = 0;
    s_rx.next_peek_after_ms = 0;

    uint64_t deadline = (timeout_ms == 0) ? 0 : (core_now_ms() + timeout_ms);
    for (;;) {
        TickType_t wait_t = pdMS_TO_TICKS(500);
        if (timeout_ms != 0) {
            uint64_t now_ms = core_now_ms();
            if (now_ms >= deadline) return -2;
            uint64_t left = deadline - now_ms;
            if (left < 500ULL) wait_t = pdMS_TO_TICKS((uint32_t)(left > 5ULL ? left : 5ULL));
        }
        if (xSemaphoreTake(s_p3_sem, wait_t) == pdTRUE) {
            if (s_p3_done_flag) return s_p3_result_count;
            return -1;
        }
        if (timeout_ms != 0 && core_now_ms() >= deadline) return -2;
    }
}

uint32_t mc_core_service_stack_hwm_bytes(void)
{
    return s_task ? (uint32_t)uxTaskGetStackHighWaterMark(s_task) : 0u;
}

mc_core_mode_t mc_core_service_get_mode(void)
{
    return (mc_core_mode_t)__atomic_load_n(&s_mode, __ATOMIC_ACQUIRE);
}

bool mc_core_service_is_running(void)
{
    return s_running;
}

void mc_core_service_get_stats(mc_core_service_stats_t *out)
{
    if (!out) return;
    memcpy(out, &s_stats, sizeof(*out));
    out->mode = (uint32_t)s_mode;
    out->rx_window_open = s_rx.window_open ? 1u : 0u;
    uint32_t act = 0, wait_ack = 0;
    for (uint8_t i = 0; i < MC_CORE_TX_POOL_SLOTS; i++) {
        if (s_tx && s_tx[i].used) {
            act++;
            if (s_tx[i].state == MC_TX_ST_WAIT_ACK) wait_ack++;
        }
    }
    out->active_tx_items = act;
    out->waiting_ack_items = wait_ack;
}

void mc_core_service_reset_max_gap(void)
{
    __atomic_store_n(&s_stats.max_loop_gap_ms, 0u, __ATOMIC_RELAXED);
}

#if CONFIG_MESHOK_MC_TEST_FAULTS
void mc_core_service_set_test_hook(mc_core_test_hook_fn cb, void *ud)
{
    s_test_hook_ud = ud;
    __atomic_store_n(&s_test_hook, cb, __ATOMIC_RELEASE);
}

void mc_core_service_test_freeze_at_point(int point)
{
    __atomic_store_n(&s_test_reached_pt, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_test_freeze_pt, point, __ATOMIC_RELEASE);
}

void mc_core_service_test_disarm_freeze(void)
{
    __atomic_store_n(&s_test_freeze_pt, 0, __ATOMIC_RELEASE);
}

int mc_core_service_test_get_reached_point(void)
{
    return __atomic_load_n(&s_test_reached_pt, __ATOMIC_ACQUIRE);
}

void mc_core_service_test_set_rx_hold(bool hold)
{
    __atomic_store_n(&s_test_rx_hold, hold, __ATOMIC_RELEASE);
}

bool mc_core_service_test_rx_idle(void)
{
    return s_rx.phase == RX_PH_IDLE && !s_rx.window_open && !s_rx.peek_ticket_active && !s_rx.store_h.active;
}
#endif

esp_err_t mc_core_service_start(bool headless_boot)
{
    if (s_started) return ESP_OK;

    if (!s_init_mu) {
        s_init_mu = xSemaphoreCreateMutexStatic(&s_init_mu_buf);
    }
    if (xSemaphoreTake(s_init_mu, pdMS_TO_TICKS(5000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (s_started) {
        xSemaphoreGive(s_init_mu);
        return ESP_OK;
    }

    s_ev_q = xQueueCreate(192, sizeof(mc_core_ev_t));
    s_p3_sem = xSemaphoreCreateBinaryStatic(&s_p3_sem_buf);
    s_pool_mu = xSemaphoreCreateMutexStatic(&s_pool_mu_buf);
    s_path_contacts = (mc_contact_t *)heap_caps_calloc(MC_STORE_MAX_CONTACTS, sizeof(mc_contact_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_ch_snap_psram = (mc_channel_t *)heap_caps_calloc(MC_STORE_MAX_CHANNELS, sizeof(mc_channel_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_tx = (mc_tx_item_t *)heap_caps_calloc(MC_CORE_TX_POOL_SLOTS, sizeof(mc_tx_item_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_tx_side = (mc_tx_sidecar_t *)heap_caps_calloc(MC_CORE_TX_POOL_SLOTS, sizeof(mc_tx_sidecar_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_tracks = (mc_cmd_track_t *)heap_caps_calloc(MC_CORE_CMD_TRACK_SLOTS, sizeof(mc_cmd_track_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_retry_jobs = (mc_retry_job_t *)heap_caps_calloc(MC_CORE_RETRY_SLOTS, sizeof(mc_retry_job_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_cmd_pool = (mc_client_cmd_t *)heap_caps_calloc(MC_CORE_CMD_POOL_SLOTS, sizeof(mc_client_cmd_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_cur_cmd = (mc_client_cmd_t *)heap_caps_calloc(1, sizeof(mc_client_cmd_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_rx.win_buf = (uint8_t *)heap_caps_malloc(MC_DUMP_BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_rx.win_recs = (mc_win_rec_info_t *)heap_caps_calloc(MC_CORE_MAX_WIN_RECS, sizeof(mc_win_rec_info_t),
                                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (!s_ev_q || !s_p3_sem || !s_pool_mu || !s_tx || !s_tx_side || !s_tracks || !s_retry_jobs || !s_path_contacts || !s_ch_snap_psram ||
        !s_cmd_pool || !s_cur_cmd || !s_rx.win_buf || !s_rx.win_recs) {
        xSemaphoreGive(s_init_mu);
        return ESP_ERR_NO_MEM;
    }

    mc_ack_table_reset(&s_ack_table);
    memset(s_prio_q, 0, sizeof(s_prio_q));
    s_mode = headless_boot ? MC_CORE_MODE_HEADLESS_MAINT : MC_CORE_MODE_ACTIVE_USER;
    s_rx.backoff_ms = CONFIG_MESHOK_STORE_ERR_BACKOFF_MS;
    s_rx.p4_pause_until_ms = 0;
    s_contacts_gen_ctr = meshcore_storage_contacts_generation();
    if (s_contacts_gen_ctr == 0) s_contacts_gen_ctr = 1;

    s_started = true;
    BaseType_t ok = xTaskCreatePinnedToCore(mc_core_task_main, "mc_core_task", 12288, NULL, 6, &s_task, 1);
    if (ok != pdPASS) {
        s_started = false;
        xSemaphoreGive(s_init_mu);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_init_mu);
    ESP_LOGW(TAG, "mc_core_service started (mode=%u, core_v2)", (unsigned)s_mode);

    return ESP_OK;
}
