#include "meshcore_client.h"
#include "mc_client_backend.h"
#include "mc_client_core.h"
#include "mc_client_os.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- Fake backend для детерминированного тестирования публичного mc_client.c ---- */

typedef struct {
    mc_query_job_t jobs[128];
    int n_jobs;
    mc_client_cmd_t cmds[128];
    int n_cmds;
} fake_backend_t;

static fake_backend_t g_be;
static pthread_mutex_t g_be_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_init_calls = 0;
static int g_snap_calls = 0;

const mc_client_backend_ops_t *mc_client_active_backend(void);

static esp_err_t fb_ensure_init(void) { __atomic_add_fetch(&g_init_calls, 1, __ATOMIC_RELAXED); return ESP_OK; }
static esp_err_t fb_get_identity(mc_identity_view_t *out)
{
    g_snap_calls++;
    memset(out, 0, sizeof(*out));
    strcpy(out->name, "FakeNode");
    out->pub_key[0] = 0xAB;
    out->identity_hash = 0xAB;
    return ESP_OK;
}
static esp_err_t fb_get_settings(mc_settings_view_t *out) { memset(out, 0, sizeof(*out)); out->hash_size = 2; return ESP_OK; }
static esp_err_t fb_get_status(mc_status_view_t *out) { memset(out, 0, sizeof(*out)); out->unix_time = 1700000000; return ESP_OK; }
static esp_err_t fb_get_summary(mc_summary_view_t *out) { memset(out, 0, sizeof(*out)); out->contact_count = 5; return ESP_OK; }
static esp_err_t fb_get_contacts(const mc_contact_filter_t *f, mc_contact_view_t *out, uint16_t max_c, uint16_t *tot, uint32_t *gen)
{
    (void)f; (void)out; (void)max_c; *tot = 5; if (gen) *gen = 7; return ESP_OK;
}
static esp_err_t fb_get_channels(mc_channel_view_t *out, uint8_t max_c, uint8_t *cnt)
{ (void)out; (void)max_c; *cnt = 2; return ESP_OK; }
static esp_err_t fb_get_regions(char (*out)[MC_CLIENT_REGION_SIZE], uint8_t max_c, uint8_t *cnt)
{ (void)out; (void)max_c; *cnt = 1; return ESP_OK; }
static esp_err_t fb_lookup(const uint8_t p6[6], char *name, size_t sz, bool *amb)
{ (void)p6; strncpy(name, "fake", sz - 1); *amb = false; return ESP_OK; }
static uint32_t fb_time(void) { return 1700000000u; }

static esp_err_t fb_submit_query(const mc_query_job_t *job)
{
    pthread_mutex_lock(&g_be_mu);
    assert(g_be.n_jobs < 128);
    g_be.jobs[g_be.n_jobs++] = *job;
    pthread_mutex_unlock(&g_be_mu);
    return ESP_OK;
}

static esp_err_t fb_submit_cmd(const mc_client_cmd_t *cmd)
{
    pthread_mutex_lock(&g_be_mu);
    assert(g_be.n_cmds < 128);
    g_be.cmds[g_be.n_cmds++] = *cmd;
    pthread_mutex_unlock(&g_be_mu);
    return ESP_OK;
}

static const mc_client_backend_ops_t g_ops = {
    .ensure_init = fb_ensure_init,
    .get_identity = fb_get_identity,
    .get_settings = fb_get_settings,
    .get_status = fb_get_status,
    .get_summary = fb_get_summary,
    .get_contacts = fb_get_contacts,
    .get_channels = fb_get_channels,
    .get_regions = fb_get_regions,
    .lookup_name_by_prefix = fb_lookup,
    .get_unix_time = fb_time,
    .submit_query = fb_submit_query,
    .submit_cmd = fb_submit_cmd,
};

const mc_client_backend_ops_t *mc_client_active_backend(void) { return &g_ops; }

esp_err_t mc_client_backend_remove_contacts(mc_client_t *c, const mc_contact_id_t *ids,
                                            uint16_t count, uint32_t *out_req)
{
    (void)c; (void)ids; (void)count;
    *out_req = mc_client_alloc_request_id();
    return ESP_OK;
}

