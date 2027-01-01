#include "sdkconfig.h"
/*
 * Этап 5 шаг 5.6: клиентский backend meshcore_client поверх единого сервиса mc_core_task.
 *  - Снимки identity/settings/status/summary/contacts/channels/regions — быстрые RAM-копии под короткие mutex.
 *  - История чата (query) читается только с диска через storage pool на выделенном mc_qry_w потоке с контрактом
 *    mc_client_core_query_begin_exec/end_exec (никогда на LVGL и никогда на mc_core_task).
 *  - Команды уходят в фиксированный PSRAM-пул mc_core_service (неблокирующая постановка из UI).
 */
#include "mc_client_service.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"

#include "meshcore_storage.h"
#include "meshcore_manager.h"
#include "meshcore_shared.h"

#include "mc_core_service.h"
#include "mc_lp_gateway.h"
#include "mc_repository.h"
#include "mc_core_logic.h"

static const char *TAG = "mc_client_svc";

#define SVC_QJOB_POOL_SLOTS 8
#define SVC_QQUEUE_LEN      16
#define SVC_RM_PARTS_MAX    16

typedef struct {
    uint8_t idx;
    uint32_t gen;
} svc_qwork_item_t;

static SemaphoreHandle_t s_init_mu = NULL;
static StaticSemaphore_t s_init_mu_buf;
static SemaphoreHandle_t s_pool_mu = NULL;
static SemaphoreHandle_t s_snap_mu = NULL;
static SemaphoreHandle_t s_rm_mu = NULL;
static bool s_inited = false;
static SemaphoreHandle_t s_pool_mu_real = NULL;
static SemaphoreHandle_t s_snap_mu_real = NULL;
static SemaphoreHandle_t s_rm_mu_real = NULL;
static StaticSemaphore_t s_pool_mu_buf2, s_snap_mu_buf2, s_rm_mu_buf2;

static QueueHandle_t s_q_work_queue = NULL;
static TaskHandle_t s_q_worker_task = NULL;

static mc_query_job_t *s_qjob_pool = NULL;
static uint32_t s_qjob_gen[SVC_QJOB_POOL_SLOTS];
static bool s_qjob_used[SVC_QJOB_POOL_SLOTS];
static uint32_t s_pool_tag_ctr = 0;

static mc_message_t *s_worker_msgs = NULL;
static mc_contact_t *s_contacts_scratch = NULL;
static mc_channel_t s_chan_scratch[MC_STORE_MAX_CHANNELS];
static uint32_t s_c_lrs_snap[MC_STORE_MAX_CONTACTS];
static uint32_t s_ch_lrs_snap[MC_STORE_MAX_CHANNELS];
static mc_client_cmd_t *s_rm_chunk_scratch = NULL;

static uint32_t s_client_contacts_gen = 1;

static uint32_t contact_view_last_read_seq(uint16_t total_msgs, uint16_t unread_count, uint32_t last_read_idx)
{
    if (total_msgs == 0) return 0;
    if (unread_count == 0) return total_msgs;
    uint32_t l = last_read_idx;
    if (l > (uint32_t)total_msgs - 1u) l = (uint32_t)total_msgs - 1u;
    return l + 1u;
}

static void convert_contact_view(const mc_contact_t *c, mc_contact_view_t *out)
{
    memset(out, 0, sizeof(*out));
    memcpy(out->id.pub_key, c->pub_key, sizeof(out->id.pub_key));
    memcpy(out->pub_key_prefix, c->pub_key_prefix, sizeof(out->pub_key_prefix));
    memcpy(out->name, c->name, sizeof(out->name));
    out->type = c->type;
    out->flags = c->flags;
    out->favorite = (c->flags & MC_CONTACT_FLAG_FAVORITE) ? 1 : 0;
    out->path_length = c->path_length;
    out->last_snr = c->last_snr;
    out->last_seen = c->last_seen;
    out->message_count = c->total_msgs;
    out->unread_count = c->unread_count;
    out->last_read_seq = contact_view_last_read_seq(c->total_msgs, c->unread_count, c->last_read_msg_index);
}

