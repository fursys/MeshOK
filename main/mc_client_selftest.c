#include "sdkconfig.h"

#if CONFIG_MESHOK_MC_TEST_FAULTS

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include "mbedtls/private/sha256.h"
#include "meshcore_client.h"
#include "mc_client_backend.h"
#include "meshcore_storage.h"
#include "meshcore_manager.h"
#include "mc_client_service.h"

static const char *TAG = "mc_cs2";

static bool cs2_dm_sent_or_delivered(uint8_t st)
{
    return (st == MC_MSG_STATUS_SENT || st == MC_MSG_STATUS_DELIVERED);
}
static unsigned s_cpass = 0, s_cfail = 0;

static void report_c(const char *name, bool ok)
{
    if (ok) {
        s_cpass++;
        ESP_LOGW(TAG, "CS2 %-36s PASS", name);
    } else {
        s_cfail++;
        ESP_LOGE(TAG, "CS2 %-36s FAIL", name);
    }
}

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static bool wait_ev_req(mc_client_t *c, uint32_t req_id, uint16_t type, uint32_t timeout_ms,
                        mc_event_t *out_ev)
{
    uint32_t t0 = now_ms();
    mc_event_t ev;
    while ((uint32_t)(now_ms() - t0) < timeout_ms) {
        if (mc_client_poll_event(c, &ev, 100)) {
            if (ev.hdr.type == type) {
                uint32_t got_req = 0;
                if (type == MC_EV_REQUEST_COMPLETED) got_req = ev.u.request_completed.request_id;
                else if (type == MC_EV_MESSAGES_PAGE_READY) got_req = ev.u.messages_page_ready.request_id;
                if (got_req == req_id) {
                    if (out_ev) *out_ev = ev;
                    return true;
                }
            }
        }
    }
    return false;
}

static void drain_client(mc_client_t *c)
{
    mc_event_t ev;
    while (mc_client_poll_event(c, &ev, 0)) { }
}

static int find_contact_by_name_prefix(mc_contact_t *arr, int n, const char *name)
{
    for (int i = 0; i < n; i++) {
        if (strcmp(arr[i].name, name) == 0) return i;
    }
    return -1;
}

static int find_channel_by_name_part(mc_channel_t *arr, int n, const char *part)
{
    for (int i = 0; i < n; i++) {
        if (strstr(arr[i].name, part)) return i;
    }
    return -1;
}

typedef struct {
    volatile bool stop;
    int published;
} flood_arg_t;