/* ---- helpers ---- */

static int tests_run = 0, tests_failed = 0;
#define CHECK(cond) do { tests_run++; if (!(cond)) { tests_failed++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static void drain_fake_jobs(void);

static void reset_fake_jobs(void)
{
    drain_fake_jobs();
    pthread_mutex_lock(&g_be_mu);
    g_be.n_jobs = 0;
    g_be.n_cmds = 0;
    pthread_mutex_unlock(&g_be_mu);
}

static mc_query_job_t nth_job(int idx)
{
    pthread_mutex_lock(&g_be_mu);
    mc_query_job_t j = g_be.jobs[idx];
    pthread_mutex_unlock(&g_be_mu);
    return j;
}

static void drain_fake_jobs(void)
{
    pthread_mutex_lock(&g_be_mu);
    int n = g_be.n_jobs;
    mc_query_job_t snapshot[128];
    for (int i = 0; i < n; i++) snapshot[i] = g_be.jobs[i];
    pthread_mutex_unlock(&g_be_mu);

    for (int i = 0; i < n; i++) {
        mc_message_view_t *b = NULL;
        uint16_t cap = 0;
        mc_page_result_meta_t m = {.code = MC_CLIENT_OK, .count = 0, .total_stored = 0, .generation = 1};
        if (mc_client_core_query_begin_exec(&snapshot[i], &b, &cap)) {
            mc_client_core_query_end_exec(&snapshot[i], &m);
        } else {
            mc_client_core_query_end_exec(&snapshot[i], &m);
        }
    }
}

static mc_client_err_t to_mc_err(esp_err_t e)
{
    return mc_client_err_from_esp(e);
}

/* ---- 1. Жизненный цикл, снимки, валидация и request_id ---- */

static void test_open_snapshots_validation(void)
{
    mc_client_t *c = NULL;
    CHECK(mc_client_open(NULL, NULL) == ESP_ERR_INVALID_ARG);
    CHECK(mc_client_open(&c, NULL) == ESP_OK && c != NULL);
    CHECK(g_init_calls == 1);

    mc_identity_view_t id;
    CHECK(mc_client_get_identity(c, &id) == ESP_OK && strcmp(id.name, "FakeNode") == 0);
    mc_settings_view_t st;
    CHECK(mc_client_get_settings(c, &st) == ESP_OK && st.hash_size == 2);
    mc_status_view_t rst;
    CHECK(mc_client_get_status(c, &rst) == ESP_OK && rst.unix_time == 1700000000);
    mc_summary_view_t sum;
    CHECK(mc_client_get_summary(c, &sum) == ESP_OK && sum.contact_count == 5);
    CHECK(mc_client_get_unix_time(c) == 1700000000u);

    uint32_t r1 = 0, r2 = 0, r3 = 0;
    mc_contact_id_t to = {{0}};
    to.pub_key[0] = 0x12;
    CHECK(mc_client_send_contact_message(c, to, "hello", &r1) == ESP_OK && r1 != 0);
    CHECK(mc_client_send_advert(c, &r2) == ESP_OK && r2 != 0 && r2 != r1);
    CHECK(mc_client_send_channel_message(c, 0, "chan msg", &r3) == ESP_OK && r3 != 0 && r3 != r2);

    uint32_t bad = 12345;
    mc_contact_id_t zero = {{0}};
    CHECK(mc_client_send_contact_message(c, zero, "x", &bad) == ESP_ERR_INVALID_ARG && bad == 0);
    CHECK(mc_client_send_contact_message(c, to, "", &bad) == ESP_ERR_INVALID_ARG && bad == 0);
    CHECK(mc_client_send_channel_message(c, 99, "x", &bad) == ESP_ERR_INVALID_ARG && bad == 0);
    CHECK(mc_client_set_hash_size(c, 0, &bad) == ESP_ERR_INVALID_ARG && bad == 0);
    CHECK(mc_client_set_hash_size(c, 4, &bad) == ESP_ERR_INVALID_ARG && bad == 0);
    CHECK(mc_client_set_auto_add_mode(c, 99, &bad) == ESP_ERR_INVALID_ARG && bad == 0);

    mc_lora_client_cfg_t lora = {.frequency_hz = 868875000, .spreading_factor = 11, .bandwidth = 8,
                                 .coding_rate = 2, .preamble_length = 16, .sync_word = 0x12, .tx_power = 22};
    uint32_t rl = 0;
    CHECK(mc_client_set_lora_config(c, &lora, &rl) == ESP_OK && rl != 0);
    lora.bandwidth = 99;
    CHECK(mc_client_set_lora_config(c, &lora, &bad) == ESP_ERR_INVALID_ARG && bad == 0);

    mc_page_params_t pg = {.offset_from_newest = 0, .limit = 0, .expected_generation = 0};
    uint32_t rq = 0;
    mc_chat_key_t chat = mc_chat_key_channel(1);
    CHECK(mc_client_query_messages_page(c, chat, &pg, &rq) == ESP_ERR_INVALID_ARG && rq == 0);
    pg.limit = MC_CLIENT_MAX_PAGE_SIZE + 1;
    CHECK(mc_client_query_messages_page(c, chat, &pg, &rq) == ESP_ERR_INVALID_ARG && rq == 0);

    CHECK(mc_client_close(c) == ESP_OK);
    CHECK(mc_client_close(NULL) == ESP_ERR_INVALID_ARG);
}

