#include "mc_client_core.h"

#include <stdlib.h>
#include <string.h>

#define MC_CLIENT_DEFAULT_QUERY_TIMEOUT_MS 15000u
#define MC_CLIENT_MIN_QUEUE_LEN            4u
#define MC_CLIENT_MAX_QUEUE_LEN            256u

static mc_sub_slot_t g_slots[MC_CLIENT_MAX_SUBSCRIBERS];
static mc_os_mutex_t *g_pool_mu = NULL;

static uint32_t next_open_gen(void)
{
    static uint32_t s_open_gen = 0;
    uint32_t v = __atomic_add_fetch(&s_open_gen, 1u, __ATOMIC_RELAXED);
    if (v == 0) v = __atomic_add_fetch(&s_open_gen, 1u, __ATOMIC_RELAXED);
    return v;
}

static uint32_t next_use_tag(void)
{
    static uint32_t s_use_tag = 0;
    uint32_t v = __atomic_add_fetch(&s_use_tag, 1u, __ATOMIC_RELAXED);
    if (v == 0) v = __atomic_add_fetch(&s_use_tag, 1u, __ATOMIC_RELAXED);
    return v;
}

static mc_os_mutex_t *slot_mutex(mc_sub_slot_t *s)
{
    mc_os_mutex_t *m = __atomic_load_n(&s->mu, __ATOMIC_ACQUIRE);
    if (m) return m;
    mc_os_mutex_t *created = mc_os_mutex_create();
    if (!created) return NULL;
    mc_os_mutex_t *expected = NULL;
    if (__atomic_compare_exchange_n(&s->mu, &expected, created, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return created;
    }
    mc_os_mutex_destroy(created);
    return expected;
}

static bool ensure_pool_mutex(void)
{
    if (__atomic_load_n(&g_pool_mu, __ATOMIC_ACQUIRE)) return true;
    mc_os_mutex_t *created = mc_os_mutex_create();
    if (!created) return false;
    mc_os_mutex_t *expected = NULL;
    if (__atomic_compare_exchange_n(&g_pool_mu, &expected, created, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return true;
    }
    mc_os_mutex_destroy(created);
    return true;
}

static void query_sweep_locked(uint32_t now_ms)
{
    for (int i = 0; i < MC_CLIENT_MAX_SUBSCRIBERS; i++) {
        mc_sub_slot_t *s = &g_slots[i];
        for (int k = 0; k < MC_CLIENT_QUERY_SLOTS; k++) {
            mc_query_slot_t *q = &s->qslots[k];
            if (q->state == MC_Q_PENDING &&
                (uint32_t)(now_ms - q->submitted_ms) >= q->timeout_ms) {
                q->state = MC_Q_ABANDONED;
            }
        }
    }
}

void mc_client_core_query_sweep_all(void)
{
    if (!ensure_pool_mutex()) return;
    mc_os_mutex_lock(g_pool_mu, MC_OS_WAIT_FOREVER);
    query_sweep_locked(mc_os_now_ms());
    mc_os_mutex_unlock(g_pool_mu);
}

int mc_client_core_open_count(void)
{
    int n = 0;
    for (int i = 0; i < MC_CLIENT_MAX_SUBSCRIBERS; i++) {
        mc_os_mutex_t *mu = slot_mutex(&g_slots[i]);
        if (!mu) continue;
        mc_os_mutex_lock(mu, MC_OS_WAIT_FOREVER);
        if (g_slots[i].state == MC_SUB_OPEN) n++;
        mc_os_mutex_unlock(mu);
    }
    return n;
}

esp_err_t mc_client_core_open(mc_client_t **out, const mc_client_config_t *cfg)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    *out = NULL;
    if (!ensure_pool_mutex()) return ESP_ERR_NO_MEM;

    uint16_t qlen = (cfg && cfg->event_queue_len) ? cfg->event_queue_len
                                                  : MC_CLIENT_DEFAULT_EVENT_QUEUE_LEN;
    if (qlen < MC_CLIENT_MIN_QUEUE_LEN) qlen = MC_CLIENT_MIN_QUEUE_LEN;
    if (qlen > MC_CLIENT_MAX_QUEUE_LEN) qlen = MC_CLIENT_MAX_QUEUE_LEN;
    uint32_t qtimeout = (cfg && cfg->query_timeout_ms) ? cfg->query_timeout_ms
                                                       : MC_CLIENT_DEFAULT_QUERY_TIMEOUT_MS;

    for (int i = 0; i < MC_CLIENT_MAX_SUBSCRIBERS; i++) {
        mc_sub_slot_t *s = &g_slots[i];
        mc_os_mutex_t *mu = slot_mutex(s);
        if (!mu) continue;
        mc_os_mutex_lock(mu, MC_OS_WAIT_FOREVER);
        if (s->state != MC_SUB_FREE || s->q != NULL) {
            mc_os_mutex_unlock(mu);
            continue;
        }

        mc_os_queue_t *q = mc_os_queue_create(qlen, (uint16_t)sizeof(mc_event_t));
        if (!q) {
            mc_os_mutex_unlock(mu);
            return ESP_ERR_NO_MEM;
        }

        bool bufs_ok = true;
        for (int k = 0; k < MC_CLIENT_QUERY_SLOTS; k++) {
            if (!s->qslots[k].items) {
                s->qslots[k].items = (mc_message_view_t *)mc_os_alloc(
                    (size_t)MC_CLIENT_MAX_PAGE_SIZE * sizeof(mc_message_view_t));
            }
            if (!s->qslots[k].items) bufs_ok = false;
        }
        if (!bufs_ok) {
            mc_os_queue_destroy(q);
            mc_os_mutex_unlock(mu);
            return ESP_ERR_NO_MEM;
        }

        mc_client_t *c = (mc_client_t *)calloc(1, sizeof(*c));
        if (!c) {
            mc_os_queue_destroy(q);
            mc_os_mutex_unlock(mu);
            return ESP_ERR_NO_MEM;
        }

        uint32_t gen = next_open_gen();
        for (int k = 0; k < MC_CLIENT_QUERY_SLOTS; k++) {
            /* Q_ABANDONED сохраняем до завершения worker'а предыдущего клиента (освободит end_exec). */
            if (s->qslots[k].state != MC_Q_ABANDONED) {
                s->qslots[k].state = MC_Q_FREE;
                s->qslots[k].request_id = 0;
            }
            s->qslots[k].meta.count = 0;
        }
        c->sub_index = (uint8_t)i;
        c->open_gen = gen;
        c->query_timeout_ms = qtimeout;

        s->q = q;
        s->event_seq = 0;
        s->overflow_pending = false;
        s->open_gen = gen;
        s->owner = c;
        s->state = MC_SUB_OPEN;
        mc_os_mutex_unlock(mu);

        *out = c;
        return ESP_OK;
    }
    return ESP_ERR_NO_MEM; /* таблица подписок заполнена */
}

esp_err_t mc_client_core_close(mc_client_t *client)
{
    if (!client) return ESP_ERR_INVALID_ARG;
    if (client->sub_index >= MC_CLIENT_MAX_SUBSCRIBERS) return ESP_ERR_INVALID_ARG;

    mc_sub_slot_t *s = &g_slots[client->sub_index];
    mc_os_mutex_t *mu = slot_mutex(s);
    if (!mu) return ESP_ERR_INVALID_STATE;

    /* 1. Под блокировкой слота запрещаем все новые push (publish держит mu на время xQueueSend).
     *    Все уже начавшиеся отправки завершились до того, как мы получили mu. */
    mc_os_mutex_lock(mu, MC_OS_WAIT_FOREVER);
    if (s->state != MC_SUB_OPEN || s->owner != client || s->open_gen != client->open_gen) {
        mc_os_mutex_unlock(mu);
        return ESP_ERR_INVALID_STATE;
    }
    s->state = MC_SUB_CLOSING;
    mc_os_mutex_unlock(mu);

    /* 2. Отменяем/помечаем все query-слоты клиента. Буферы items принадлежат постоянному слоту
     *    таблицы и НЕ освобождаются — поздний worker допишет их и сбросит ABANDONED→FREE без события. */
    mc_os_mutex_lock(g_pool_mu, MC_OS_WAIT_FOREVER);
    for (int k = 0; k < MC_CLIENT_QUERY_SLOTS; k++) {
        mc_query_slot_t *qs = &s->qslots[k];
        if (qs->state == MC_Q_PENDING) qs->state = MC_Q_ABANDONED;
        else if (qs->state == MC_Q_READY) {
            qs->state = MC_Q_FREE;
            qs->request_id = 0;
        }
    }
    mc_os_mutex_unlock(g_pool_mu);

    /* 3. Изолируем очередь от слота, меняем состояние на FREE и удаляем очередь. */
    mc_os_mutex_lock(mu, MC_OS_WAIT_FOREVER);
    mc_os_queue_t *q = s->q;
    s->q = NULL;
    s->owner = NULL;
    s->state = MC_SUB_FREE;
    mc_os_mutex_unlock(mu);

    if (q) mc_os_queue_destroy(q);
    free(client);
    return ESP_OK;
}

static void publish_locked(mc_sub_slot_t *s, const mc_event_t *ev)
{
    mc_event_t tmp;
    memcpy(&tmp, ev, sizeof(tmp));
    tmp.hdr.event_seq = s->event_seq + 1u;
    if (s->q && mc_os_queue_send(s->q, &tmp, 0)) {
        s->event_seq++;
    } else {
        /* Очередь полна (или слот закрывается): флаг доживёт до разгрузки очереди,
         * event_seq растёт, чтобы доставленные позже события показали пропуск. */
        s->overflow_pending = true;
        s->event_seq++;
    }
}

void mc_client_core_publish_all(const mc_event_t *ev)
{
    if (!ev) return;
    for (int i = 0; i < MC_CLIENT_MAX_SUBSCRIBERS; i++) {
        mc_sub_slot_t *s = &g_slots[i];
        mc_os_mutex_t *mu = __atomic_load_n(&s->mu, __ATOMIC_ACQUIRE);
        if (!mu) continue;
        mc_os_mutex_lock(mu, MC_OS_WAIT_FOREVER);
        if (s->state == MC_SUB_OPEN && s->q != NULL) publish_locked(s, ev);
        mc_os_mutex_unlock(mu);
    }
}

void mc_client_core_publish_to(uint8_t sub_index, uint32_t open_gen, const mc_event_t *ev)
{
    if (!ev || sub_index >= MC_CLIENT_MAX_SUBSCRIBERS) return;
    mc_sub_slot_t *s = &g_slots[sub_index];
    mc_os_mutex_t *mu = __atomic_load_n(&s->mu, __ATOMIC_ACQUIRE);
    if (!mu) return;
    mc_os_mutex_lock(mu, MC_OS_WAIT_FOREVER);
    if (s->state == MC_SUB_OPEN && s->q != NULL && s->open_gen == open_gen) publish_locked(s, ev);
    mc_os_mutex_unlock(mu);
}

bool mc_client_core_poll_event(mc_client_t *client, mc_event_t *ev, uint32_t timeout_ms)
{
    if (!client || !ev || client->sub_index >= MC_CLIENT_MAX_SUBSCRIBERS) return false;
    mc_sub_slot_t *s = &g_slots[client->sub_index];
    mc_os_mutex_t *mu = __atomic_load_n(&s->mu, __ATOMIC_ACQUIRE);
    if (!mu) return false;

    uint32_t start = mc_os_now_ms();
    for (;;) {
        mc_os_queue_t *q = NULL;
        mc_os_mutex_lock(mu, MC_OS_WAIT_FOREVER);
        if (s->state != MC_SUB_OPEN || s->q == NULL || s->open_gen != client->open_gen) {
            mc_os_mutex_unlock(mu);
            return false;
        }
        q = s->q;
        if (s->overflow_pending && mc_os_queue_count(q) == 0) {
            s->overflow_pending = false;
            memset(ev, 0, sizeof(*ev));
            ev->hdr.event_seq = s->event_seq + 1u;
            ev->hdr.type = (uint16_t)MC_EV_RESYNC_REQUIRED;
            s->event_seq++;
            mc_os_mutex_unlock(mu);
            return true;
        }
        mc_os_mutex_unlock(mu);

        uint32_t wait_ms = 0;
        if (timeout_ms != 0) {
            if (timeout_ms == MC_OS_WAIT_FOREVER) {
                wait_ms = MC_OS_WAIT_FOREVER;
            } else {
                uint32_t elapsed = mc_os_now_ms() - start;
                if (elapsed >= timeout_ms) wait_ms = 0;
                else wait_ms = timeout_ms - elapsed;
            }
        }
        if (mc_os_queue_recv(q, ev, wait_ms)) {
            return true;
        }
        /* Таймаут истёк: делаем последний неблокирующий проход проверки overflow_pending. */
        if (timeout_ms != 0 && timeout_ms != MC_OS_WAIT_FOREVER) {
            mc_os_mutex_lock(mu, MC_OS_WAIT_FOREVER);
            if (s->state == MC_SUB_OPEN && s->q != NULL && s->overflow_pending &&
                mc_os_queue_count(s->q) == 0) {
                s->overflow_pending = false;
                memset(ev, 0, sizeof(*ev));
                ev->hdr.event_seq = s->event_seq + 1u;
                ev->hdr.type = (uint16_t)MC_EV_RESYNC_REQUIRED;
                s->event_seq++;
                mc_os_mutex_unlock(mu);
                return true;
            }
            mc_os_mutex_unlock(mu);
        }
        return false;
    }
}

esp_err_t mc_client_core_query_alloc(mc_client_t *client, mc_chat_key_t chat,
                                     const mc_page_params_t *page, uint32_t request_id,
                                     mc_query_job_t *out_job)
{
    if (!client || !page || !out_job || client->sub_index >= MC_CLIENT_MAX_SUBSCRIBERS) {
        return ESP_ERR_INVALID_ARG;
    }
    if (page->limit == 0 || page->limit > MC_CLIENT_MAX_PAGE_SIZE || request_id == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    mc_sub_slot_t *s = &g_slots[client->sub_index];
    if (s->state != MC_SUB_OPEN || s->open_gen != client->open_gen) {
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t now_ms = mc_os_now_ms();
    mc_os_mutex_lock(g_pool_mu, MC_OS_WAIT_FOREVER);
    query_sweep_locked(now_ms);
    int free_idx = -1;
    for (int k = 0; k < MC_CLIENT_QUERY_SLOTS; k++) {
        if (s->qslots[k].state == MC_Q_FREE) { free_idx = k; break; }
    }
    if (free_idx < 0) {
        mc_os_mutex_unlock(g_pool_mu);
        return ESP_ERR_NO_MEM; /* QUEUE_FULL слотов пула на клиент */
    }

    mc_query_slot_t *qs = &s->qslots[free_idx];
    uint32_t tag = next_use_tag();
    qs->state = MC_Q_PENDING;
    qs->request_id = request_id;
    qs->use_tag = tag;
    qs->submitted_ms = now_ms;
    qs->timeout_ms = client->query_timeout_ms;
    qs->meta.count = 0;
    mc_os_mutex_unlock(g_pool_mu);

    memset(out_job, 0, sizeof(*out_job));
    out_job->sub_index = client->sub_index;
    out_job->slot_idx = (uint8_t)free_idx;
    out_job->open_gen = client->open_gen;
    out_job->use_tag = tag;
    out_job->request_id = request_id;
    out_job->chat = chat;
    out_job->page = *page;
    return ESP_OK;
}

esp_err_t mc_client_core_query_abort(const mc_query_job_t *job)
{
    if (!job || job->sub_index >= MC_CLIENT_MAX_SUBSCRIBERS || job->slot_idx >= MC_CLIENT_QUERY_SLOTS) {
        return ESP_ERR_INVALID_ARG;
    }
    mc_sub_slot_t *s = &g_slots[job->sub_index];
    mc_os_mutex_lock(g_pool_mu, MC_OS_WAIT_FOREVER);
    mc_query_slot_t *qs = &s->qslots[job->slot_idx];
    if (qs->use_tag == job->use_tag && qs->request_id == job->request_id && qs->state == MC_Q_PENDING) {
        qs->state = MC_Q_FREE;
        qs->request_id = 0;
    }
    mc_os_mutex_unlock(g_pool_mu);
    return ESP_OK;
}

bool mc_client_core_query_begin_exec(const mc_query_job_t *job, mc_message_view_t **out_items, uint16_t *out_capacity)
{
    if (!job || !out_items || job->sub_index >= MC_CLIENT_MAX_SUBSCRIBERS || job->slot_idx >= MC_CLIENT_QUERY_SLOTS) {
        return false;
    }
    mc_sub_slot_t *s = &g_slots[job->sub_index];
    mc_os_mutex_lock(g_pool_mu, MC_OS_WAIT_FOREVER);
    mc_query_slot_t *qs = &s->qslots[job->slot_idx];
    if (qs->use_tag != job->use_tag || qs->request_id != job->request_id) {
        mc_os_mutex_unlock(g_pool_mu);
        return false;
    }
    if (qs->state == MC_Q_ABANDONED) {
        qs->state = MC_Q_FREE;
        qs->request_id = 0;
        mc_os_mutex_unlock(g_pool_mu);
        return false;
    }
    if (qs->state != MC_Q_PENDING) {
        mc_os_mutex_unlock(g_pool_mu);
        return false;
    }
    /* Буфер принадлежит слоту до end_exec: ни take, ни cancel, ни close не переведут его в FREE раньше нас. */
    *out_items = qs->items;
    if (out_capacity) *out_capacity = MC_CLIENT_MAX_PAGE_SIZE;
    mc_os_mutex_unlock(g_pool_mu);
    return true;
}

void mc_client_core_query_end_exec(const mc_query_job_t *job, const mc_page_result_meta_t *meta)
{
    if (!job || !meta || job->sub_index >= MC_CLIENT_MAX_SUBSCRIBERS || job->slot_idx >= MC_CLIENT_QUERY_SLOTS) {
        return;
    }
    mc_sub_slot_t *s = &g_slots[job->sub_index];
    bool ready = false;
    mc_ev_messages_page_ready_t ready_ev;

    mc_os_mutex_lock(g_pool_mu, MC_OS_WAIT_FOREVER);
    mc_query_slot_t *qs = &s->qslots[job->slot_idx];
    if (qs->use_tag != job->use_tag || qs->request_id != job->request_id) {
        mc_os_mutex_unlock(g_pool_mu);
        return;
    }
    if (qs->state == MC_Q_PENDING) {
        qs->meta = *meta;
        if (qs->meta.count > MC_CLIENT_MAX_PAGE_SIZE) qs->meta.count = MC_CLIENT_MAX_PAGE_SIZE;
        qs->state = MC_Q_READY;
        ready = true;
        memset(&ready_ev, 0, sizeof(ready_ev));
        ready_ev.request_id = job->request_id;
        ready_ev.code = qs->meta.code;
        ready_ev.count = qs->meta.count;
        ready_ev.total_stored = qs->meta.total_stored;
        ready_ev.generation = qs->meta.generation;
    } else if (qs->state == MC_Q_ABANDONED) {
        qs->state = MC_Q_FREE;
        qs->request_id = 0;
    }
    mc_os_mutex_unlock(g_pool_mu);

    if (ready) {
        mc_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.hdr.type = (uint16_t)MC_EV_MESSAGES_PAGE_READY;
        ev.u.messages_page_ready = ready_ev;
        mc_client_core_publish_to(job->sub_index, job->open_gen, &ev);
    }
}

esp_err_t mc_client_core_take_page(mc_client_t *client, uint32_t request_id,
                                   mc_message_view_t *out, uint16_t max_count,
                                   mc_page_result_meta_t *out_meta)
{
    if (!client || !out_meta || request_id == 0 || client->sub_index >= MC_CLIENT_MAX_SUBSCRIBERS) {
        return ESP_ERR_INVALID_ARG;
    }
    mc_sub_slot_t *s = &g_slots[client->sub_index];
    uint32_t now_ms = mc_os_now_ms();

    mc_os_mutex_lock(g_pool_mu, MC_OS_WAIT_FOREVER);
    query_sweep_locked(now_ms);
    mc_query_slot_t *qs = NULL;
    for (int k = 0; k < MC_CLIENT_QUERY_SLOTS; k++) {
        if (s->qslots[k].state != MC_Q_FREE && s->qslots[k].request_id == request_id) {
            qs = &s->qslots[k];
            break;
        }
    }
    if (!qs) {
        mc_os_mutex_unlock(g_pool_mu);
        return ESP_ERR_NOT_FOUND;
    }
    if (qs->state != MC_Q_READY) {
        mc_os_mutex_unlock(g_pool_mu);
        return ESP_ERR_INVALID_STATE;
    }

    *out_meta = qs->meta;
    if (qs->meta.code != MC_CLIENT_OK) {
        mc_client_err_t c = (mc_client_err_t)qs->meta.code;
        qs->state = MC_Q_FREE;
        qs->request_id = 0;
        mc_os_mutex_unlock(g_pool_mu);
        return mc_client_err_to_esp(c);
    }
    if (max_count < qs->meta.count || (qs->meta.count > 0 && !out)) {
        mc_os_mutex_unlock(g_pool_mu);
        return ESP_ERR_INVALID_ARG;
    }
    if (qs->meta.count > 0) {
        memcpy(out, qs->items, (size_t)qs->meta.count * sizeof(mc_message_view_t));
    }
    qs->state = MC_Q_FREE;
    qs->request_id = 0;
    mc_os_mutex_unlock(g_pool_mu);
    return ESP_OK;
}

esp_err_t mc_client_core_cancel_query(mc_client_t *client, uint32_t request_id)
{
    if (!client || request_id == 0 || client->sub_index >= MC_CLIENT_MAX_SUBSCRIBERS) {
        return ESP_ERR_INVALID_ARG;
    }
    mc_sub_slot_t *s = &g_slots[client->sub_index];
    mc_os_mutex_lock(g_pool_mu, MC_OS_WAIT_FOREVER);
    mc_query_slot_t *qs = NULL;
    for (int k = 0; k < MC_CLIENT_QUERY_SLOTS; k++) {
        if (s->qslots[k].state != MC_Q_FREE && s->qslots[k].request_id == request_id) {
            qs = &s->qslots[k];
            break;
        }
    }
    if (!qs) {
        mc_os_mutex_unlock(g_pool_mu);
        return ESP_ERR_NOT_FOUND;
    }
    if (qs->state == MC_Q_READY) {
        qs->state = MC_Q_FREE;
        qs->request_id = 0;
    } else {
        qs->state = MC_Q_ABANDONED; /* worker освободит при завершении или пропуске при выборке из очереди */
    }
    mc_os_mutex_unlock(g_pool_mu);
    return ESP_OK;
}
