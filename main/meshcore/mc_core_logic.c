#include "mc_core_logic.h"

#include <string.h>

uint16_t mc_core_parse_window_records(const uint8_t *win, uint16_t data_len, uint16_t expected_msgs,
                                      mc_win_rec_info_t *out_recs, uint16_t max_recs)
{
    if (!win || !out_recs || max_recs == 0) return 0;
    uint32_t pos = 0;
    uint16_t count = 0;
    while (pos + MC_BUF_ENTRY_HDR_SIZE <= data_len && count < max_recs) {
        mc_buf_entry_hdr_t eh;
        memcpy(&eh, win + pos, MC_BUF_ENTRY_HDR_SIZE);
        /* eh.len типа uint8_t => <=255=MC_MAX_TRANS_UNIT автоматически; проверяем >=1 и границу окна */
        if (eh.len == 0 || (uint32_t)MC_BUF_ENTRY_HDR_SIZE + eh.len > data_len - pos) break;

        out_recs[count].wire_bytes = (uint16_t)(MC_BUF_ENTRY_HDR_SIZE + eh.len);
        out_recs[count].raw_off = (uint16_t)(pos + MC_BUF_ENTRY_HDR_SIZE);
        out_recs[count].raw_len = eh.len;
        out_recs[count].snr = eh.snr;
        out_recs[count].entry_ts64 = eh.timestamp;
        count++;
        pos += (uint32_t)out_recs[count - 1].wire_bytes;
    }
    (void)expected_msgs; /* решающее значение — целостные длины записей; ожидаемое число логируется core */
    return count;
}

int mc_core_compute_commit_prefix(const mc_win_rec_info_t *recs, uint16_t rec_count,
                                  const uint8_t *outcome, uint16_t total_store_items,
                                  uint16_t processed_store_items,
                                  uint16_t *out_commit_bytes, uint16_t *out_commit_items)
{
    if (!out_commit_bytes || !out_commit_items || (rec_count > 0 && (!recs || !outcome))) {
        return -1;
    }
    if (processed_store_items > total_store_items) processed_store_items = total_store_items;
    *out_commit_bytes = 0;
    *out_commit_items = 0;

    uint32_t bytes = 0;
    uint16_t items = 0;
    uint16_t store_idx = 0;
    for (uint16_t i = 0; i < rec_count; i++) {
        uint32_t nb = bytes + recs[i].wire_bytes;
        if (nb > 65535u) break;
        if (outcome[i] == MC_WIN_OUT_SKIP) {
            bytes = nb;
            items++;
            continue;
        }
        /* STORE элемент */
        if (store_idx < processed_store_items) {
            store_idx++;
            bytes = nb;
            items++;
            continue;
        }
        /* Первый необработанный STORE — префикс заканчивается здесь (включая все последующие элементы) */
        break;
    }
    *out_commit_bytes = (uint16_t)bytes;
    *out_commit_items = items;
    return 0;
}

mc_core_mode_t mc_core_mode_transition(mc_core_mode_t cur, mc_core_mode_ev_t ev)
{
    switch (ev) {
    case MC_CORE_MEV_SLEEP_BUTTON:
    case MC_CORE_MEV_USER_ACTIVITY:
        if (cur == MC_CORE_MODE_HEADLESS_MAINT || cur == MC_CORE_MODE_QUIESCING_SLEEP) return MC_CORE_MODE_ACTIVE_USER;
        return cur;
    case MC_CORE_MEV_BOOT_USER:
        if (cur == MC_CORE_MODE_BOOT || cur == MC_CORE_MODE_HEADLESS_MAINT || cur == MC_CORE_MODE_QUIESCING_SLEEP)
            return MC_CORE_MODE_ACTIVE_USER;
        return cur;
    case MC_CORE_MEV_BOOT_SERVICE:
        if (cur == MC_CORE_MODE_BOOT || cur == MC_CORE_MODE_QUIESCING_SLEEP) return MC_CORE_MODE_HEADLESS_MAINT;
        return cur;
    case MC_CORE_MEV_DRAIN_QUIET_OK:
        if (cur == MC_CORE_MODE_HEADLESS_MAINT) return MC_CORE_MODE_QUIESCING_SLEEP;
        return cur;
    case MC_CORE_MEV_SLEEP_PREP_FAILED:
        if (cur == MC_CORE_MODE_QUIESCING_SLEEP) return MC_CORE_MODE_ACTIVE_USER;
        return cur;
    case MC_CORE_MEV_SLEEP_BEGIN:
        if (cur == MC_CORE_MODE_ACTIVE_USER || cur == MC_CORE_MODE_HEADLESS_MAINT ||
            cur == MC_CORE_MODE_QUIESCING_SLEEP) return MC_CORE_MODE_QUIESCING_SLEEP;
        return cur;
    default:
        return cur;
    }
}

