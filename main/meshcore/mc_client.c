#include "meshcore_client.h"

#include <string.h>
#include <stdio.h>

#include "mc_client_backend.h"
#include "mc_client_core.h"

static mc_os_mutex_t *g_build_mu = NULL;
static mc_client_cmd_t g_cmd_scratch;

static uint32_t next_request_id(void)
{
    static uint32_t s_req_id = 0;
    uint32_t v = __atomic_add_fetch(&s_req_id, 1u, __ATOMIC_RELAXED);
    if (v == 0) v = __atomic_add_fetch(&s_req_id, 1u, __ATOMIC_RELAXED);
    return v;
}

uint32_t mc_client_alloc_request_id(void)
{
    return next_request_id();
}

esp_err_t mc_client_err_to_esp(mc_client_err_t code)
{
    switch (code) {
        case MC_CLIENT_OK:                return ESP_OK;
        case MC_CLIENT_ERR_INVALID_ARG:   return ESP_ERR_INVALID_ARG;
        case MC_CLIENT_ERR_NOT_FOUND:     return ESP_ERR_NOT_FOUND;
        case MC_CLIENT_ERR_TIMEOUT:       return ESP_ERR_TIMEOUT;
        case MC_CLIENT_ERR_UNSUPPORTED:   return ESP_ERR_NOT_SUPPORTED;
        case MC_CLIENT_ERR_QUEUE_FULL:
        case MC_CLIENT_ERR_BUSY_QUIESCING:
        case MC_CLIENT_ERR_STORAGE_UNAVAILABLE:
        case MC_CLIENT_ERR_STORAGE_FULL:
        case MC_CLIENT_ERR_CURSOR_STALE:
        case MC_CLIENT_ERR_INTERNAL:
            return (esp_err_t)(MC_CLIENT_ESP_ERR_BASE + (int)code);
        default:
            return ESP_FAIL;
    }
}

mc_client_err_t mc_client_err_from_esp(esp_err_t err)
{
    if (err == ESP_OK) return MC_CLIENT_OK;
    int base_off = (int)err - MC_CLIENT_ESP_ERR_BASE;
    if (base_off >= (int)MC_CLIENT_ERR_INVALID_ARG && base_off <= (int)MC_CLIENT_ERR_INTERNAL) {
        return (mc_client_err_t)base_off;
    }
    switch (err) {
        case ESP_ERR_INVALID_ARG:     return MC_CLIENT_ERR_INVALID_ARG;
        case ESP_ERR_NOT_FOUND:       return MC_CLIENT_ERR_NOT_FOUND;
        case ESP_ERR_TIMEOUT:         return MC_CLIENT_ERR_TIMEOUT;
        case ESP_ERR_NO_MEM:          return MC_CLIENT_ERR_QUEUE_FULL;
        case ESP_ERR_INVALID_STATE:   return MC_CLIENT_ERR_BUSY_QUIESCING;
        case ESP_ERR_NOT_SUPPORTED:   return MC_CLIENT_ERR_UNSUPPORTED;
        default:                      return MC_CLIENT_ERR_INTERNAL;
    }
}

static bool valid_client(const mc_client_t *c)
{
    return c && c->sub_index < MC_CLIENT_MAX_SUBSCRIBERS;
}

static bool pk_nonzero(const uint8_t pk[MC_CLIENT_PUB_KEY_SIZE])
{
    uint8_t any = 0;
    for (int i = 0; i < MC_CLIENT_PUB_KEY_SIZE; i++) any |= pk[i];
    return any != 0;
}

static bool valid_chat(const mc_chat_key_t *chat)
{
    if (!chat) return false;
    if (chat->kind == MC_CHAT_DM) return pk_nonzero(chat->u.contact.pub_key);
    if (chat->kind == MC_CHAT_CHANNEL) return chat->u.channel_slot < MC_CLIENT_MAX_CHANNELS;
    return false;
}