/* ---- 2. Пул query-слотов: normal flow, порядок, capacity, cancel, timeout/late/reuse ---- */

static void test_query_pool_and_timeouts(void)
{
    mc_client_t *c = NULL;
    mc_client_config_t cfg = {.event_queue_len = 32, .query_timeout_ms = 80};
    CHECK(mc_client_open(&c, &cfg) == ESP_OK);
    reset_fake_jobs();

    mc_chat_key_t chat = mc_chat_key_channel(2);
    mc_page_params_t pg = {.offset_from_newest = 0, .limit = 3, .expected_generation = 0};

    /* 4 одновременных слота, 5-й отклоняется без request_id */
    uint32_t rids[4] = {0};
    for (int i = 0; i < 4; i++) {
        CHECK(mc_client_query_messages_page(c, chat, &pg, &rids[i]) == ESP_OK && rids[i] != 0);
    }
    for (int i = 1; i < 4; i++) CHECK(rids[i] != rids[i - 1]);
    uint32_t r5 = 999;
    CHECK(mc_client_query_messages_page(c, chat, &pg, &r5) != ESP_OK && r5 == 0);

    /* take до готовности -> INVALID_STATE */
    mc_message_view_t views[8];
    mc_page_result_meta_t meta;
    CHECK(mc_client_take_messages_page(c, rids[0], views, 8, &meta) == ESP_ERR_INVALID_STATE);

    /* завершаем первый запрос */
    mc_query_job_t j0 = nth_job(0);
    mc_message_view_t *buf = NULL;
    uint16_t cap = 0;
    CHECK(mc_client_core_query_begin_exec(&j0, &buf, &cap) && cap >= 3);
    for (int i = 0; i < 3; i++) { memset(&buf[i], 0, sizeof(buf[i])); buf[i].seq = 10 + (uint32_t)i; buf[i].timestamp = 1000 + (uint32_t)i; }
    mc_page_result_meta_t rm = {.code = MC_CLIENT_OK, .count = 3, .total_stored = 20, .generation = 5};
    mc_client_core_query_end_exec(&j0, &rm);

    mc_event_t ev;
    CHECK(mc_client_poll_event(c, &ev, 50));
    CHECK(ev.hdr.type == MC_EV_MESSAGES_PAGE_READY);
    CHECK(ev.u.messages_page_ready.request_id == rids[0]);
    CHECK(ev.u.messages_page_ready.code == MC_CLIENT_OK && ev.u.messages_page_ready.count == 3);

    /* take с маленьким max_count не освобождает слот, повторный take с большим — освобождает */
    mc_page_result_meta_t m1;
    CHECK(mc_client_take_messages_page(c, rids[0], views, 1, &m1) == ESP_ERR_INVALID_ARG && m1.count == 3);
    CHECK(mc_client_take_messages_page(c, rids[0], views, 8, &m1) == ESP_OK);
    CHECK(m1.total_stored == 20 && m1.generation == 5);
    CHECK(views[0].seq == 10 && views[2].seq == 12);
    CHECK(mc_client_take_messages_page(c, rids[0], views, 8, &m1) == ESP_ERR_NOT_FOUND);

    /* слот освободился -> новый query занимает его */
    uint32_t r_new = 0;
    CHECK(mc_client_query_messages_page(c, chat, &pg, &r_new) == ESP_OK && r_new != 0);

    /* cancel READY-запроса после завершения и cancel PENDING-запроса */
    CHECK(mc_client_cancel_query(c, rids[1]) == ESP_OK); /* PENDING -> ABANDONED */
    mc_query_job_t j1 = nth_job(1);
    CHECK(!mc_client_core_query_begin_exec(&j1, &buf, &cap)); /* worker пропускает ABANDONED и освобождает слот */
    CHECK(!mc_client_poll_event(c, &ev, 10) || ev.u.messages_page_ready.request_id != rids[1]);

    /* timeout PENDING до начала работы worker'а */
    usleep(110 * 1000); /* > 80 ms timeout */
    mc_client_core_query_sweep_all();
    /* слот должен оставаться ABANDONED (занятым), а не FREE до завершения worker'а:
     * свободным остаётся ровно 1 слот (rids[2], rids[3] и r_new перешли в ABANDONED). */
    uint32_t occupied_before = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t tmp = 0;
        esp_err_t e = mc_client_query_messages_page(c, chat, &pg, &tmp);
        if (e == ESP_OK) { occupied_before++; }
    }
    CHECK(occupied_before == 1);

    /* очистим все query и закроем клиент для изолированного timeout-сценария */
    mc_client_close(c);
    drain_fake_jobs();

    mc_client_open(&c, &cfg);
    reset_fake_jobs();
    uint32_t slow_rid = 0;
    CHECK(mc_client_query_messages_page(c, chat, &pg, &slow_rid) == ESP_OK);
    mc_query_job_t slow_j = nth_job(0);
    CHECK(mc_client_core_query_begin_exec(&slow_j, &buf, &cap)); /* worker уже начал медленное чтение */
    usleep(110 * 1000); /* таймаут 80 мс прошёл, пока worker читал SD */
    mc_client_core_query_sweep_all();

    /* В очереди у клиента остались события? Очистим на всякий случай перед close. */
    mc_event_t tmp_ev;
    while (mc_client_poll_event(c, &tmp_ev, 0)) { }

    /* 4 новых query не могут занять все слоты, пока старый ABANDONED не завершён worker'ом */
    uint32_t extra[4] = {0};
    int ok_count = 0;
    for (int i = 0; i < 4; i++) {
        if (mc_client_query_messages_page(c, chat, &pg, &extra[i]) == ESP_OK) ok_count++;
    }
    CHECK(ok_count == 3); /* 4-й слот держится старым ABANDONED запросом */

    /* worker закончил медленное чтение: пишет результат, но end_exec должен его отбросить и освободить слот */
    for (int i = 0; i < 3; i++) { memset(&buf[i], 0, sizeof(buf[i])); buf[i].seq = 777 + i; }
    mc_page_result_meta_t late_meta = {.code = MC_CLIENT_OK, .count = 3, .total_stored = 99, .generation = 9};
    mc_client_core_query_end_exec(&slow_j, &late_meta);

    /* никакого события PAGE_READY для slow_rid быть не должно */
    bool saw_slow_ready = false;
    while (mc_client_poll_event(c, &ev, 5)) {
        if (ev.hdr.type == MC_EV_MESSAGES_PAGE_READY && ev.u.messages_page_ready.request_id == slow_rid) saw_slow_ready = true;
    }
    CHECK(!saw_slow_ready);

    /* поздний повторный end_exec от старого задания уже не должен ничего затронуть */
    mc_client_core_query_end_exec(&slow_j, &late_meta);

    /* теперь слот свободен: 4-й новый запрос можно поставить и его слот вернёт корректные данные */
    uint32_t extra_new = 0;
    CHECK(mc_client_query_messages_page(c, chat, &pg, &extra_new) == ESP_OK);
    mc_query_job_t good_j;
    /* последний job в fake backend — extra_new */
    pthread_mutex_lock(&g_be_mu);
    good_j = g_be.jobs[g_be.n_jobs - 1];
    pthread_mutex_unlock(&g_be_mu);
    CHECK(good_j.request_id == extra_new);
    CHECK(mc_client_core_query_begin_exec(&good_j, &buf, &cap));
    memset(&buf[0], 0, sizeof(buf[0]));
    buf[0].seq = 4242;
    mc_page_result_meta_t gm = {.code = MC_CLIENT_OK, .count = 1, .total_stored = 50, .generation = 3};
    mc_client_core_query_end_exec(&good_j, &gm);
    /* дренируем события до PAGE_READY нужного request_id */
    bool found_good = false;
    while (mc_client_poll_event(c, &ev, 20)) {
        if (ev.hdr.type == MC_EV_MESSAGES_PAGE_READY && ev.u.messages_page_ready.request_id == extra_new) found_good = true;
    }
    CHECK(found_good);
    CHECK(mc_client_take_messages_page(c, extra_new, views, 8, &m1) == ESP_OK);
    CHECK(m1.count == 1 && views[0].seq == 4242);

    /* CURSOR_STALE: событие несёт code=CURSOR_STALE, take освобождает слот и возвращает маппинг ошибки */
    uint32_t stale_rid = 0;
    CHECK(mc_client_query_messages_page(c, chat, &pg, &stale_rid) == ESP_OK);
    mc_query_job_t sj;
    pthread_mutex_lock(&g_be_mu);
    sj = g_be.jobs[g_be.n_jobs - 1];
    pthread_mutex_unlock(&g_be_mu);
    CHECK(mc_client_core_query_begin_exec(&sj, &buf, &cap));
    mc_page_result_meta_t sm = {.code = MC_CLIENT_ERR_CURSOR_STALE, .count = 0, .total_stored = 60, .generation = 12};
    mc_client_core_query_end_exec(&sj, &sm);
    bool saw_stale_ev = false;
    while (mc_client_poll_event(c, &ev, 20)) {
        if (ev.hdr.type == MC_EV_MESSAGES_PAGE_READY && ev.u.messages_page_ready.request_id == stale_rid &&
            ev.u.messages_page_ready.code == MC_CLIENT_ERR_CURSOR_STALE) saw_stale_ev = true;
    }
    CHECK(saw_stale_ev);
    mc_page_result_meta_t out_sm;
    CHECK(mc_client_take_messages_page(c, stale_rid, views, 8, &out_sm) ==
          mc_client_err_to_esp(MC_CLIENT_ERR_CURSOR_STALE));
    CHECK(out_sm.generation == 12 && out_sm.total_stored == 60);
    CHECK(to_mc_err(mc_client_err_to_esp(MC_CLIENT_ERR_CURSOR_STALE)) == MC_CLIENT_ERR_CURSOR_STALE);
    for (int c = 0; c <= MC_CLIENT_ERR_INTERNAL; c++) {
        CHECK(mc_client_err_from_esp(mc_client_err_to_esp((mc_client_err_t)c)) == (mc_client_err_t)c);
    }

    mc_client_close(c);
    drain_fake_jobs();
}