static void convert_channel_view(const mc_channel_t *ch, const char *default_scope, mc_channel_view_t *out)
{
    memset(out, 0, sizeof(*out));
    out->slot = ch->index;
    out->hash = ch->hash;
    memcpy(out->name, ch->name, sizeof(out->name));
    out->message_count = ch->total_msgs;
    out->unread_count = ch->unread_count;
    out->last_read_seq = contact_view_last_read_seq(ch->total_msgs, ch->unread_count, ch->last_read_msg_index);
    out->retention_sec = ch->retention_sec;
    memcpy(out->scope, ch->scope, sizeof(out->scope));
    if (ch->scope[0]) {
        snprintf(out->effective_scope, sizeof(out->effective_scope), "%s", ch->scope);
    } else if (default_scope) {
        snprintf(out->effective_scope, sizeof(out->effective_scope), "%s", default_scope);
    }
}

/* ---- Снимки RAM ---- */

static esp_err_t svc_get_identity(mc_identity_view_t *out)
{
    mc_identity_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    if (!meshcore_storage_snapshot_identity(&tmp)) return mc_client_err_to_esp(MC_CLIENT_ERR_TIMEOUT);
    memset(out, 0, sizeof(*out));
    memcpy(out->name, tmp.name, sizeof(out->name));
    memcpy(out->pub_key, tmp.pub_key, sizeof(out->pub_key));
    memcpy(out->pub_key_prefix, tmp.pub_key_prefix, sizeof(out->pub_key_prefix));
    out->identity_hash = tmp.identity_hash;
    memset(&tmp, 0, sizeof(tmp));
    return ESP_OK;
}

static esp_err_t svc_get_settings(mc_settings_view_t *out)
{
    mc_lora_config_t lc;
    memset(&lc, 0, sizeof(lc));
    if (!meshcore_get_lora_config_snapshot(&lc)) return mc_client_err_to_esp(MC_CLIENT_ERR_TIMEOUT);

    uint8_t hs = 0, auto_add = 0;
    char scope[MC_CLIENT_SCOPE_NAME_LEN] = {0};
    bool scope_active = false;
    if (!meshcore_storage_snapshot_settings_ram(&hs, &auto_add, scope, sizeof(scope), &scope_active)) {
        return mc_client_err_to_esp(MC_CLIENT_ERR_TIMEOUT);
    }

    memset(out, 0, sizeof(*out));
    memcpy(&out->lora, &lc, sizeof(out->lora));
    out->hash_size = hs;
    out->auto_add_mode = auto_add;
    out->promisc = meshcore_get_promisc() ? 1 : 0;
    out->flood_scope_active = scope_active ? 1 : 0;
    memcpy(out->flood_scope_name, scope, sizeof(out->flood_scope_name));
    return ESP_OK;
}

static esp_err_t svc_get_status(mc_status_view_t *out)
{
    memset(out, 0, sizeof(*out));
    meshcore_shared_t *sh = mc_lp_gw_shared();
    if (sh) {
        out->lp_initialized = sh->lp_initialized;
        out->promisc = sh->promisc_mode ? 1 : 0;
        out->sx1262_error = sh->sx1262_error;
        out->rx_packet_count = sh->rx_packet_count;
        out->filtered_count = sh->filtered_count;
        out->buf_msg_count = 0;
        out->fram_msg_count = sh->fram_msg_count;
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        out->rx_crc_errors = sh->rx_crc_errors;
        out->rx_dropped = sh->rx_dropped;
        out->lp_last_irq = sh->lp_last_irq;
        out->lp_ack_sent = sh->lp_ack_sent;
        out->lp_ack_fail = sh->lp_ack_fail;
        out->max_drain_count = sh->max_drain_count;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
    }
    out->sd_mounted = meshcore_storage_is_inited() ? 1 : 0;
    out->storage_ready = meshcore_storage_is_inited() ? 1 : 0;
    out->unix_time = meshcore_get_timestamp();
    return ESP_OK;
}

static esp_err_t svc_get_summary(mc_summary_view_t *out)
{
    memset(out, 0, sizeof(*out));
    if (meshcore_storage_snapshot_contacts(NULL, 0, &out->contact_count, NULL, 200) < 0) {
        return mc_client_err_to_esp(MC_CLIENT_ERR_TIMEOUT);
    }
    uint8_t ch_cnt = 0;
    meshcore_storage_snapshot_channels(NULL, 0, &ch_cnt);
    out->channel_count = ch_cnt;
    int ur = meshcore_storage_total_unread();
    out->total_unread = (ur > 0) ? (uint32_t)ur : 0u;
    return ESP_OK;
}