bool mc_core_retention_allowed(bool screen_awake, bool hp_active, uint8_t wakeup_reason,
                               uint16_t fram_msg_count, uint8_t fram_pending_drain,
                               uint16_t head, uint16_t tail, bool rx_window_open,
                               bool quiescing_or_sleeping)
{
    if (!screen_awake || !hp_active || quiescing_or_sleeping) return false;
    if (wakeup_reason != 0) return false;
    if (rx_window_open) return false;
    if (!mc_core_lp_has_pending(fram_pending_drain, fram_msg_count, head, tail) &&
        head == tail) {
        /* FRAM и RAM пусты и окно не открыто — условие допуска выполнено */
        return true;
    }
    return false;
}

void mc_tx_item_start(mc_tx_item_t *it, mc_chat_key_t chat_key, const char *text, uint32_t timestamp,
                      uint32_t request_id, bool retries_enabled)
{
    if (!it) return;
    memset(it, 0, sizeof(*it));
    it->used = true;
    it->state = MC_TX_ST_STORE_PENDING;
    it->chat_key = chat_key;
    size_t n = text ? strlen(text) : 0u;
    if (n >= sizeof(it->text)) n = sizeof(it->text) - 1u;
    if (n > 0) memcpy(it->text, text, n);
    it->text[n] = '\0';
    it->msg_ts = timestamp;
    it->request_id = request_id;
    it->retries_enabled = retries_enabled;
    it->target_status = MC_MSG_STATUS_PENDING;
    it->synced_status = MC_MSG_STATUS_PENDING;
    it->priority = 1u;
}

uint32_t mc_tx_item_on_initial_store_done(mc_tx_item_t *it, bool ok, uint32_t assigned_seq)
{
    if (!it || !it->used || it->state != MC_TX_ST_STORE_PENDING) return MC_TEV_NONE;
    if (!ok || assigned_seq == 0) {
        it->state = MC_TX_ST_TERMINAL;
        it->target_status = MC_MSG_STATUS_FAILED;
        it->reason = MC_MSG_REASON_TX_FAIL;
        return MC_TEV_EMIT_REQ_ERR | MC_TEV_FREE_READY;
    }
    it->store_seq = assigned_seq;
    it->synced_status = MC_MSG_STATUS_PENDING;
    it->target_status = MC_MSG_STATUS_PENDING;
    it->status_dirty = false;
    it->state = MC_TX_ST_QUEUED;
    return MC_TEV_EMIT_STORED;
}

int mc_tx_item_build_packet(mc_tx_item_t *it, const mc_crypto_ops_t *ops, const uint8_t self_pub32[32],
                            const uint8_t self_prv64[64], const uint8_t dm_shared32[32],
                            uint8_t chan_hash, const uint8_t ch_psk32[32], const char *sender_name,
                            const uint8_t scope_key16[16], uint8_t path_hash_size,
                            uint8_t *out_pkt, uint16_t max_out, uint16_t *out_len)
{
    if (!it || !it->used || !ops || !self_pub32) return MC_PROTO_ERR_ARG;
    if (it->chat_key.kind == MC_CHAT_DM) {
        uint8_t local_sec[32];
        const uint8_t *sec = dm_shared32;
        if (!sec) {
            if (!ops->ecdh || !self_prv64) return MC_PROTO_ERR_ARG;
            ops->ecdh(local_sec, it->chat_key.u.contact.pub_key, self_prv64);
            sec = local_sec;
        }
        return mc_proto_build_txt(ops, out_pkt, max_out, out_len, it->chat_key.u.contact.pub_key,
                                  self_pub32, sec, it->text, it->msg_ts, it->attempt,
                                  scope_key16, it->expected_ack);
    }
    return mc_proto_build_grp(ops, out_pkt, max_out, out_len, chan_hash, ch_psk32, sender_name, it->text,
                              it->msg_ts, path_hash_size, scope_key16, false);
}

void mc_tx_item_on_radio_started(mc_tx_item_t *it, uint64_t now_ms, uint64_t radio_watchdog_ms)
{
    if (!it || it->state != MC_TX_ST_QUEUED) return;
    it->state = MC_TX_ST_RADIO;
    it->radio_deadline_ms = now_ms + radio_watchdog_ms;
}