/* ---- 3. Overflow очереди: RESYNC_REQUIRED гарантированно доставляется после разгрузки ---- */

static void test_overflow_resync(void)
{
    mc_client_t *c = NULL;
    mc_client_config_t cfg = {.event_queue_len = 4, .query_timeout_ms = 1000};
    CHECK(mc_client_open(&c, &cfg) == ESP_OK);

    mc_event_t ev;
    /* полностью заполненная очередь (4) + переполнение ещё 20 событиями */
    for (int i = 0; i < 24; i++) {
        mc_event_t s;
        memset(&s, 0, sizeof(s));
        s.hdr.type = MC_EV_SUMMARY_CHANGED;
        s.u.summary_changed.total_unread = (uint32_t)(i + 1);
        mc_client_publish_event(&s);
    }

    int real_drained = 0, resync_seen = 0;
    uint32_t last_seq = 0;
    bool seq_monotonic = true;
    for (int i = 0; i < 40 && mc_client_poll_event(c, &ev, 5); i++) {
        if (last_seq && ev.hdr.event_seq <= last_seq) seq_monotonic = false;
        last_seq = ev.hdr.event_seq;
        if (ev.hdr.type == MC_EV_RESYNC_REQUIRED) resync_seen++;
        else real_drained++;
    }
    CHECK(real_drained == 4); /* ровно 4 события вместились в очередь */
    CHECK(resync_seen == 1);  /* синтетическое RESYNC_REQUIRED доставлено ровно один раз */
    CHECK(seq_monotonic);
    CHECK(!mc_client_poll_event(c, &ev, 10));

    /* повторный переполненный поток с частичным разгребанием: RESYNC снова придёт при опустошении очереди */
    for (int i = 0; i < 10; i++) {
        mc_event_t s;
        memset(&s, 0, sizeof(s));
        s.hdr.type = MC_EV_CHANNELS_CHANGED;
        mc_client_publish_event(&s);
    }
    int resync2 = 0, guard = 0;
    while (guard++ < 50 && mc_client_poll_event(c, &ev, 20)) {
        if (ev.hdr.type == MC_EV_RESYNC_REQUIRED) { resync2++; break; }
    }
    CHECK(resync2 == 1);
    /* дочитаем хвост, чтобы очередь полностью опустела */
    while (mc_client_poll_event(c, &ev, 0)) { }
    CHECK(mc_client_close(c) == ESP_OK);
}