static esp_err_t svc_get_contacts(const mc_contact_filter_t *filter, mc_contact_view_t *out,
                                  uint16_t max_count, uint16_t *out_total, uint32_t *out_gen)
{
    if (!out_total || !s_snap_mu) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_snap_mu, pdMS_TO_TICKS(200)) != pdTRUE) {
        return mc_client_err_to_esp(MC_CLIENT_ERR_TIMEOUT);
    }
    uint16_t total = 0;
    uint32_t gen = 0;
    int copied_all = meshcore_storage_snapshot_contacts(s_contacts_scratch, MC_STORE_MAX_CONTACTS,
                                                        &total, &gen, 200);
    if (copied_all < 0) {
        xSemaphoreGive(s_snap_mu);
        return mc_client_err_to_esp(MC_CLIENT_ERR_TIMEOUT);
    }
    meshcore_storage_read_seqs_snapshot(s_c_lrs_snap, NULL);

    uint8_t ctype = filter ? filter->contact_type : 0;
    bool match_all_types = (ctype == 0 || ctype == MC_CLIENT_CONTACT_TYPE_ANY);
    uint16_t matched = 0, written = 0;
    for (uint16_t i = 0; i < (uint16_t)copied_all; i++) {
        const mc_contact_t *c = &s_contacts_scratch[i];
        if (!match_all_types && c->type != ctype) continue;
        if (filter && filter->only_favorites && !(c->flags & MC_CONTACT_FLAG_FAVORITE)) continue;
        if (filter && filter->only_unread && c->unread_count == 0) continue;
        if (filter && filter->name_substr[0] && !strstr(c->name, filter->name_substr)) continue;
        if (written < max_count && out) {
            convert_contact_view(c, &out[written]);
            out[written].last_read_seq = s_c_lrs_snap[i];
            written++;
        }
        matched++;
    }
    *out_total = matched;
    if (out_gen) *out_gen = gen;
    xSemaphoreGive(s_snap_mu);
    return ESP_OK;
}

static esp_err_t svc_get_channels(mc_channel_view_t *out, uint8_t max_count, uint8_t *out_count)
{
    if (!out_count || !s_snap_mu) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_snap_mu, pdMS_TO_TICKS(200)) != pdTRUE) {
        return mc_client_err_to_esp(MC_CLIENT_ERR_TIMEOUT);
    }
    uint8_t total = 0;
    int copied = meshcore_storage_snapshot_channels(s_chan_scratch, MC_STORE_MAX_CHANNELS, &total);
    if (copied < 0) {
        xSemaphoreGive(s_snap_mu);
        return mc_client_err_to_esp(MC_CLIENT_ERR_TIMEOUT);
    }
    char def_scope[MC_CLIENT_SCOPE_NAME_LEN] = {0};
    meshcore_storage_snapshot_settings_ram(NULL, NULL, def_scope, sizeof(def_scope), NULL);
    meshcore_storage_read_seqs_snapshot(NULL, s_ch_lrs_snap);
    uint8_t n = (max_count < (uint8_t)copied) ? max_count : (uint8_t)copied;
    for (uint8_t i = 0; i < n; i++) {
        convert_channel_view(&s_chan_scratch[i], def_scope, &out[i]);
        out[i].last_read_seq = (s_chan_scratch[i].index < MC_STORE_MAX_CHANNELS) ?
                                   s_ch_lrs_snap[s_chan_scratch[i].index] : 0;
    }
    *out_count = total;
    xSemaphoreGive(s_snap_mu);
    return ESP_OK;
}

static esp_err_t svc_get_regions(char (*out)[MC_CLIENT_REGION_SIZE], uint8_t max_count, uint8_t *out_count)
{
    char tmp[MC_CLIENT_MAX_KNOWN_REGIONS][MC_SCOPE_NAME_LEN];
    uint8_t total = 0;
    if (meshcore_storage_snapshot_regions(tmp, MC_CLIENT_MAX_KNOWN_REGIONS, &total) < 0) {
        return mc_client_err_to_esp(MC_CLIENT_ERR_TIMEOUT);
    }
    uint8_t n = (max_count < total) ? max_count : total;
    for (uint8_t i = 0; i < n; i++) {
        memcpy(out[i], tmp[i], MC_CLIENT_REGION_SIZE);
    }
    *out_count = total;
    return ESP_OK;
}