static esp_err_t submit_simple_cmd(mc_client_t *c, mc_cmd_type_t type, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id) return ESP_ERR_INVALID_ARG;
    *out_request_id = 0;

    if (!__atomic_load_n(&g_build_mu, __ATOMIC_ACQUIRE)) {
        mc_os_mutex_t *m = mc_os_mutex_create();
        if (!m) return ESP_ERR_NO_MEM;
        mc_os_mutex_t *expected = NULL;
        if (!__atomic_compare_exchange_n(&g_build_mu, &expected, m, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            mc_os_mutex_destroy(m);
        }
    }

    const mc_client_backend_ops_t *be = mc_client_active_backend();
    if (!be || !be->submit_cmd) return ESP_ERR_INVALID_STATE;

    uint32_t req_id = next_request_id();
    mc_os_mutex_lock(g_build_mu, MC_OS_WAIT_FOREVER);
    memset(&g_cmd_scratch, 0, sizeof(g_cmd_scratch));
    g_cmd_scratch.type = type;
    g_cmd_scratch.request_id = req_id;
    g_cmd_scratch.sub_index = c->sub_index;
    g_cmd_scratch.open_gen = c->open_gen;
    g_cmd_scratch.part_total = 1;
    g_cmd_scratch.part_idx = 0;
    esp_err_t err = be->submit_cmd(&g_cmd_scratch);
    mc_os_mutex_unlock(g_build_mu);

    if (err == ESP_OK) *out_request_id = req_id;
    return err;
}

#define CMD_SCRATCH_FILL(c, out_req, body_stmt) \
    do { \
        if (!valid_client(c) || !(out_req)) return ESP_ERR_INVALID_ARG; \
        *(out_req) = 0; \
        if (!__atomic_load_n(&g_build_mu, __ATOMIC_ACQUIRE)) { \
            mc_os_mutex_t *m_ = mc_os_mutex_create(); \
            if (!m_) return ESP_ERR_NO_MEM; \
            mc_os_mutex_t *exp_ = NULL; \
            if (!__atomic_compare_exchange_n(&g_build_mu, &exp_, m_, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) \
                mc_os_mutex_destroy(m_); \
        } \
        const mc_client_backend_ops_t *be_ = mc_client_active_backend(); \
        if (!be_ || !be_->submit_cmd) return ESP_ERR_INVALID_STATE; \
        uint32_t req_id_ = next_request_id(); \
        mc_os_mutex_lock(g_build_mu, MC_OS_WAIT_FOREVER); \
        memset(&g_cmd_scratch, 0, sizeof(g_cmd_scratch)); \
        g_cmd_scratch.request_id = req_id_; \
        g_cmd_scratch.sub_index = (c)->sub_index; \
        g_cmd_scratch.open_gen = (c)->open_gen; \
        g_cmd_scratch.part_total = 1; \
        { body_stmt; } \
        esp_err_t err_ = be_->submit_cmd(&g_cmd_scratch); \
        mc_os_mutex_unlock(g_build_mu); \
        if (err_ == ESP_OK) *(out_req) = req_id_; \
        return err_; \
    } while (0)

esp_err_t mc_client_open(mc_client_t **out, const mc_client_config_t *cfg)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    *out = NULL;
    const mc_client_backend_ops_t *be = mc_client_active_backend();
    if (!be || !be->ensure_init) return ESP_ERR_INVALID_STATE;
    esp_err_t err = be->ensure_init();
    if (err != ESP_OK) return err;
    return mc_client_core_open(out, cfg);
}

esp_err_t mc_client_close(mc_client_t *client)
{
    if (!client) return ESP_ERR_INVALID_ARG;
    return mc_client_core_close(client);
}

bool mc_client_poll_event(mc_client_t *client, mc_event_t *ev, uint32_t timeout_ms)
{
    mc_client_core_query_sweep_all();
    return mc_client_core_poll_event(client, ev, timeout_ms);
}

void mc_client_publish_event(const mc_event_t *ev)
{
    mc_client_core_publish_all(ev);
}

void mc_client_publish_event_to(uint8_t sub_index, uint32_t open_gen, const mc_event_t *ev)
{
    mc_client_core_publish_to(sub_index, open_gen, ev);
}

/* ---- Быстрые RAM-снимки ---- */

esp_err_t mc_client_get_identity(mc_client_t *c, mc_identity_view_t *out)
{
    if (!valid_client(c) || !out) return ESP_ERR_INVALID_ARG;
    const mc_client_backend_ops_t *be = mc_client_active_backend();
    return be->get_identity(out);
}