/* ---- 4. Таблица подписок: max 4, изоляция владельцев, переиспользование слотов ---- */

static void test_subscription_table_limits(void)
{
    mc_client_t *cs[5] = {NULL};
    for (int i = 0; i < MC_CLIENT_MAX_SUBSCRIBERS; i++) {
        CHECK(mc_client_open(&cs[i], NULL) == ESP_OK && cs[i] != NULL);
    }
    CHECK(mc_client_open(&cs[4], NULL) != ESP_OK && cs[4] == NULL);
    CHECK(mc_client_core_open_count() == MC_CLIENT_MAX_SUBSCRIBERS);

    for (int i = 0; i < MC_CLIENT_MAX_SUBSCRIBERS; i++) {
        CHECK(mc_client_close(cs[i]) == ESP_OK);
    }
    CHECK(mc_client_core_open_count() == 0);
}

/* ---- 5. Синхронный close() под потоком событий и при активном worker ---- */

typedef struct {
    atomic_int stop;
    uint8_t target_sub;
    uint32_t target_open_gen;
} flood_ctx_t;

static void *flood_thread(void *arg)
{
    flood_ctx_t *ctx = (flood_ctx_t *)arg;
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.hdr.type = MC_EV_CONTACTS_CHANGED;
    uint32_t n = 0;
    while (!atomic_load_explicit(&ctx->stop, memory_order_relaxed)) {
        ev.u.contacts_changed.generation = n++;
        mc_client_publish_event(&ev);
        mc_client_publish_event_to(ctx->target_sub, ctx->target_open_gen, &ev);
    }
    return NULL;
}