static esp_err_t svc_lookup_name_by_prefix(const uint8_t prefix6[6], char *out_name, size_t out_size,
                                           bool *out_ambiguous)
{
    if (!prefix6 || !out_name || !out_size || !out_ambiguous || !s_snap_mu) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_snap_mu, pdMS_TO_TICKS(200)) != pdTRUE) {
        return mc_client_err_to_esp(MC_CLIENT_ERR_TIMEOUT);
    }
    uint16_t total = 0;
    int copied = meshcore_storage_snapshot_contacts(s_contacts_scratch, MC_STORE_MAX_CONTACTS, &total, NULL, 200);
    if (copied < 0) {
        xSemaphoreGive(s_snap_mu);
        return mc_client_err_to_esp(MC_CLIENT_ERR_TIMEOUT);
    }
    int matches = 0;
    char first_name[MC_STORE_MAX_NAME] = {0};
    for (int i = 0; i < copied; i++) {
        if (memcmp(s_contacts_scratch[i].pub_key_prefix, prefix6, 6) == 0) {
            if (matches == 0) memcpy(first_name, s_contacts_scratch[i].name, sizeof(first_name));
            matches++;
        }
    }
    xSemaphoreGive(s_snap_mu);

    if (matches == 0) {
        out_name[0] = '\0';
        *out_ambiguous = false;
        return ESP_ERR_NOT_FOUND;
    }
    *out_ambiguous = (matches > 1);
    first_name[MC_STORE_MAX_NAME - 1] = '\0';
    snprintf(out_name, out_size, "%s", first_name);
    return ESP_OK;
}

static uint32_t svc_get_unix_time(void)
{
    return meshcore_get_timestamp();
}

/* ---- Query history (только на s_q_worker_task) ---- */

static void svc_execute_query(const mc_query_job_t *job)
{
    mc_message_view_t *out_items = NULL;
    uint16_t out_cap = 0;
    if (!mc_client_core_query_begin_exec(job, &out_items, &out_cap)) return;

    mc_page_result_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    uint32_t total_stored = 0;
    uint32_t store_gen = 1;

    bool is_dm = (job->chat.kind == MC_CHAT_DM);
    uint8_t ch_slot = is_dm ? 0 : job->chat.u.channel_slot;
    const uint8_t *dm_pk = is_dm ? job->chat.u.contact.pub_key : NULL;
    uint16_t limit = job->page.limit;
    if (limit > out_cap) limit = out_cap;

    int n = meshcore_storage_query_chat_page_ex(is_dm, dm_pk, ch_slot, s_worker_msgs,
                                                (int)limit, job->page.offset_from_newest,
                                                job->page.expected_generation,
                                                &total_stored, &store_gen, 10000);
    meta.generation = store_gen ? store_gen : 1u;
    meta.total_stored = total_stored;
    if (n == -3) {
        meta.code = (int32_t)MC_CLIENT_ERR_CURSOR_STALE;
        meta.count = 0;
    } else if (n < 0) {
        meta.code = (n == -2) ? (int32_t)MC_CLIENT_ERR_NOT_FOUND
                              : (int32_t)MC_CLIENT_ERR_STORAGE_UNAVAILABLE;
        meta.count = 0;
    } else {
        meta.code = (int32_t)MC_CLIENT_OK;
        meta.count = (uint16_t)((n < (int)out_cap) ? n : (int)out_cap);
        for (int i = 0; i < meta.count; i++) {
            const mc_message_t *m = &s_worker_msgs[i];
            mc_message_view_t *v = &out_items[i];
            memset(v, 0, sizeof(*v));
            v->chat_key = job->chat;
            v->timestamp = m->timestamp;
            v->seq = m->seq ? m->seq : (m->msg_index + 1u);
            v->record_uid = m->record_uid;
            v->is_outgoing = m->is_outgoing ? 1 : 0;
            v->status = m->status;
            v->reason = m->reason;
            v->snr = m->snr;
            v->path_len_enc = m->path_len_enc;
            memcpy(v->sender_name, m->sender_name, MC_CLIENT_MAX_NAME);
            v->sender_name[MC_CLIENT_MAX_NAME - 1] = '\0';
            memcpy(v->text, m->text, MC_CLIENT_MAX_TEXT);
            v->text[MC_CLIENT_MAX_TEXT - 1] = '\0';
            memcpy(v->path_bytes, m->path_bytes, MC_CLIENT_MAX_PATH);
        }
    }
    mc_client_core_query_end_exec(job, &meta);
}