esp_err_t mc_client_get_settings(mc_client_t *c, mc_settings_view_t *out)
{
    if (!valid_client(c) || !out) return ESP_ERR_INVALID_ARG;
    const mc_client_backend_ops_t *be = mc_client_active_backend();
    return be->get_settings(out);
}

esp_err_t mc_client_get_status(mc_client_t *c, mc_status_view_t *out)
{
    if (!valid_client(c) || !out) return ESP_ERR_INVALID_ARG;
    const mc_client_backend_ops_t *be = mc_client_active_backend();
    return be->get_status(out);
}

esp_err_t mc_client_get_summary(mc_client_t *c, mc_summary_view_t *out)
{
    if (!valid_client(c) || !out) return ESP_ERR_INVALID_ARG;
    const mc_client_backend_ops_t *be = mc_client_active_backend();
    return be->get_summary(out);
}

esp_err_t mc_client_get_contacts(mc_client_t *c, const mc_contact_filter_t *filter,
                                 mc_contact_view_t *out, uint16_t max_count,
                                 uint16_t *out_total, uint32_t *out_generation)
{
    if (!valid_client(c) || !out_total || (max_count > 0 && !out)) return ESP_ERR_INVALID_ARG;
    const mc_client_backend_ops_t *be = mc_client_active_backend();
    return be->get_contacts(filter, out, max_count, out_total, out_generation);
}

esp_err_t mc_client_get_channels(mc_client_t *c, mc_channel_view_t *out,
                                 uint8_t max_count, uint8_t *out_count)
{
    if (!valid_client(c) || !out_count || (max_count > 0 && !out)) return ESP_ERR_INVALID_ARG;
    const mc_client_backend_ops_t *be = mc_client_active_backend();
    return be->get_channels(out, max_count, out_count);
}

esp_err_t mc_client_get_regions(mc_client_t *c, char (*out)[MC_CLIENT_REGION_SIZE],
                                uint8_t max_count, uint8_t *out_count)
{
    if (!valid_client(c) || !out_count || (max_count > 0 && !out)) return ESP_ERR_INVALID_ARG;
    const mc_client_backend_ops_t *be = mc_client_active_backend();
    return be->get_regions(out, max_count, out_count);
}

esp_err_t mc_client_lookup_name_by_prefix(mc_client_t *c, const uint8_t prefix6[6],
                                          char *out_name, size_t out_size,
                                          bool *out_ambiguous)
{
    if (!valid_client(c) || !prefix6 || !out_name || out_size == 0 || !out_ambiguous) {
        return ESP_ERR_INVALID_ARG;
    }
    out_name[0] = '\0';
    *out_ambiguous = false;
    const mc_client_backend_ops_t *be = mc_client_active_backend();
    return be->lookup_name_by_prefix(prefix6, out_name, out_size, out_ambiguous);
}

uint32_t mc_client_get_unix_time(mc_client_t *c)
{
    if (!valid_client(c)) return 0;
    const mc_client_backend_ops_t *be = mc_client_active_backend();
    return be->get_unix_time ? be->get_unix_time() : 0;
}

/* ---- Асинхронные запросы истории ---- */

esp_err_t mc_client_query_messages_page(mc_client_t *c, mc_chat_key_t chat,
                                        const mc_page_params_t *page, uint32_t *out_request_id)
{
    if (out_request_id) *out_request_id = 0;
    if (!valid_client(c) || !page || !out_request_id || !valid_chat(&chat)) return ESP_ERR_INVALID_ARG;
    if (page->limit == 0 || page->limit > MC_CLIENT_MAX_PAGE_SIZE) return ESP_ERR_INVALID_ARG;

    mc_client_core_query_sweep_all();
    uint32_t req_id = next_request_id();
    mc_query_job_t job;
    esp_err_t err = mc_client_core_query_alloc(c, chat, page, req_id, &job);
    if (err != ESP_OK) return err;

    const mc_client_backend_ops_t *be = mc_client_active_backend();
    if (!be || !be->submit_query) {
        mc_client_core_query_abort(&job);
        return ESP_ERR_INVALID_STATE;
    }
    err = be->submit_query(&job);
    if (err != ESP_OK) {
        mc_client_core_query_abort(&job);
        return err;
    }
    *out_request_id = req_id;
    return ESP_OK;
}