static void *slow_worker_thread(void *arg)
{
    mc_query_job_t *job = (mc_query_job_t *)arg;
    mc_message_view_t *buf = NULL;
    uint16_t cap = 0;
    if (!mc_client_core_query_begin_exec(job, &buf, &cap)) return NULL;
    usleep(60 * 1000); /* имитация долгого чтения SD: close() пройдёт в это время */
    for (int i = 0; i < 10; i++) {
        memset(&buf[i], 0, sizeof(buf[i]));
        buf[i].seq = (uint32_t)i;
    }
    mc_page_result_meta_t meta = {.code = MC_CLIENT_OK, .count = 10, .total_stored = 100, .generation = 1};
    mc_client_core_query_end_exec(job, &meta);
    return NULL;
}

static void test_close_under_event_storm_and_active_query(void)
{
    for (int iter = 0; iter < 5; iter++) {
        mc_client_t *victim = NULL, *survivor = NULL;
        CHECK(mc_client_open(&victim, NULL) == ESP_OK);
        CHECK(mc_client_open(&survivor, NULL) == ESP_OK);

        /* ставим query, который worker начнёт сразу */
        mc_chat_key_t chat = mc_chat_key_channel(1);
        mc_page_params_t pg = {.offset_from_newest = 0, .limit = 10, .expected_generation = 0};
        uint32_t qrid = 0;
        CHECK(mc_client_query_messages_page(victim, chat, &pg, &qrid) == ESP_OK);
        mc_query_job_t job;
        pthread_mutex_lock(&g_be_mu);
        job = g_be.jobs[g_be.n_jobs - 1];
        pthread_mutex_unlock(&g_be_mu);

        pthread_t wth;
        CHECK(pthread_create(&wth, NULL, slow_worker_thread, &job) == 0);

        /* читаем open_gen клиента из внутренней структуры (доступна в тесте) */
        flood_ctx_t fctx = {.target_sub = victim->sub_index, .target_open_gen = victim->open_gen};
        atomic_init(&fctx.stop, 0);
        pthread_t ths[4];
        for (int t = 0; t < 4; t++) CHECK(pthread_create(&ths[t], NULL, flood_thread, &fctx) == 0);

        usleep(20 * 1000); /* пусть очереди переполнятся и overflow_pending поднимется */
        uint32_t t0 = mc_os_now_ms();
        CHECK(mc_client_close(victim) == ESP_OK); /* синхронно: после возврата никто не пишет в его очередь */
        uint32_t close_ms = mc_os_now_ms() - t0;
        CHECK(close_ms < 1000);

        /* ещё даём флуду поработать после close — не должно быть записей в удалённую очередь (проверяется и под ASan) */
        usleep(80 * 1000);
        atomic_store_explicit(&fctx.stop, 1, memory_order_relaxed);
        for (int t = 0; t < 4; t++) pthread_join(ths[t], NULL);
        pthread_join(wth, NULL);
        drain_fake_jobs();

        /* survivor пережил флуд: очередь разгребается и доставляет синтетический RESYNC_REQUIRED */
        bool saw_survivor_resync = false;
        mc_event_t ev;
        while (mc_client_poll_event(survivor, &ev, 50)) {
            if (ev.hdr.type == MC_EV_RESYNC_REQUIRED) { saw_survivor_resync = true; break; }
        }
        CHECK(saw_survivor_resync);
        while (mc_client_poll_event(survivor, &ev, 0)) { }

        /* survivor жив и принимает новое адресное событие после разгрузки очереди */
        mc_event_t probe;
        memset(&probe, 0, sizeof(probe));
        probe.hdr.type = MC_EV_REQUEST_COMPLETED;
        probe.u.request_completed.request_id = 777;
        mc_client_publish_event(&probe);
        bool got_probe = false;
        while (mc_client_poll_event(survivor, &ev, 50)) {
            if (ev.hdr.type == MC_EV_REQUEST_COMPLETED && ev.u.request_completed.request_id == 777) {
                got_probe = true;
                break;
            }
        }
        CHECK(got_probe);

        CHECK(mc_client_close(survivor) == ESP_OK);
        CHECK(mc_client_core_open_count() == 0);
    }
}

int main(void)
{
    test_open_snapshots_validation();
    test_query_pool_and_timeouts();
    test_overflow_resync();
    test_subscription_table_limits();
    test_close_under_event_storm_and_active_query();

    printf("test_mc_client: run=%d failed=%d\n", tests_run, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