static void flood_task(void *arg)
{
    flood_arg_t *fa = (flood_arg_t *)arg;
    mc_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.hdr.type = MC_EV_CONTACTS_CHANGED;
    while (!fa->stop) {
        for (int i = 0; i < 8; i++) {
            ev.u.contacts_changed.generation = (uint32_t)(++fa->published);
            mc_client_publish_event(&ev);
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    vTaskDelete(NULL);
}

void mc_client_run_smoke_tests(unsigned *pass_inout, unsigned *fail_inout)
{
    s_cpass = 0;
    s_cfail = 0;

    mc_client_t *c = NULL, *c2 = NULL;
    mc_client_config_t cfg = {.event_queue_len = 64, .query_timeout_ms = 15000};
    report_c("S01_open_client", mc_client_open(&c, &cfg) == ESP_OK && c != NULL);
    if (!c) {
        *pass_inout += s_cpass; *fail_inout += s_cfail;
        return;
    }

    mc_contact_t *contacts = (mc_contact_t *)heap_caps_calloc(MC_STORE_MAX_CONTACTS, sizeof(mc_contact_t),
                                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    mc_channel_t *channels = (mc_channel_t *)heap_caps_calloc(MC_STORE_MAX_CHANNELS, sizeof(mc_channel_t),
                                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    mc_contact_view_t *cviews = (mc_contact_view_t *)heap_caps_calloc(MC_STORE_MAX_CONTACTS, sizeof(mc_contact_view_t),
                                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!contacts || !channels || !cviews) {
        report_c("S01_alloc_scratch", false);
        goto cleanup;
    }

    /* 1. Снимки */
    mc_identity_view_t idv;
    mc_identity_t id_storage;
    memset(&id_storage, 0, sizeof(id_storage));
    bool ok_id = (mc_client_get_identity(c, &idv) == ESP_OK) &&
                 meshcore_storage_snapshot_identity(&id_storage) &&
                 strcmp(idv.name, id_storage.name) == 0 &&
                 memcmp(idv.pub_key, id_storage.pub_key, 32) == 0 &&
                 memcmp(idv.pub_key_prefix, id_storage.pub_key, 6) == 0 &&
                 idv.identity_hash == id_storage.pub_key[0] &&
                 idv.pub_key_prefix[0] != 0;
    report_c("S02_identity_view_no_prv", ok_id);

    mc_settings_view_t setv;
    bool ok_set = (mc_client_get_settings(c, &setv) == ESP_OK) &&
                  setv.hash_size == meshcore_storage_get_hash_size() &&
                  setv.hash_size >= 1 && setv.hash_size <= 3 &&
                  setv.auto_add_mode == meshcore_storage_get_auto_add_mode() &&
                  (setv.promisc != 0) == meshcore_get_promisc();
    report_c("S03_settings_view", ok_set);

    mc_status_view_t stv;
    bool ok_st = (mc_client_get_status(c, &stv) == ESP_OK) && stv.sd_mounted && stv.storage_ready &&
                 stv.lp_initialized && stv.unix_time > 0;
    report_c("S04_status_view", ok_st);

    mc_summary_view_t sumv;
    uint8_t u8_total_ch = 0;
    meshcore_storage_snapshot_channels(NULL, 0, &u8_total_ch);
    bool ok_sum = (mc_client_get_summary(c, &sumv) == ESP_OK) &&
                  sumv.contact_count == (uint16_t)meshcore_storage_get_contact_count() &&
                  sumv.channel_count == u8_total_ch &&
                  sumv.total_unread == (uint32_t)meshcore_storage_total_unread();
    report_c("S05_summary_view", ok_sum);

    uint16_t c_total = 0;
    uint32_t cgen = 0;
    int n_contacts = meshcore_storage_snapshot_contacts(contacts, MC_STORE_MAX_CONTACTS, &c_total, &cgen, 2000);
    uint16_t out_total = 0;
    uint32_t out_cgen = 0;
    esp_err_t e_gc = mc_client_get_contacts(c, NULL, cviews, MC_STORE_MAX_CONTACTS, &out_total, &out_cgen);
    bool ok_contacts = (e_gc == ESP_OK) && out_total == (uint16_t)n_contacts && out_cgen != 0 && cviews != NULL;
    if (ok_contacts) {
        for (int i = 0; i < (int)out_total; i++) {
            bool found = false;
            for (int j = 0; j < n_contacts; j++) {
                if (memcmp(cviews[i].id.pub_key, contacts[j].pub_key, 32) == 0) { found = true; break; }
            }
            if (!found) { ok_contacts = false; break; }
        }
    }
    report_c("S06_contacts_snapshot_copies", ok_contacts);

    mc_contact_filter_t ffav;
    memset(&ffav, 0, sizeof(ffav));
    ffav.only_favorites = 1;
    uint16_t fav_total = 0;
    bool ok_fav = (mc_client_get_contacts(c, &ffav, cviews, MC_STORE_MAX_CONTACTS, &fav_total, NULL) == ESP_OK);
    if (ok_fav) {
        for (int i = 0; i < fav_total; i++) if (!cviews[i].favorite) ok_fav = false;
    }
    report_c("S07_contacts_filter_favorites", ok_fav);

    mc_channel_view_t chviews[MC_STORE_MAX_CHANNELS];
    uint8_t u8_ch_cnt = 0;
    bool ok_chs = (mc_client_get_channels(c, chviews, MC_STORE_MAX_CHANNELS, &u8_ch_cnt) == ESP_OK);
    if (ok_chs) {
        uint8_t expect_cnt = 0;
        meshcore_storage_snapshot_channels(channels, MC_STORE_MAX_CHANNELS, &expect_cnt);
        if (u8_ch_cnt != expect_cnt) ok_chs = false;
        for (int i = 0; ok_chs && i < (int)u8_ch_cnt; i++) {
            mc_channel_t chtmp;
            if (!meshcore_storage_find_channel_by_slot(chviews[i].slot, &chtmp, NULL)) ok_chs = false;
            else if (chtmp.hash != chviews[i].hash || strcmp(chtmp.name, chviews[i].name) != 0) ok_chs = false;
        }
    }
    report_c("S08_channels_by_stable_slot", ok_chs);

    char reg_out[MC_CLIENT_MAX_KNOWN_REGIONS][MC_CLIENT_REGION_SIZE];
    uint8_t reg_cnt = 0;
    bool ok_reg = (mc_client_get_regions(c, reg_out, MC_CLIENT_MAX_KNOWN_REGIONS, &reg_cnt) == ESP_OK) &&
                  reg_cnt == (uint8_t)meshcore_storage_get_region_count();
    report_c("S09_regions_snapshot", ok_reg);

    bool lookup_ok = false;
    for (int i = 0; i < n_contacts && !lookup_ok; i++) {
        int pref_matches = 0;
        for (int j = 0; j < n_contacts; j++) {
            if (memcmp(contacts[i].pub_key_prefix, contacts[j].pub_key_prefix, 6) == 0) pref_matches++;
        }
        if (pref_matches != 1) continue;
        char nm[MC_CLIENT_MAX_NAME];
        bool amb = true;
        esp_err_t le = mc_client_lookup_name_by_prefix(c, contacts[i].pub_key_prefix, nm, sizeof(nm), &amb);
        lookup_ok = (le == ESP_OK && amb == false && strcmp(nm, contacts[i].name) == 0);
    }
    uint8_t absent_pfx[6] = {0xFE, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    bool absent_present = false;
    for (int i = 0; i < n_contacts; i++) {
        if (memcmp(contacts[i].pub_key_prefix, absent_pfx, 6) == 0) { absent_present = true; break; }
    }
    if (!absent_present) {
        char nm[32]; bool amb = true;
        if (mc_client_lookup_name_by_prefix(c, absent_pfx, nm, sizeof(nm), &amb) != ESP_ERR_NOT_FOUND) lookup_ok = false;
    }
    report_c("S10_lookup_name_by_prefix6", lookup_ok);

    /* 2. Пагинация offset_from_newest, хронологический порядок, CURSOR_STALE, неблокирующий submit.
     * Чат выбираем по фактически читаемому числу записей в файле (не только RAM total_msgs). */
    mc_chat_key_t pchat;
    bool have_page_chat = false;
    uint32_t pchat_file_total = 0;
    mc_message_t probe_m;
    for (int i = 0; i < n_contacts; i++) {
        uint32_t tot_f = 0;
        int rn = meshcore_storage_query_chat_page(true, contacts[i].pub_key, 0, &probe_m, 1, 0, &tot_f, 10000);
        if (rn >= 0 && tot_f >= 12) {
            pchat = mc_chat_key_dm(contacts[i].pub_key);
            pchat_file_total = tot_f;
            have_page_chat = true;
            break;
        }
    }
    if (!have_page_chat) {
        uint8_t ccnt = 0;
        meshcore_storage_snapshot_channels(channels, MC_STORE_MAX_CHANNELS, &ccnt);
        for (int i = 0; i < ccnt; i++) {
            uint32_t tot_f = 0;
            int rn = meshcore_storage_query_chat_page(false, NULL, channels[i].index, &probe_m, 1, 0, &tot_f, 10000);
            if (rn >= 0 && tot_f >= 12) {
                pchat = mc_chat_key_channel(channels[i].index);
                pchat_file_total = tot_f;
                have_page_chat = true;
                break;
            }
        }
    }

    bool ok_pg = false, ok_order = false, ok_cursor = false;
    mc_message_view_t *pg_heap = (mc_message_view_t *)heap_caps_calloc(20, sizeof(mc_message_view_t),
                                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    mc_message_t *ref_msgs = (mc_message_t *)heap_caps_calloc(10, sizeof(mc_message_t),
                                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (have_page_chat && pg_heap && ref_msgs) {
        mc_message_view_t *pg0 = pg_heap;
        mc_message_view_t *pg1 = pg_heap + 10;
        mc_page_result_meta_t m0 = {0}, m1 = {0};
        mc_page_params_t p0 = {.offset_from_newest = 0, .limit = 5, .expected_generation = 0};
        uint32_t r0 = 0, t_sub0 = now_ms();
        esp_err_t eq0 = mc_client_query_messages_page(c, pchat, &p0, &r0);
        uint32_t sub_ms = now_ms() - t_sub0;
        mc_event_t ev0;
        memset(&ev0, 0, sizeof(ev0));
        bool ev_ok0 = (eq0 == ESP_OK) && wait_ev_req(c, r0, MC_EV_MESSAGES_PAGE_READY, 15000, &ev0);
        esp_err_t tk0 = ev_ok0 ? mc_client_take_messages_page(c, r0, pg0, 5, &m0) : ESP_FAIL;
        ok_pg = (eq0 == ESP_OK) && (sub_ms < 50) && ev_ok0 && tk0 == ESP_OK &&
                m0.code == MC_CLIENT_OK && m0.count == 5 && m0.total_stored >= 5 && m0.generation != 0;

        /* Эталонный срез напрямую через storage reader (offset от начала файла) */
        int ref_ok0 = -1;
        if (ok_pg) {
            int skip0 = (m0.total_stored > 5u) ? (int)(m0.total_stored - 5u) : 0;
            if (pchat.kind == MC_CHAT_DM) {
                mc_contact_t ctmp;
                int pos_idx = -1;
                if (meshcore_storage_find_contact_by_key(pchat.u.contact.pub_key, &ctmp, &pos_idx)) {
                    ref_ok0 = meshcore_storage_load_contact_msgs_with_offset(pos_idx, ref_msgs, 5, skip0);
                }
            } else {
                ref_ok0 = meshcore_storage_load_channel_msgs_with_offset(pchat.u.channel_slot, ref_msgs, 5, skip0);
            }
            ok_order = (ref_ok0 == 5);
            for (int i = 0; ok_order && i < 5; i++) {
                if (pg0[i].seq != ref_msgs[i].msg_index + 1u ||
                    pg0[i].timestamp != ref_msgs[i].timestamp ||
                    strcmp(pg0[i].text, ref_msgs[i].text) != 0) ok_order = false;
            }
            ok_order = ok_order && mc_chat_key_equal(&pg0[0].chat_key, &pchat);
        }

        mc_page_params_t p1 = {.offset_from_newest = 5, .limit = 5, .expected_generation = m0.generation};
        uint32_t r1 = 0;
        mc_event_t ev1;
        bool ok_p1 = (mc_client_query_messages_page(c, pchat, &p1, &r1) == ESP_OK &&
                      wait_ev_req(c, r1, MC_EV_MESSAGES_PAGE_READY, 15000, &ev1) &&
                      mc_client_take_messages_page(c, r1, pg1, 5, &m1) == ESP_OK && m1.count == 5);
        int ref_ok1 = -1;
        if (ok_p1) {
            int skip1 = (m1.total_stored > 10u) ? (int)(m1.total_stored - 10u) : 0;
            if (pchat.kind == MC_CHAT_DM) {
                mc_contact_t ctmp;
                int pos_idx = -1;
                if (meshcore_storage_find_contact_by_key(pchat.u.contact.pub_key, &ctmp, &pos_idx)) {
                    ref_ok1 = meshcore_storage_load_contact_msgs_with_offset(pos_idx, ref_msgs + 5, 5, skip1);
                }
            } else {
                ref_ok1 = meshcore_storage_load_channel_msgs_with_offset(pchat.u.channel_slot, ref_msgs + 5, 5, skip1);
            }
            bool ord1 = (ref_ok1 == 5);
            for (int i = 0; ord1 && i < 5; i++) {
                if (pg1[i].seq != ref_msgs[5 + i].msg_index + 1u ||
                    pg1[i].timestamp != ref_msgs[5 + i].timestamp ||
                    strcmp(pg1[i].text, ref_msgs[5 + i].text) != 0) ord1 = false;
            }
            ok_order = ok_order && ord1;
        } else ok_order = false;

        ESP_LOGW(TAG, "CS2 S11 detail: tot_f=%lu sub_ms=%lu eq0=%d ev_ok0=%d ev0_code=%d tk0=%d m0_code=%d m0_cnt=%u m0_tot=%lu ref0=%d ref1=%d ok_p1=%d ord=%d",
                 (unsigned long)pchat_file_total, (unsigned long)sub_ms, (int)eq0, (int)ev_ok0,
                 (int)ev0.u.messages_page_ready.code, (int)tk0, (int)m0.code, (unsigned)m0.count,
                 (unsigned long)m0.total_stored, ref_ok0, ref_ok1, (int)ok_p1, (int)ok_order);

        /* expected_generation с чужим значением -> CURSOR_STALE без изменения файлов */
        mc_page_params_t pst = {.offset_from_newest = 0, .limit = 5, .expected_generation = m0.generation + 999u};
        uint32_t rst = 0;
        mc_event_t evst;
        if (mc_client_query_messages_page(c, pchat, &pst, &rst) == ESP_OK &&
            wait_ev_req(c, rst, MC_EV_MESSAGES_PAGE_READY, 15000, &evst)) {
            ok_cursor = (evst.u.messages_page_ready.code == MC_CLIENT_ERR_CURSOR_STALE) &&
                        evst.u.messages_page_ready.generation != pst.expected_generation;
            mc_page_result_meta_t mst;
            esp_err_t tks = mc_client_take_messages_page(c, rst, pg1, 5, &mst);
            ok_cursor = ok_cursor && (tks != ESP_OK) && mst.generation == evst.u.messages_page_ready.generation;
        }
    }
    if (pg_heap) heap_caps_free(pg_heap);
    if (ref_msgs) heap_caps_free(ref_msgs);
    report_c("S11_pagination_nonblock_chrono", ok_pg && ok_order);
    report_c("S12_cursor_stale_on_gen_mismatch", ok_cursor);

    /* 3. Небольшие обратимые мутации с RequestCompleted и внутренними side effects в LP */
    uint32_t rq = 0;
    mc_event_t rce;
    bool name_ok = false;
    if (mc_client_set_identity_name(c, idv.name, &rq) == ESP_OK &&
        wait_ev_req(c, rq, MC_EV_REQUEST_COMPLETED, 10000, &rce)) {
        name_ok = (rce.u.request_completed.code == MC_CLIENT_OK);
    }
    report_c("S13_set_identity_name_same", name_ok);

    uint32_t rh = 0;
    bool hash_ok = (mc_client_set_hash_size(c, setv.hash_size, &rh) == ESP_OK &&
                    wait_ev_req(c, rh, MC_EV_REQUEST_COMPLETED, 10000, &rce) &&
                    rce.u.request_completed.code == MC_CLIENT_OK &&
                    meshcore_storage_get_hash_size() == setv.hash_size);
    report_c("S14_set_hash_size_side_effect_lp", hash_ok);

    bool reg_rt_ok = false;
    uint32_t rar = 0, rrr = 0;
    if (mc_client_add_region(c, "smkregtest", &rar) == ESP_OK &&
        wait_ev_req(c, rar, MC_EV_REQUEST_COMPLETED, 10000, &rce) && rce.u.request_completed.code == MC_CLIENT_OK) {
        char regs2[MC_CLIENT_MAX_KNOWN_REGIONS][MC_CLIENT_REGION_SIZE];
        uint8_t cnt2 = 0;
        mc_client_get_regions(c, regs2, MC_CLIENT_MAX_KNOWN_REGIONS, &cnt2);
        bool found_added = false;
        for (int i = 0; i < cnt2; i++) if (strcmp(regs2[i], "smkregtest") == 0) found_added = true;
        bool rem_ok = false;
        if (mc_client_remove_region(c, "smkregtest", &rrr) == ESP_OK &&
            wait_ev_req(c, rrr, MC_EV_REQUEST_COMPLETED, 10000, &rce) && rce.u.request_completed.code == MC_CLIENT_OK) {
            uint8_t cnt3 = 0;
            mc_client_get_regions(c, regs2, MC_CLIENT_MAX_KNOWN_REGIONS, &cnt3);
            bool still = false;
            for (int i = 0; i < cnt3; i++) if (strcmp(regs2[i], "smkregtest") == 0) still = true;
            rem_ok = !still;
        }
        reg_rt_ok = found_added && rem_ok;
    }
    report_c("S15_region_add_remove_roundtrip", reg_rt_ok);

    /* Channel upsert AUTO: проверяем, что хеш канала попадает в LP без вызова sync_channel_hashes из UI */
    uint8_t test_psk[16];
    for (int i = 0; i < 16; i++) test_psk[i] = (uint8_t)(0xA0 ^ (i * 37));
    uint8_t test_hash = 0;
    {
        uint8_t sha[32];
        mbedtls_sha256(test_psk, 16, sha, 0);
        test_hash = sha[0];
    }
    uint32_t rup = 0;
    bool up_ok = false;
    uint8_t auto_slot = 0xFF;
    if (mc_client_upsert_channel(c, MC_CHANNEL_SLOT_AUTO, "smk_ch", test_psk, 16, &rup) == ESP_OK &&
        wait_ev_req(c, rup, MC_EV_REQUEST_COMPLETED, 15000, &rce)) {
        auto_slot = rce.u.request_completed.slot;
        up_ok = (rce.u.request_completed.code == MC_CLIENT_OK) && rce.u.request_completed.has_slot &&
                auto_slot != MC_CHANNEL_SLOT_AUTO;
        meshcore_shared_t *sh = meshcore_get_shared();
        if (up_ok && sh) {
            bool in_lp = false;
            for (int i = 0; i < sh->num_channels && i < 8; i++) {
                if (sh->channel_hashes[i] == test_hash) in_lp = true;
            }
            up_ok = in_lp;
        } else up_ok = false;
    }
    bool ch_clean = false;
    uint32_t rrmc = 0;
    if (up_ok && mc_client_remove_channel(c, auto_slot, &rrmc) == ESP_OK &&
        wait_ev_req(c, rrmc, MC_EV_REQUEST_COMPLETED, 15000, &rce) && rce.u.request_completed.code == MC_CLIENT_OK) {
        meshcore_shared_t *sh = meshcore_get_shared();
        bool in_lp = false;
        if (sh) {
            for (int i = 0; i < sh->num_channels && i < 8; i++) {
                if (sh->channel_hashes[i] == test_hash) in_lp = true;
            }
        }
        mc_channel_t chk;
        ch_clean = !in_lp && !meshcore_storage_find_channel_by_slot(auto_slot, &chk, NULL);
    }
    report_c("S16_upsert_auto_lp_hash_and_rm", up_ok && ch_clean);

    /* 4. Отправка реальных PM / канала / ADVERT через client API — события по завершении worker'а */
    int lt_idx = find_contact_by_name_prefix(contacts, n_contacts, "LarsonTest");
    bool tx_pm_ok = false;
    if (lt_idx >= 0) {
        drain_client(c);
        uint32_t spm = 0;
        mc_contact_id_t to;
        memcpy(to.pub_key, contacts[lt_idx].pub_key, 32);
        const char *pm_txt = "S2 client PM";
        if (mc_client_send_contact_message(c, to, pm_txt, &spm) == ESP_OK && spm != 0) {
            uint32_t t0 = now_ms();
            bool got_stored = false, got_sent = false, got_comp = false;
            uint32_t ev_seq = 0;
            while (now_ms() - t0 < 25000 && !(got_stored && got_sent && got_comp)) {
                mc_event_t ev;
                if (!mc_client_poll_event(c, &ev, 200)) continue;
                if (ev.hdr.type == MC_EV_MESSAGE_STORED && ev.u.message_stored.request_id == spm) {
                    got_stored = (ev.u.message_stored.seq > 0);
                    ev_seq = ev.u.message_stored.seq;
                } else if (ev.hdr.type == MC_EV_MESSAGE_STATUS_CHANGED && ev.u.message_status.request_id == spm) {
                    got_sent = cs2_dm_sent_or_delivered(ev.u.message_status.status);
                } else if (ev.hdr.type == MC_EV_REQUEST_COMPLETED && ev.u.request_completed.request_id == spm) {
                    got_comp = (ev.u.request_completed.code == MC_CLIENT_OK);
                }
            }
            /* проверяем запись на SD с нужным seq и текстом */
            mc_message_t mone;
            uint32_t tot = 0;
            bool sd_match = false;
            int nread = meshcore_storage_query_chat_page(true, to.pub_key, 0, &mone, 1, 0, &tot, 10000);
            if (nread == 1 && mone.msg_index + 1u == ev_seq && strcmp(mone.text, pm_txt) == 0 &&
                cs2_dm_sent_or_delivered(mone.status)) sd_match = true;
            tx_pm_ok = got_stored && got_sent && got_comp && sd_match;
            ESP_LOGW(TAG, "CS2 TX PM detail: stored=%d sent=%d comp=%d sd_match=%d seq=%lu",
                     (int)got_stored, (int)got_sent, (int)got_comp, (int)sd_match, (unsigned long)ev_seq);
        }
    }
    report_c("S17_client_send_dm_reqid_sentsd", tx_pm_ok);

    uint8_t fur_slot = 0xFF;
    {
        uint8_t ccnt = 0;
        meshcore_storage_snapshot_channels(channels, MC_STORE_MAX_CHANNELS, &ccnt);
        int fi = find_channel_by_name_part(channels, ccnt, "furtest");
        if (fi >= 0) fur_slot = channels[fi].index;
    }
    bool tx_ch_ok = false;
    if (fur_slot != 0xFF) {
        drain_client(c);
        uint32_t sch = 0;
        if (mc_client_send_channel_message(c, fur_slot, "S2 client #furtest", &sch) == ESP_OK && sch != 0) {
            uint32_t t0 = now_ms();
            bool got_stored = false, got_sent = false, got_comp = false;
            uint32_t ev_seq = 0;
            while (now_ms() - t0 < 25000 && !(got_stored && got_sent && got_comp)) {
                mc_event_t ev;
                if (!mc_client_poll_event(c, &ev, 200)) continue;
                if (ev.hdr.type == MC_EV_MESSAGE_STORED && ev.u.message_stored.request_id == sch) {
                    got_stored = (ev.u.message_stored.chat_key.kind == MC_CHAT_CHANNEL &&
                                  ev.u.message_stored.chat_key.u.channel_slot == fur_slot &&
                                  ev.u.message_stored.seq > 0);
                    ev_seq = ev.u.message_stored.seq;
                } else if (ev.hdr.type == MC_EV_MESSAGE_STATUS_CHANGED && ev.u.message_status.request_id == sch) {
                    got_sent = (ev.u.message_status.status == MC_MSG_STATUS_SENT);
                } else if (ev.hdr.type == MC_EV_REQUEST_COMPLETED && ev.u.request_completed.request_id == sch) {
                    got_comp = (ev.u.request_completed.code == MC_CLIENT_OK);
                }
            }
            mc_message_t mone;
            uint32_t tot = 0;
            bool sd_match = false;
            int nread = meshcore_storage_query_chat_page(false, NULL, fur_slot, &mone, 1, 0, &tot, 10000);
            if (nread == 1 && mone.msg_index + 1u == ev_seq && strcmp(mone.text, "S2 client #furtest") == 0 &&
                mone.status == MC_MSG_STATUS_SENT) sd_match = true;
            tx_ch_ok = got_stored && got_sent && got_comp && sd_match;
            ESP_LOGW(TAG, "CS2 TX CH detail: stored=%d sent=%d comp=%d sd_match=%d slot=%u",
                     (int)got_stored, (int)got_sent, (int)got_comp, (int)sd_match, (unsigned)fur_slot);
        }
    }
    report_c("S18_client_send_channel_furtest", tx_ch_ok);

    drain_client(c);
    uint32_t sadv = 0;
    bool tx_adv_ok = (mc_client_send_advert(c, &sadv) == ESP_OK && sadv != 0 &&
                      wait_ev_req(c, sadv, MC_EV_REQUEST_COMPLETED, 20000, &rce) &&
                      rce.u.request_completed.code == MC_CLIENT_OK);
    report_c("S19_client_send_advert_comp", tx_adv_ok);

    /* 5. Входящие пакеты в эфире -> очередь клиента (два подписчика: fanout) */
    bool open2 = (mc_client_open(&c2, &cfg) == ESP_OK && c2 != NULL);
    drain_client(c);
    if (c2) drain_client(c2);
    ESP_LOGW(TAG, "CLIENT_SMOKE_RX_ARMED pm_target=LarsonTest ch_slot=%u fur_expected=%d",
             (unsigned)fur_slot, (fur_slot != 0xFF) ? 1 : 0);

    bool rx_dm_ev = false, rx_ch_ev = (fur_slot == 0xFF), fanout_c2 = false;
    uint32_t t0_rx = now_ms();
    while (now_ms() - t0_rx < 60000 && !(rx_dm_ev && rx_ch_ev && fanout_c2)) {
        mc_event_t ev;
        if (mc_client_poll_event(c, &ev, 200)) {
            if (ev.hdr.type == MC_EV_MESSAGE_STORED) {
                if (ev.u.message_stored.chat_key.kind == MC_CHAT_DM && lt_idx >= 0 &&
                    memcmp(ev.u.message_stored.chat_key.u.contact.pub_key, contacts[lt_idx].pub_key, 32) == 0) {
                    rx_dm_ev = true;
                }
                if (ev.u.message_stored.chat_key.kind == MC_CHAT_CHANNEL &&
                    ev.u.message_stored.chat_key.u.channel_slot == fur_slot) {
                    rx_ch_ev = true;
                }
            }
        }
        if (c2 && !fanout_c2) {
            mc_event_t ev2;
            if (mc_client_poll_event(c2, &ev2, 0) && ev2.hdr.type == MC_EV_MESSAGE_STORED) {
                fanout_c2 = true;
            }
        }
    }
    report_c("S20_incoming_dm_event_queue", rx_dm_ev);
    report_c("S21_incoming_furtest_event_queue", rx_ch_ev);
    report_c("S22_fanout_two_subscribers", fanout_c2);

    /* 6. Синхронный mc_client_close() при непрерывном потоке событий и параллельном query на c2 */
    flood_arg_t fa;
    fa.stop = false;
    fa.published = 0;
    TaskHandle_t ft = NULL;
    xTaskCreate(flood_task, "cs2_flood", 4096, &fa, 3, &ft);
    vTaskDelay(pdMS_TO_TICKS(50));
    uint32_t tc0 = now_ms();
    esp_err_t ec_close = mc_client_close(c);
    uint32_t c_close_ms = now_ms() - tc0;
    c = NULL;
    vTaskDelay(pdMS_TO_TICKS(100)); /* поток продолжается уже после close */
    fa.stop = true;
    vTaskDelay(pdMS_TO_TICKS(100));
    (void)ft;
    report_c("S23_sync_close_under_event_storm", ec_close == ESP_OK && c_close_ms < 2000);

    bool survivor_ok = false;
    if (c2) {
        uint32_t ra = 0;
        if (mc_client_send_advert(c2, &ra) == ESP_OK && ra != 0 &&
            wait_ev_req(c2, ra, MC_EV_REQUEST_COMPLETED, 20000, &rce)) {
            survivor_ok = true;
        }
        mc_client_close(c2);
        c2 = NULL;
    }
    report_c("S24_survivor_after_close_works", survivor_ok);

    uint32_t hwm_bytes = mc_client_service_worker_hwm_bytes();
    ESP_LOGW(TAG, "CS2_WORKER_STACK_HWM free_bytes=%lu of total=8192 B (peak_used=%lu B)",
             (unsigned long)hwm_bytes, (unsigned long)(8192u - (hwm_bytes > 8192u ? 0u : hwm_bytes)));
    report_c("S25_worker_stack_margin", hwm_bytes >= 1536);

cleanup:
    if (c2) mc_client_close(c2);
    if (c) mc_client_close(c);
    if (contacts) heap_caps_free(contacts);
    if (channels) heap_caps_free(channels);
    if (cviews) heap_caps_free(cviews);

    ESP_LOGW(TAG, "CS2_SUMMARY pass=%u fail=%u", s_cpass, s_cfail);
    *pass_inout += s_cpass;
    *fail_inout += s_cfail;
}

#endif /* CONFIG_MESHOK_MC_TEST_FAULTS */