static uint32_t enter_status_sync(mc_tx_item_t *it)
{
    it->status_dirty = true;
    it->status_attempts = 0;
    /* Состояние уже выставлено вызывающим (TERMINAL или WAIT_ACK) */
    return MC_TEV_STATUS_FLUSH;
}

uint32_t mc_tx_item_on_radio_done(mc_tx_item_t *it, bool ok, uint64_t now_ms,
                                  bool is_flood_route, uint32_t airtime_ms, uint8_t path_hash_count)
{
    if (!it || !it->used || it->state != MC_TX_ST_RADIO) return MC_TEV_NONE;

    if (!ok) {
        it->target_status = MC_MSG_STATUS_FAILED;
        it->reason = MC_MSG_REASON_TX_FAIL;
        it->ack_armed = false;
        it->state = MC_TX_ST_TERMINAL;
        uint32_t f = enter_status_sync(it);
        return f | MC_TEV_EMIT_REQ_ERR;
    }

    it->target_status = MC_MSG_STATUS_SENT;
    it->reason = MC_MSG_REASON_NONE;
    if (it->chat_key.kind != MC_CHAT_DM) {
        it->ack_armed = false;
        it->state = MC_TX_ST_TERMINAL;
        return enter_status_sync(it) | MC_TEV_EMIT_REQ_OK;
    }

    it->state = MC_TX_ST_WAIT_ACK;
    uint8_t route = is_flood_route ? MC_ROUTE_FLOOD : MC_ROUTE_DIRECT;
    uint32_t tmo = mc_proto_timeout_for_route(route, airtime_ms, path_hash_count);
    it->last_ack_timeout_ms = tmo;
    it->ack_deadline_ms = now_ms + tmo;
    it->ack_armed = true;
    return enter_status_sync(it) | MC_TEV_EMIT_REQ_OK;
}

uint32_t mc_tx_item_tick(mc_tx_item_t *it, uint64_t now_ms)
{
    if (!it || !it->used) return MC_TEV_NONE;
    if (it->state == MC_TX_ST_RADIO && now_ms >= it->radio_deadline_ms) {
        return mc_tx_item_on_radio_done(it, false, now_ms, false, 0, 0);
    }
    if (it->state == MC_TX_ST_WAIT_ACK && now_ms >= it->ack_deadline_ms) {
        it->ack_armed = false;
        if (!it->retries_enabled) {
            /* Политика плана: при выключенных повторах статус остаётся SENT */
            it->target_status = MC_MSG_STATUS_SENT;
            it->state = MC_TX_ST_TERMINAL;
            uint32_t f = MC_TEV_NONE;
            if (it->status_dirty && !it->status_in_flight) f |= MC_TEV_STATUS_FLUSH;
            if (!it->status_dirty && !it->status_in_flight) f |= MC_TEV_FREE_READY;
            return f;
        }
        if (it->attempt < MC_PROTO_DM_MAX_RETRIES) {
            it->attempt++;
            it->state = MC_TX_ST_QUEUED;
            return MC_TEV_REQUEUE;
        }
        /* Попытки исчерпаны без ACK -> FAILED(NO_ACK) */
        it->target_status = MC_MSG_STATUS_FAILED;
        it->reason = MC_MSG_REASON_NO_ACK;
        it->state = MC_TX_ST_TERMINAL;
        return enter_status_sync(it);
    }
    return MC_TEV_NONE;
}

bool mc_tx_item_next_store_status(mc_tx_item_t *it, uint8_t *out_status, uint8_t *out_reason)
{
    if (!it || !it->used || !it->status_dirty || it->status_in_flight) return false;
    it->status_in_flight = true;
    it->status_writing = it->target_status;
    it->pending_reason_to_write = it->reason;
    it->status_attempts++;
    if (out_status) *out_status = it->target_status;
    if (out_reason) *out_reason = it->reason;
    return true;
}