static void svc_query_worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        svc_qwork_item_t item;
        if (xQueueReceive(s_q_work_queue, &item, portMAX_DELAY) != pdTRUE) continue;
        if (item.idx >= SVC_QJOB_POOL_SLOTS) continue;

        mc_query_job_t job;
        bool have = false;
        xSemaphoreTake(s_pool_mu, pdMS_TO_TICKS(1000));
        if (s_qjob_used[item.idx] && s_qjob_gen[item.idx] == item.gen) {
            job = s_qjob_pool[item.idx];
            s_qjob_used[item.idx] = false;
            have = true;
        }
        xSemaphoreGive(s_pool_mu);
        if (have) svc_execute_query(&job);
    }
}

static esp_err_t svc_submit_query(const mc_query_job_t *job)
{
    if (!s_inited || !job) return ESP_ERR_INVALID_STATE;
    uint32_t tag = __atomic_add_fetch(&s_pool_tag_ctr, 1u, __ATOMIC_RELAXED);
    if (tag == 0) tag = __atomic_add_fetch(&s_pool_tag_ctr, 1u, __ATOMIC_RELAXED);

    int idx = -1;
    xSemaphoreTake(s_pool_mu, pdMS_TO_TICKS(50));
    for (int i = 0; i < SVC_QJOB_POOL_SLOTS; i++) {
        if (!s_qjob_used[i]) {
            idx = i;
            s_qjob_used[i] = true;
            s_qjob_gen[i] = tag;
            s_qjob_pool[i] = *job;
            break;
        }
    }
    xSemaphoreGive(s_pool_mu);
    if (idx < 0) return ESP_ERR_NO_MEM;

    svc_qwork_item_t item = { .idx = (uint8_t)idx, .gen = tag };
    if (xQueueSend(s_q_work_queue, &item, 0) != pdTRUE) {
        xSemaphoreTake(s_pool_mu, pdMS_TO_TICKS(50));
        if (s_qjob_gen[idx] == tag) s_qjob_used[idx] = false;
        xSemaphoreGive(s_pool_mu);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* ---- Команды в mc_core_task ---- */

static esp_err_t svc_submit_cmd(const mc_client_cmd_t *cmd)
{
    if (!cmd) return ESP_ERR_INVALID_ARG;
    if (!mc_core_service_is_running()) return ESP_ERR_INVALID_STATE;

    /* Синхронная честная валидация до создания временного пузыря в UI */
    if (cmd->type == MC_CMD_SEND_DM || cmd->type == MC_CMD_SEND_CHANNEL) {
        mc_chat_key_t ck;
        const char *txt;
        if (cmd->type == MC_CMD_SEND_DM) {
            ck = mc_chat_key_dm(cmd->u.send_dm.to.pub_key);
            txt = cmd->u.send_dm.text;
            mc_contact_t ctmp;
            if (!mc_repo_find_contact(cmd->u.send_dm.to.pub_key, &ctmp)) {
                return ESP_ERR_NOT_FOUND;
            }
        } else {
            ck = mc_chat_key_channel(cmd->u.send_channel.slot);
            txt = cmd->u.send_channel.text;
            mc_channel_t ch;
            if (!mc_repo_find_channel(cmd->u.send_channel.slot, &ch)) {
                return ESP_ERR_NOT_FOUND;
            }
        }
        int max_lim = 0;
        if (!mc_repo_validate_text_for_chat(&ck, txt, &max_lim)) {
            return mc_client_err_to_esp(MC_CLIENT_ERR_INVALID_ARG);
        }
    }

    if (mc_core_service_get_mode() == MC_CORE_MODE_QUIESCING_SLEEP &&
        (cmd->type == MC_CMD_SEND_DM || cmd->type == MC_CMD_SEND_CHANNEL ||
         cmd->type == MC_CMD_SEND_ADVERT || cmd->type == MC_CMD_RETRY_MSG)) {
        return mc_client_err_to_esp(MC_CLIENT_ERR_BUSY_QUIESCING);
    }

    return mc_core_service_submit_cmd(cmd);
}

esp_err_t mc_client_backend_remove_contacts(mc_client_t *c, const mc_contact_id_t *ids,
                                            uint16_t count, uint32_t *out_request_id)
{
    if (!s_inited || !c || !ids || count == 0 || !out_request_id || !s_rm_chunk_scratch) {
        return ESP_ERR_INVALID_ARG;
    }
    uint16_t parts = (uint16_t)((count + MC_CLIENT_CMD_CHUNK - 1) / MC_CLIENT_CMD_CHUNK);
    if (parts == 0 || parts > SVC_RM_PARTS_MAX) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_rm_mu, pdMS_TO_TICKS(200));
    uint32_t req_id = mc_client_alloc_request_id();
    uint16_t copied = 0;
    for (uint16_t p = 0; p < parts; p++) {
        mc_client_cmd_t *dst = &s_rm_chunk_scratch[p];
        memset(dst, 0, sizeof(*dst));
        dst->type = MC_CMD_REMOVE_CONTACTS;
        dst->request_id = req_id;
        dst->sub_index = c->sub_index;
        dst->open_gen = c->open_gen;
        dst->part_idx = p;
        dst->part_total = parts;
        uint16_t left = (uint16_t)(count - copied);
        uint16_t n = (left > MC_CLIENT_CMD_CHUNK) ? MC_CLIENT_CMD_CHUNK : left;
        dst->u.remove_contacts.count = n;
        memcpy(dst->u.remove_contacts.ids, &ids[copied], (size_t)n * sizeof(mc_contact_id_t));
        copied = (uint16_t)(copied + n);
    }

    esp_err_t err = mc_core_service_submit_cmd_batch(s_rm_chunk_scratch, parts);
    xSemaphoreGive(s_rm_mu);
    if (err != ESP_OK) return err;
    *out_request_id = req_id;
    return ESP_OK;
}

/* ---- Storage hook входящих сообщений (только фиксированный POD mc_event_t) ---- */

static void svc_emit_summary_now(void)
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

static void v2_storage_hook(const mc_store_event_info_t *info, void *user_data)
{
    (void)user_data;
    if (!info) return;

    if (info->kind == MC_STORE_EV_NEW_MSG_DM || info->kind == MC_STORE_EV_NEW_MSG_CH) {
        mc_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.hdr.type = (uint16_t)MC_EV_MESSAGE_STORED;
        ev.u.message_stored.chat_key = (info->kind == MC_STORE_EV_NEW_MSG_DM)
                                        ? mc_chat_key_dm(info->pub_key)
                                        : mc_chat_key_channel(info->channel_slot);
        ev.u.message_stored.seq = info->msg.seq ? info->msg.seq : (info->msg.msg_index + 1u);
        ev.u.message_stored.record_uid = info->msg.record_uid;
        ev.u.message_stored.request_id = 0;
        mc_client_publish_event(&ev);

        if (info->kind == MC_STORE_EV_NEW_MSG_DM) {
            mc_event_t cev;
            memset(&cev, 0, sizeof(cev));
            cev.hdr.type = (uint16_t)MC_EV_CONTACTS_CHANGED;
            cev.u.contacts_changed.generation = __atomic_add_fetch(&s_client_contacts_gen, 1u, __ATOMIC_RELAXED);
            cev.u.contacts_changed.reason = 0;
            memcpy(cev.u.contacts_changed.contact_id.pub_key, info->pub_key, 32);
            mc_client_publish_event(&cev);
        }
        svc_emit_summary_now();
    } else if (info->kind == MC_STORE_EV_ADVERT) {
        mc_event_t cev;
        memset(&cev, 0, sizeof(cev));
        cev.hdr.type = (uint16_t)MC_EV_CONTACTS_CHANGED;
        cev.u.contacts_changed.generation = __atomic_add_fetch(&s_client_contacts_gen, 1u, __ATOMIC_RELAXED);
        cev.u.contacts_changed.reason = info->is_new_contact ? 1 : 0;
        memcpy(cev.u.contacts_changed.contact_id.pub_key, info->pub_key, 32);
        mc_client_publish_event(&cev);
    }
}

static esp_err_t svc_ensure_init(void)
{
    if (s_inited) return ESP_OK;
    if (!s_init_mu) s_init_mu = xSemaphoreCreateMutexStatic(&s_init_mu_buf);
    if (xSemaphoreTake(s_init_mu, pdMS_TO_TICKS(5000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (s_inited) {
        xSemaphoreGive(s_init_mu);
        return ESP_OK;
    }

    if (!mc_core_service_is_running()) {
        esp_err_t se = mc_core_service_start(false);
        if (se != ESP_OK) {
            xSemaphoreGive(s_init_mu);
            return se;
        }
    }

    if (!s_pool_mu_real) s_pool_mu_real = xSemaphoreCreateMutexStatic(&s_pool_mu_buf2);
    if (!s_snap_mu_real) s_snap_mu_real = xSemaphoreCreateMutexStatic(&s_snap_mu_buf2);
    if (!s_rm_mu_real) s_rm_mu_real = xSemaphoreCreateMutexStatic(&s_rm_mu_buf2);
    s_pool_mu = s_pool_mu_real;
    s_snap_mu = s_snap_mu_real;
    s_rm_mu = s_rm_mu_real;

    s_q_work_queue = xQueueCreate(SVC_QQUEUE_LEN, sizeof(svc_qwork_item_t));
    s_qjob_pool = (mc_query_job_t *)heap_caps_calloc(SVC_QJOB_POOL_SLOTS, sizeof(mc_query_job_t),
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_worker_msgs = (mc_message_t *)heap_caps_calloc(MC_CLIENT_MAX_PAGE_SIZE, sizeof(mc_message_t),
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_contacts_scratch = (mc_contact_t *)heap_caps_calloc(MC_STORE_MAX_CONTACTS, sizeof(mc_contact_t),
                                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_rm_chunk_scratch = (mc_client_cmd_t *)heap_caps_calloc(SVC_RM_PARTS_MAX, sizeof(mc_client_cmd_t),
                                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_q_work_queue || !s_qjob_pool || !s_worker_msgs || !s_contacts_scratch || !s_rm_chunk_scratch) {
        xSemaphoreGive(s_init_mu);
        return ESP_ERR_NO_MEM;
    }

    s_client_contacts_gen = meshcore_storage_contacts_generation();
    if (s_client_contacts_gen == 0) s_client_contacts_gen = 1;

    meshcore_storage_set_client_event_hook(v2_storage_hook, NULL);

    BaseType_t ok = xTaskCreate(svc_query_worker_task, "mc_qry_w", 12288, NULL, 4, &s_q_worker_task);
    if (ok != pdPASS) {
        xSemaphoreGive(s_init_mu);
        return ESP_ERR_NO_MEM;
    }

    s_inited = true;
    ESP_LOGW(TAG, "v2 meshcore_client service backend initialized");
    xSemaphoreGive(s_init_mu);
    return ESP_OK;
}

static const mc_client_backend_ops_t s_svc_ops = {
    .ensure_init = svc_ensure_init,
    .get_identity = svc_get_identity,
    .get_settings = svc_get_settings,
    .get_status = svc_get_status,
    .get_summary = svc_get_summary,
    .get_contacts = svc_get_contacts,
    .get_channels = svc_get_channels,
    .get_regions = svc_get_regions,
    .lookup_name_by_prefix = svc_lookup_name_by_prefix,
    .get_unix_time = svc_get_unix_time,
    .submit_query = svc_submit_query,
    .submit_cmd = svc_submit_cmd,
};

const mc_client_backend_ops_t *mc_client_service_backend_ops(void)
{
    return &s_svc_ops;
}

uint32_t mc_client_service_worker_hwm_bytes(void)
{
    return s_q_worker_task ? (uint32_t)uxTaskGetStackHighWaterMark(s_q_worker_task) : 0u;
}