esp_err_t mc_client_take_messages_page(mc_client_t *c, uint32_t request_id,
                                       mc_message_view_t *out, uint16_t max_count,
                                       mc_page_result_meta_t *out_meta)
{
    if (!valid_client(c) || request_id == 0 || !out_meta) return ESP_ERR_INVALID_ARG;
    mc_client_core_query_sweep_all();
    return mc_client_core_take_page(c, request_id, out, max_count, out_meta);
}

esp_err_t mc_client_cancel_query(mc_client_t *c, uint32_t request_id)
{
    if (!valid_client(c) || request_id == 0) return ESP_ERR_INVALID_ARG;
    mc_client_core_query_sweep_all();
    return mc_client_core_cancel_query(c, request_id);
}

/* ---- Команды отправки ---- */

esp_err_t mc_client_send_contact_message(mc_client_t *c, mc_contact_id_t to,
                                         const char *utf8_text, uint32_t *out_request_id)
{
    if (out_request_id) *out_request_id = 0;
    if (!valid_client(c) || !out_request_id || !utf8_text) return ESP_ERR_INVALID_ARG;
    if (!pk_nonzero(to.pub_key)) return ESP_ERR_INVALID_ARG;
    size_t len = strnlen(utf8_text, MC_CLIENT_MAX_TEXT);
    if (len == 0 || len >= MC_CLIENT_MAX_TEXT) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_SEND_DM;
        g_cmd_scratch.u.send_dm.to = to;
        memcpy(g_cmd_scratch.u.send_dm.text, utf8_text, len + 1);
    });
}

esp_err_t mc_client_send_channel_message(mc_client_t *c, uint8_t channel_slot,
                                         const char *utf8_text, uint32_t *out_request_id)
{
    if (out_request_id) *out_request_id = 0;
    if (!valid_client(c) || !out_request_id || !utf8_text) return ESP_ERR_INVALID_ARG;
    if (channel_slot >= MC_CLIENT_MAX_CHANNELS) return ESP_ERR_INVALID_ARG;
    size_t len = strnlen(utf8_text, MC_CLIENT_MAX_TEXT);
    if (len == 0 || len >= MC_CLIENT_MAX_TEXT) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_SEND_CHANNEL;
        g_cmd_scratch.u.send_channel.slot = channel_slot;
        memcpy(g_cmd_scratch.u.send_channel.text, utf8_text, len + 1);
    });
}

esp_err_t mc_client_send_advert(mc_client_t *c, uint32_t *out_request_id)
{
    return submit_simple_cmd(c, MC_CMD_SEND_ADVERT, out_request_id);
}

esp_err_t mc_client_retry_failed_message(mc_client_t *c, mc_chat_key_t chat,
                                         uint32_t seq, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || !valid_chat(&chat) || seq == 0) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_RETRY_MSG;
        g_cmd_scratch.u.retry_msg.chat = chat;
        g_cmd_scratch.u.retry_msg.seq = seq;
    });
}

/* ---- Команды настроек и состояния ---- */

esp_err_t mc_client_set_identity_name(mc_client_t *c, const char *name, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || !name) return ESP_ERR_INVALID_ARG;
    size_t n = strnlen(name, MC_CLIENT_MAX_NAME);
    if (n == 0 || n >= MC_CLIENT_MAX_NAME) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_SET_NAME;
        memcpy(g_cmd_scratch.u.set_name.name, name, n + 1);
    });
}

esp_err_t mc_client_set_lora_config(mc_client_t *c, const mc_lora_client_cfg_t *cfg, uint32_t *out_request_id)
{
    if (out_request_id) *out_request_id = 0;
    if (!valid_client(c) || !cfg || !out_request_id) return ESP_ERR_INVALID_ARG;
    if (cfg->frequency_hz < 150000000u || cfg->frequency_hz > 960000000u) return ESP_ERR_INVALID_ARG;
    if (cfg->spreading_factor < 5 || cfg->spreading_factor > 12) return ESP_ERR_INVALID_ARG;
    if (cfg->bandwidth > 9 || cfg->coding_rate < 1 || cfg->coding_rate > 4) return ESP_ERR_INVALID_ARG;
    if (cfg->tx_power < -9 || cfg->tx_power > 22) return ESP_ERR_INVALID_ARG;
    mc_lora_client_cfg_t copy = *cfg;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_SET_LORA;
        g_cmd_scratch.u.set_lora.cfg = copy;
    });
}