uint32_t mc_tx_item_on_store_status_done(mc_tx_item_t *it, bool ok, uint8_t written_status, uint64_t now_ms)
{
    (void)now_ms;
    if (!it || !it->used || !it->status_in_flight) return MC_TEV_NONE;
    it->status_in_flight = false;
    it->synced_status = written_status;

    if (!ok) {
        if (it->status_attempts < 3u) {
            /* Повтор записи того же статуса ещё раз (bounded retries) */
            it->status_dirty = true;
            return MC_TEV_STATUS_FLUSH;
        }
        /* Исчерпали попытки записи статуса (например запись удалена retention) — не зацикливаем */
        it->status_dirty = false;
        if (it->state == MC_TX_ST_TERMINAL) return MC_TEV_EMIT_STATUS | MC_TEV_FREE_READY;
        return MC_TEV_NONE;
    }

    uint32_t flags = MC_TEV_NONE;
    if (it->target_status == written_status) {
        it->status_dirty = false;
        flags |= MC_TEV_EMIT_STATUS;
        if (it->state == MC_TX_ST_TERMINAL) flags |= MC_TEV_FREE_READY;
    } else {
        /* Пока писали промежуточный статус (SENT), пришло новое целевое (DELIVERED) — пишем следующее */
        it->status_dirty = true;
        flags |= MC_TEV_STATUS_FLUSH;
    }
    return flags;
}

uint32_t mc_tx_item_abort_for_sleep(mc_tx_item_t *it)
{
    if (!it || !it->used) return MC_TEV_NONE;
    if (it->state != MC_TX_ST_QUEUED) return MC_TEV_NONE;
    it->target_status = MC_MSG_STATUS_FAILED;
    it->reason = MC_MSG_REASON_REBOOT_OR_SLEEP;
    it->ack_armed = false;
    it->state = MC_TX_ST_TERMINAL;
    return enter_status_sync(it) | MC_TEV_EMIT_REQ_ERR;
}

uint32_t mc_tx_item_on_matching_ack(mc_tx_item_t *it, uint64_t now_ms)
{
    (void)now_ms;
    if (!it || !it->used || it->chat_key.kind != MC_CHAT_DM) return MC_TEV_NONE;
    if (it->state != MC_TX_ST_WAIT_ACK && it->state != MC_TX_ST_QUEUED) return MC_TEV_NONE;

    it->target_status = MC_MSG_STATUS_DELIVERED;
    it->reason = MC_MSG_REASON_NONE;
    it->ack_armed = false;
    it->state = MC_TX_ST_TERMINAL;
    return enter_status_sync(it);
}

/* ---- Таблица ожидаемых ACK ---- */

void mc_ack_table_reset(mc_ack_table_t *t)
{
    if (!t) return;
    memset(t, 0, sizeof(*t));
}

void mc_ack_table_add(mc_ack_table_t *t, const uint8_t ack4[4], uint8_t item_slot, uint32_t seq,
                      uint8_t attempt, uint64_t expire_ms)
{
    if (!t || !ack4) return;
    int free_idx = -1;
    for (int i = 0; i < MC_ACK_TABLE_MAX; i++) {
        if (!t->entries[i].used) { free_idx = i; break; }
    }
    int idx = (free_idx >= 0) ? free_idx : (int)(attempt % MC_ACK_TABLE_MAX);
    if (free_idx < 0) {
        /* Выбираем запись с наименьшим expire_ms среди занятых для детерминированного вытеснения */
        uint64_t min_exp = t->entries[0].expire_ms;
        idx = 0;
        for (int i = 1; i < MC_ACK_TABLE_MAX; i++) {
            if (t->entries[i].expire_ms < min_exp) { min_exp = t->entries[i].expire_ms; idx = i; }
        }
    }
    mc_ack_entry_t *e = &t->entries[idx];
    e->used = true;
    memcpy(e->ack4, ack4, 4);
    e->item_slot = item_slot;
    e->seq = seq;
    e->attempt = attempt;
    e->expire_ms = expire_ms;
}

int mc_ack_table_find(mc_ack_table_t *t, const uint8_t ack4[4], uint64_t now_ms)
{
    if (!t || !ack4) return -1;
    for (int i = 0; i < MC_ACK_TABLE_MAX; i++) {
        mc_ack_entry_t *e = &t->entries[i];
        if (!e->used) continue;
        if (e->expire_ms <= now_ms) { e->used = false; continue; }
        if (memcmp(e->ack4, ack4, 4) == 0) return i;
    }
    return -1;
}

void mc_ack_table_remove(mc_ack_table_t *t, int idx)
{
    if (!t || idx < 0 || idx >= MC_ACK_TABLE_MAX) return;
    t->entries[idx].used = false;
}

void mc_ack_table_remove_for_item(mc_ack_table_t *t, uint8_t item_slot)
{
    if (!t) return;
    for (int i = 0; i < MC_ACK_TABLE_MAX; i++) {
        if (t->entries[i].used && t->entries[i].item_slot == item_slot) t->entries[i].used = false;
    }
}