esp_err_t mc_client_set_hash_size(mc_client_t *c, uint8_t size_1_to_3, uint32_t *out_request_id)
{
    if (out_request_id) *out_request_id = 0;
    if (!valid_client(c) || size_1_to_3 < 1 || size_1_to_3 > 3) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_SET_HASH_SIZE;
        g_cmd_scratch.u.set_hash.size = size_1_to_3;
    });
}

esp_err_t mc_client_set_auto_add_mode(mc_client_t *c, uint8_t mode, uint32_t *out_request_id)
{
    if (out_request_id) *out_request_id = 0;
    if (!valid_client(c) || mode > MC_AUTO_ADD_CHAT) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_SET_AUTO_ADD;
        g_cmd_scratch.u.set_auto_add.mode = mode;
    });
}

esp_err_t mc_client_set_promisc(mc_client_t *c, bool enable, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_SET_PROMISC;
        g_cmd_scratch.u.set_promisc.enable = enable ? 1 : 0;
    });
}

esp_err_t mc_client_set_flood_scope(mc_client_t *c, const char *region_or_star, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || !region_or_star) return ESP_ERR_INVALID_ARG;
    size_t n = strnlen(region_or_star, MC_CLIENT_SCOPE_NAME_LEN + 4);
    if (n >= MC_CLIENT_SCOPE_NAME_LEN) return ESP_ERR_INVALID_ARG; /* не допускаем тихого обрезания имени региона */
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_SET_FLOOD_SCOPE;
        memcpy(g_cmd_scratch.u.set_scope.scope, region_or_star, n + 1);
    });
}

esp_err_t mc_client_add_region(mc_client_t *c, const char *bare_name, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || !bare_name) return ESP_ERR_INVALID_ARG;
    size_t n = strnlen(bare_name, MC_CLIENT_REGION_SIZE);
    if (n == 0 || n >= MC_CLIENT_REGION_SIZE) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_ADD_REGION;
        memcpy(g_cmd_scratch.u.region_name.name, bare_name, n + 1);
    });
}

esp_err_t mc_client_remove_region(mc_client_t *c, const char *bare_name, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || !bare_name) return ESP_ERR_INVALID_ARG;
    size_t n = strnlen(bare_name, MC_CLIENT_REGION_SIZE);
    if (n == 0 || n >= MC_CLIENT_REGION_SIZE) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_REMOVE_REGION;
        memcpy(g_cmd_scratch.u.region_name.name, bare_name, n + 1);
    });
}

/* ---- Контакты ---- */

esp_err_t mc_client_set_contact_favorite(mc_client_t *c, mc_contact_id_t id, bool favorite, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || !pk_nonzero(id.pub_key)) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_SET_CONTACT_FAV;
        g_cmd_scratch.u.contact_fav.id = id;
        g_cmd_scratch.u.contact_fav.favorite = favorite ? 1 : 0;
    });
}

esp_err_t mc_client_remove_contact(mc_client_t *c, mc_contact_id_t id, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || !pk_nonzero(id.pub_key)) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_REMOVE_CONTACT;
        g_cmd_scratch.u.remove_contact.id = id;
    });
}

esp_err_t mc_client_remove_contacts(mc_client_t *c, const mc_contact_id_t *ids, uint16_t count, uint32_t *out_request_id)
{
    if (!valid_client(c) || !ids || count == 0 || !out_request_id) return ESP_ERR_INVALID_ARG;
    for (uint16_t i = 0; i < count; i++) {
        if (!pk_nonzero(ids[i].pub_key)) return ESP_ERR_INVALID_ARG;
    }
    uint16_t parts = (uint16_t)((count + MC_CLIENT_CMD_CHUNK - 1) / MC_CLIENT_CMD_CHUNK);
    if (parts > 16) return ESP_ERR_INVALID_ARG; /* >512 ключей за один batch-вызов не поддерживается */
    *out_request_id = 0;
    return mc_client_backend_remove_contacts(c, ids, count, out_request_id);
}

esp_err_t mc_client_clear_contacts(mc_client_t *c, uint32_t *out_request_id)
{
    return submit_simple_cmd(c, MC_CMD_CLEAR_CONTACTS, out_request_id);
}

/* ---- Каналы ---- */

esp_err_t mc_client_upsert_channel(mc_client_t *c, uint8_t channel_slot_or_auto,
                                   const char *name, const uint8_t *psk, uint8_t psk_len,
                                   uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || !name) return ESP_ERR_INVALID_ARG;
    if (channel_slot_or_auto != MC_CHANNEL_SLOT_AUTO && channel_slot_or_auto >= MC_CLIENT_MAX_CHANNELS) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strnlen(name, MC_CLIENT_MAX_NAME) >= MC_CLIENT_MAX_NAME) return ESP_ERR_INVALID_ARG;
    if (psk_len != 0 && psk_len != 16 && psk_len != 32) return ESP_ERR_INVALID_ARG;
    if (psk && psk_len == 0) psk_len = 16;
    if (!psk && psk_len != 0) return ESP_ERR_INVALID_ARG;

    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_UPSERT_CHANNEL;
        g_cmd_scratch.u.upsert_channel.slot_or_auto = channel_slot_or_auto;
        g_cmd_scratch.u.upsert_channel.psk_len = psk ? (psk_len ? psk_len : 16) : 0;
        snprintf(g_cmd_scratch.u.upsert_channel.name, MC_CLIENT_MAX_NAME, "%s", name);
        if (psk) memcpy(g_cmd_scratch.u.upsert_channel.psk, psk, g_cmd_scratch.u.upsert_channel.psk_len);
    });
}

esp_err_t mc_client_remove_channel(mc_client_t *c, uint8_t channel_slot, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || channel_slot >= MC_CLIENT_MAX_CHANNELS) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_REMOVE_CHANNEL;
        g_cmd_scratch.u.remove_channel.slot = channel_slot;
    });
}

esp_err_t mc_client_set_channel_scope(mc_client_t *c, uint8_t channel_slot,
                                      const char *scope_name_or_empty_or_star, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || channel_slot >= MC_CLIENT_MAX_CHANNELS ||
        !scope_name_or_empty_or_star) return ESP_ERR_INVALID_ARG;
    size_t n = strnlen(scope_name_or_empty_or_star, MC_CLIENT_SCOPE_NAME_LEN);
    if (n >= MC_CLIENT_SCOPE_NAME_LEN) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_SET_CHANNEL_SCOPE;
        g_cmd_scratch.u.channel_scope.slot = channel_slot;
        memcpy(g_cmd_scratch.u.channel_scope.scope, scope_name_or_empty_or_star, n + 1);
    });
}

esp_err_t mc_client_set_channel_retention(mc_client_t *c, uint8_t channel_slot,
                                          uint32_t retention_sec, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || channel_slot >= MC_CLIENT_MAX_CHANNELS) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_SET_CHANNEL_RETENTION;
        g_cmd_scratch.u.channel_retention.slot = channel_slot;
        g_cmd_scratch.u.channel_retention.retention_sec = retention_sec;
    });
}

/* ---- Чтение и очистка истории ---- */

esp_err_t mc_client_mark_chat_read(mc_client_t *c, mc_chat_key_t chat, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || !valid_chat(&chat)) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_MARK_READ;
        g_cmd_scratch.u.mark_read.chat = chat;
        g_cmd_scratch.u.mark_read.last_read_seq = UINT32_MAX; /* маркер «до конца» */
    });
}

esp_err_t mc_client_mark_chat_read_upto(mc_client_t *c, mc_chat_key_t chat, uint32_t last_read_seq, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || !valid_chat(&chat)) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_MARK_READ_UPTO;
        g_cmd_scratch.u.mark_read.chat = chat;
        g_cmd_scratch.u.mark_read.last_read_seq = last_read_seq;
    });
}

esp_err_t mc_client_clear_chat_history(mc_client_t *c, mc_chat_key_t chat, uint32_t *out_request_id)
{
    if (!valid_client(c) || !out_request_id || !valid_chat(&chat)) return ESP_ERR_INVALID_ARG;
    CMD_SCRATCH_FILL(c, out_request_id, {
        g_cmd_scratch.type = MC_CMD_CLEAR_CHAT;
        g_cmd_scratch.u.clear_chat.chat = chat;
    });
}
