#include "sdkconfig.h"

#if CONFIG_MESHOK_MC_TEST_FAULTS

#include <stdio.h>
#include <string.h>
#include <functional>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "nvs_flash.h"
#include "nvs.h"

#include "esp_brookesia.hpp"
#include "meshcore/MeshCoreApp.hpp"

#include "meshcore_client.h"
#include "mc_client_core.h"
#include "mc_client_backend.h"
#include "mc_client_service.h"
#include "meshcore_storage.h"
#include "meshcore_manager.h"
#include "meshcore_shared.h"

static MeshCoreApp *g_app = nullptr;
static ESP_Brookesia_Phone *g_phone = nullptr;
static volatile bool s_s12_done = false;
static unsigned s_pass = 0, s_fail = 0;
static int g_base_subs = 0;
static mc_message_t *g_msg_scratch = nullptr; /* PSRAM 64 записи — только координатор task */

struct LvCallCtx {
    SemaphoreHandle_t sem = nullptr;
    std::function<void()> fn;
};
static LvCallCtx s_lc;
static const char *TAG = "mc_ui3";

static void lv_call_trampoline(void *p)
{
    LvCallCtx *c = static_cast<LvCallCtx *>(p);
    std::function<void()> f = std::move(c->fn);
    if (f) f();
    xSemaphoreGive(c->sem);
}

class MeshCoreUiSelfTest {
public:
    static int countBubblesForSeq(lv_obj_t *container, uint32_t target_seq)
    {
        if (!container || target_seq == 0) return 0;
        int n = 0;
        uint32_t cc = lv_obj_get_child_cnt(container);
        for (uint32_t i = 0; i < cc; i++) {
            lv_obj_t *c = lv_obj_get_child(container, (int32_t)i);
            if ((intptr_t)lv_obj_get_user_data(c) == (intptr_t)target_seq) n++;
        }
        return n;
    }

    static int countTextExact(lv_obj_t *root, const char *txt)
    {
        if (!root || !txt) return 0;
        int n = 0;
        if (lv_obj_check_type(root, &lv_label_class)) {
            const char *t = lv_label_get_text(root);
            if (t && strcmp(t, txt) == 0) n++;
        }
        uint32_t cnt = lv_obj_get_child_cnt(root);
        for (uint32_t i = 0; i < cnt; i++) n += countTextExact(lv_obj_get_child(root, (int32_t)i), txt);
        return n;
    }

    static int countTextContains(lv_obj_t *root, const char *sub)
    {
        if (!root || !sub) return 0;
        int n = 0;
        if (lv_obj_check_type(root, &lv_label_class)) {
            const char *t = lv_label_get_text(root);
            if (t && strstr(t, sub)) n++;
        }
        uint32_t cnt = lv_obj_get_child_cnt(root);
        for (uint32_t i = 0; i < cnt; i++) n += countTextContains(lv_obj_get_child(root, (int32_t)i), sub);
        return n;
    }

    static int collectRealSeqs(lv_obj_t *container, uint32_t *seqs, int max_n, bool *ascending)
    {
        if (ascending) *ascending = true;
        if (!container) return 0;
        int n = 0;
        uint32_t prev = 0;
        uint32_t cnt = lv_obj_get_child_cnt(container);
        for (uint32_t i = 0; i < cnt; i++) {
            lv_obj_t *c = lv_obj_get_child(container, (int32_t)i);
            intptr_t ud = (intptr_t)lv_obj_get_user_data(c);
            if (ud <= 0) continue; /* индикатор загрузки, unread marker и placeholder seq=0 */
            uint32_t s = (uint32_t)ud;
            if (n > 0 && s <= prev && ascending) *ascending = false;
            prev = s;
            if (seqs && n < max_n) seqs[n] = s;
            n++;
        }
        return n;
    }

    static bool bubbleStatusForText(lv_obj_t *root, const char *target, char *out, size_t out_size)
    {
        if (!root || !target || !out || out_size == 0) return false;
        if (lv_obj_check_type(root, &lv_label_class)) {
            const char *t = lv_label_get_text(root);
            if (t && strcmp(t, target) == 0) {
                lv_obj_t *bubble = lv_obj_get_parent(root);
                if (bubble) {
                    uint32_t cc = lv_obj_get_child_cnt(bubble);
                    for (uint32_t i = 0; i < cc; i++) {
                        lv_obj_t *sib = lv_obj_get_child(bubble, (int32_t)i);
                        if (sib == root || !lv_obj_check_type(sib, &lv_label_class)) continue;
                        const char *st = lv_label_get_text(sib);
                        if (st && (strstr(st, "Sent") || strstr(st, "Sending") ||
                                   strstr(st, "Failed") || strstr(st, "Delivered"))) {
                            snprintf(out, out_size, "%s", st);
                            return true;
                        }
                    }
                }
                return false;
            }
        }
        uint32_t cnt = lv_obj_get_child_cnt(root);
        for (uint32_t i = 0; i < cnt; i++) {
            if (bubbleStatusForText(lv_obj_get_child(root, (int32_t)i), target, out, out_size)) return true;
        }
        return false;
    }


static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static void report(const char *name, bool ok)
{
    if (ok) { s_pass++; ESP_LOGW(TAG, "UI3 %-36s PASS", name); }
    else { s_fail++; ESP_LOGE(TAG, "UI3 %-36s FAIL", name); }
}

template <typename F>
static bool run_lv(F &&body, uint32_t timeout_ms = 20000)
{
    if (!s_lc.sem) s_lc.sem = xSemaphoreCreateBinary();
    if (!s_lc.sem) return false;
    xSemaphoreTake(s_lc.sem, 0);
    s_lc.fn = std::forward<F>(body);
    lvgl_port_lock(2000);
    lv_async_call(lv_call_trampoline, &s_lc);
    lvgl_port_unlock();
    bool ok = (xSemaphoreTake(s_lc.sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE);
    if (!ok) {
        lvgl_port_lock(2000);
        s_lc.fn = nullptr;
        lvgl_port_unlock();
    }
    return ok;
}

template <typename C>
static bool wait_cond(C &&cond, uint32_t timeout_ms)
{
    uint32_t t0 = now_ms();
    for (;;) {
        bool v = false;
        run_lv([&]() { v = cond(); }, 10000);
        if (v) return true;
        if ((uint32_t)(now_ms() - t0) >= timeout_ms) return false;
        vTaskDelay(pdMS_TO_TICKS(80));
    }
}

static void lv_start_app(void)
{
    run_lv([]() {
        ESP_Brookesia_CoreAppEventData_t ev = {
            .id = g_app->getId(),
            .type = ESP_BROOKESIA_CORE_APP_EVENT_TYPE_START,
            .data = nullptr
        };
        g_phone->sendAppEvent(&ev);
    });
}

static void lv_stop_app(void)
{
    run_lv([]() {
        if (g_phone->getCoreManager().getRunningAppById(g_app->getId()) != nullptr) {
            ESP_Brookesia_CoreAppEventData_t ev = {
                .id = g_app->getId(),
                .type = ESP_BROOKESIA_CORE_APP_EVENT_TYPE_STOP,
                .data = nullptr
            };
            g_phone->sendAppEvent(&ev);
        }
    });
}

static void lv_home_app(void)
{
    run_lv([]() {
        g_phone->sendNavigateEvent(ESP_BROOKESIA_CORE_NAVIGATE_TYPE_HOME);
    });
}

static bool ui_closed_clean(void)
{
    bool ok = false;
    run_lv([&]() {
        ok = (g_app->_client == nullptr) &&
             (g_app->_event_pump_timer == nullptr) &&
             (g_app->_refresh_timer == nullptr) &&
             (g_app->_menu_deferred_timer == nullptr) &&
             (g_app->_toast_timer == nullptr) &&
             (mc_client_core_open_count() == g_base_subs);
    });
    return ok;
}

static void clean_dir(const char *base)
{
    const char *subs[] = {"chat", "chan", ""};
    for (int k = 0; k < 3; k++) {
        char path[96];
        if (subs[k][0]) snprintf(path, sizeof(path), "%s/%s", base, subs[k]);
        else snprintf(path, sizeof(path), "%s", base);
        DIR *d = opendir(path);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d)) != nullptr) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            char fp[128];
            snprintf(fp, sizeof(fp), "%s/%s", path, de->d_name);
            remove(fp);
        }
        closedir(d);
    }
}

static void remove_sandbox_dirs(const char *base)
{
    char p[96];
    snprintf(p, sizeof(p), "%s/chat", base); rmdir(p);
    snprintf(p, sizeof(p), "%s/chan", base); rmdir(p);
    rmdir(base);
}

static bool find_contact_pk_in_module(int *out_src_idx, const uint8_t pk[32])
{
    int found = -1;
    run_lv([&]() {
        for (int i = 0; i < 500; i++) {
            mc_contact_view_t v{};
            if (!g_app->_contacts_module->getContactView(i, &v)) break;
            if (memcmp(v.id.pub_key, pk, 32) == 0) { found = i; break; }
        }
    });
    if (out_src_idx) *out_src_idx = found;
    return found >= 0;
}

static bool find_channel_slot_by_name_part(const char *part, uint8_t *out_slot)
{
    mc_channel_t chs[MC_STORE_MAX_CHANNELS];
    uint8_t cnt = 0;
    meshcore_storage_snapshot_channels(chs, MC_STORE_MAX_CHANNELS, &cnt);
    for (int i = 0; i < cnt; i++) {
        if (strstr(chs[i].name, part)) { *out_slot = chs[i].index; return true; }
    }
    return false;
}

static bool find_contact_pk_by_name(const char *name, uint8_t out_pk[32])
{
    mc_contact_t *c = (mc_contact_t *)heap_caps_malloc(MC_STORE_MAX_CONTACTS * sizeof(mc_contact_t),
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!c) return false;
    uint16_t tot = 0;
    meshcore_storage_snapshot_contacts(c, MC_STORE_MAX_CONTACTS, &tot, nullptr, 2000);
    bool ok = false;
    for (int i = 0; i < tot; i++) {
        if (strcmp(c[i].name, name) == 0) { memcpy(out_pk, c[i].pub_key, 32); ok = true; break; }
    }
    heap_caps_free(c);
    return ok;
}

__attribute__((noinline)) static bool history_contains_text_contact(const uint8_t pk[32], const char *needle, uint8_t *out_status = nullptr)
{
    mc_contact_t c;
    int pos_idx = -1;
    if (!meshcore_storage_find_contact_by_key(pk, &c, &pos_idx) || pos_idx < 0) return false;
    if (!g_msg_scratch) return false;
    mc_message_t *m = g_msg_scratch;
    int cnt = meshcore_storage_load_contact_msgs(pos_idx, m, 50);
    for (int i = 0; i < cnt; i++) {
        if (strstr(m[i].text, needle)) {
            if (out_status) *out_status = m[i].status;
            return true;
        }
    }
    return false;
}

__attribute__((noinline)) static bool history_contains_text_channel(uint8_t slot, const char *needle)
{
    if (!g_msg_scratch) return false;
    mc_message_t *m = g_msg_scratch;
    int cnt = meshcore_storage_load_channel_msgs(slot, m, 50);
    for (int i = 0; i < cnt; i++) {
        if (strstr(m[i].text, needle)) return true;
    }
    return false;
}

static void make_test_pk(uint8_t out[32], uint8_t seed)
{
    for (int i = 0; i < 32; i++) out[i] = (uint8_t)(seed ^ (i * 17 + 3));
}

static int count_channel_records_with_text(uint8_t slot, const char *text_exact)
{
    mc_message_t *m = g_msg_scratch;
    if (!m) return -1;
    int cnt = meshcore_storage_load_channel_msgs(slot, m, 64);
    int n = 0;
    for (int i = 0; i < cnt; i++) {
        if (strcmp(m[i].text, text_exact) == 0) n++;
    }
    return n;
}

static bool find_outgoing_seq_contact(const uint8_t pk[32], const char *text_exact, uint32_t *out_seq, uint8_t *out_status)
{
    mc_contact_t c; int pos_idx = -1;
    if (!meshcore_storage_find_contact_by_key(pk, &c, &pos_idx) || pos_idx < 0 || !g_msg_scratch) return false;
    mc_message_t *m = g_msg_scratch;
    int cnt = meshcore_storage_load_contact_msgs(pos_idx, m, 64);
    for (int i = cnt - 1; i >= 0; i--) {
        if (m[i].is_outgoing && strcmp(m[i].text, text_exact) == 0) {
            if (out_seq) *out_seq = m[i].msg_index + 1u;
            if (out_status) *out_status = m[i].status;
            return true;
        }
    }
    return false;
}

static bool find_outgoing_seq_channel(uint8_t slot, const char *text_exact, uint32_t *out_seq)
{
    if (!g_msg_scratch) return false;
    mc_message_t *m = g_msg_scratch;
    int cnt = meshcore_storage_load_channel_msgs(slot, m, 64);
    for (int i = cnt - 1; i >= 0; i--) {
        if (m[i].is_outgoing && strcmp(m[i].text, text_exact) == 0) {
            if (out_seq) *out_seq = m[i].msg_index + 1u;
            return true;
        }
    }
    return false;
}

static void pin_real_lp_hashes(const uint8_t *hashes, uint8_t count)
{
    meshcore_set_channel_hashes(hashes, count);
}

static bool lp_has_hash(uint8_t h)
{
    meshcore_shared_t *sh = meshcore_get_shared();
    if (!sh) return false;
    for (int i = 0; i < sh->num_channels && i < MC_MAX_CHANNELS; i++) {
        if (sh->channel_hashes[i] == h) return true;
    }
    return false;
}

/* ---- UI операции, обёрнутые в run_lv ---- */

static void ui_open_chat(mc_chat_key_t k)
{
    run_lv([&]() { g_app->openChatByKey(k); });
}

static void ui_chat_back(void)
{
    run_lv([]() { g_app->back(); });
}

static bool ui_wait_chat_idle(uint32_t timeout_ms)
{
    return wait_cond([]() { return g_app->_chat_is_open && !g_app->_chat_query_in_flight; }, timeout_ms);
}

static void ui_send_text(const char *txt)
{
    run_lv([&]() { MeshCoreApp::onChatSend(g_app, txt); });
}

static void ui_add_channel_dialog(const char *hashtag)
{
    run_lv([&]() {
        g_app->showAddChannelDialog();
        lv_textarea_set_text(g_app->_add_ch_textarea, hashtag);
        g_app->doAddHashtagChannel();
    });
}

static uint32_t fnv1a_file(const char *path, bool *ok_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) { if (ok_out) *ok_out = false; return 0; }
    uint32_t h = 2166136261u;
    uint8_t buf[512];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        for (size_t i = 0; i < n; i++) { h ^= buf[i]; h *= 16777619u; }
    }
    fclose(f);
    if (ok_out) *ok_out = true;
    return h;
}

static void save_user_snapshot(uint8_t *out_hashes, uint8_t *out_nhash, uint8_t *out_nch,
                               char *out_scope, size_t scope_sz)
{
    meshcore_shared_t *sh = meshcore_get_shared();
    *out_nhash = sh ? sh->num_channels : 0;
    *out_nch = 0;
    for (int i = 0; i < 8; i++) out_hashes[i] = (sh && i < *out_nhash) ? sh->channel_hashes[i] : 0;
    mc_channel_t chs[MC_STORE_MAX_CHANNELS];
    uint8_t cc = 0;
    meshcore_storage_snapshot_channels(chs, MC_STORE_MAX_CHANNELS, &cc);
    *out_nch = cc;
    *out_nhash = (uint8_t)(*out_nhash > 8 ? 8 : *out_nhash);
    meshcore_storage_snapshot_settings_ram(nullptr, nullptr, out_scope, scope_sz, nullptr);
}

static void run_all_tests(void)
{
    g_msg_scratch = (mc_message_t *)heap_caps_calloc(64, sizeof(mc_message_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!g_msg_scratch) { ESP_LOGE(TAG, "No PSRAM for msg scratch"); vTaskDelete(NULL); return; }

    /* Ждём завершения этапов 1–2 и стабилизации */
    uint32_t t_wait = now_ms();
    while (!s_s12_done && (uint32_t)(now_ms() - t_wait) < 400000u) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    vTaskDelay(pdMS_TO_TICKS(2000));

    g_base_subs = mc_client_core_open_count();
    ESP_LOGW(TAG, "UI3 starting, baseline open client subscriptions=%d", g_base_subs);

    meshcore_storage_save_now();
    vTaskDelay(pdMS_TO_TICKS(300));
    bool fok1 = false, fok2 = false;
    uint32_t user_contacts_fnv_before = fnv1a_file("/sdcard/meshcore/contacts.bin", &fok1);
    uint32_t user_channels_fnv_before = fnv1a_file("/sdcard/meshcore/channels.bin", &fok2);
    uint8_t saved_lp_hashes[8] = {0}, saved_nhash = 0, saved_nch = 0;
    char saved_scope[MC_STORE_MAX_NAME] = {0};
    save_user_snapshot(saved_lp_hashes, &saved_nhash, &saved_nch, saved_scope, sizeof(saved_scope));
    uint16_t saved_ncontacts = 0;
    meshcore_storage_snapshot_contacts(nullptr, 0, &saved_ncontacts, nullptr, 2000);
    ESP_LOGW(TAG, "UI3 user baseline contacts=%u channels=%u n_lphash=%u scope='%s'",
             (unsigned)saved_ncontacts, (unsigned)saved_nch, (unsigned)saved_nhash, saved_scope);

    /* ================= Песочница /sdcard/mc3s (полная изоляция файлов) ================= */
    clean_dir("/sdcard/mc3s");
    meshcore_storage_test_set_base_dir("/sdcard/mc3s");
    meshcore_storage_test_reload_from_disk();

    bool sandbox_ok = (meshcore_storage_get_contact_count() == 0 && meshcore_storage_get_channel_count() == 0);
    report("U01_sandbox_empty_isolated", sandbox_ok);
    pin_real_lp_hashes(saved_lp_hashes, saved_nhash);

    lv_start_app();
    bool opened = wait_cond([]() { return g_app->_client != nullptr && g_app->_tabview != nullptr; }, 15000);
    report("U02_open_via_brookesia_START", opened && mc_client_core_open_count() == g_base_subs + 1);

    /* ---- Срез 3.2: контакты A,B,C (+D), multi-delete B,C по pub_key при ADVERT-сдвиге ---- */
    uint8_t pkA[32], pkB[32], pkC[32], pkD[32];
    make_test_pk(pkA, 0x31); make_test_pk(pkB, 0x32); make_test_pk(pkC, 0x33); make_test_pk(pkD, 0x34);
    meshcore_storage_add_contact(pkA, "M_A", MC_CONTACT_CHAT, 0, 5);
    meshcore_storage_add_contact(pkB, "M_B", MC_CONTACT_CHAT, 0, 5);
    meshcore_storage_add_contact(pkC, "M_C", MC_CONTACT_CHAT, 0, 5);
    for (int k = 0; k < 12; k++) {
        char t[48];
        snprintf(t, sizeof(t), "A hist %02d", k); meshcore_storage_append_outgoing_contact_key(pkA, pkA, t, MC_MSG_STATUS_SENT, 1700000000 + k);
        snprintf(t, sizeof(t), "B hist %02d", k); meshcore_storage_append_outgoing_contact_key(pkB, pkB, t, MC_MSG_STATUS_SENT, 1700000000 + k);
        snprintf(t, sizeof(t), "C hist %02d", k); meshcore_storage_append_outgoing_contact_key(pkC, pkC, t, MC_MSG_STATUS_SENT, 1700000000 + k);
    }
    run_lv([]() { g_app->_contacts_module->setFilterMode(0); g_app->_contacts_module->setSortMode(1); g_app->_contacts_module->refreshContactsList(); });

    bool snap3 = true;
    run_lv([&]() {
        int cnt_views = 0;
        for (int i = 0; i < 20; i++) { mc_contact_view_t v; if (!g_app->_contacts_module->getContactView(i, &v)) break; cnt_views++; }
        snap3 = (cnt_views == 3);
    });
    report("U03_contacts_owned_snapshot", snap3);

    int idxB = -1, idxC = -1;
    find_contact_pk_in_module(&idxB, pkB);
    find_contact_pk_in_module(&idxC, pkC);
    run_lv([&]() {
        g_app->_contacts_module->selectSingleContactForDelete(idxB);
        g_app->_contacts_module->toggleContactDeleteSelection(idxC);
    });

    /* Во время выбора приходит новый контакт D, сортирующийся ПЕРЕД B/C, и ADVERT обновления A */
    meshcore_storage_add_contact(pkD, "AA_D_new", MC_CONTACT_CHAT, 0, 4);
    meshcore_storage_add_contact(pkA, "M_A_upd", MC_CONTACT_CHAT, 0, 9);
    mc_event_t cev{};
    cev.hdr.type = (uint16_t)MC_EV_CONTACTS_CHANGED;
    mc_client_publish_event(&cev);
    run_lv([]() { g_app->_contacts_module->refreshContactsList(); });

    bool sel_still_2 = false;
    run_lv([&]() { sel_still_2 = (g_app->_contacts_module->getContactsDeleteSelectedCount() == 2); });
    run_lv([]() { g_app->_contacts_module->applySelectedContactsDeletion(); });

    uint32_t t0 = now_ms();
    while ((uint32_t)(now_ms() - t0) < 20000) {
        mc_contact_t cb, cc;
        if (!meshcore_storage_find_contact_by_key(pkB, &cb, nullptr) &&
            !meshcore_storage_find_contact_by_key(pkC, &cc, nullptr)) break;
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    pin_real_lp_hashes(saved_lp_hashes, saved_nhash);

    mc_contact_t ca, cd;
    bool a_left = meshcore_storage_find_contact_by_key(pkA, &ca, nullptr);
    bool d_left = meshcore_storage_find_contact_by_key(pkD, &cd, nullptr);
    mc_contact_t cb_gone, cc_gone;
    bool bc_gone = !meshcore_storage_find_contact_by_key(pkB, &cb_gone, nullptr) &&
                   !meshcore_storage_find_contact_by_key(pkC, &cc_gone, nullptr);
    report("U04_multidel_exact_BC_despite_AD", sel_still_2 && a_left && d_left && bc_gone && ca.total_msgs == 12);

    bool a_hist_ok = false;
    int a_pos = -1;
    meshcore_storage_find_contact_by_key(pkA, &ca, &a_pos);
    mc_message_t *am = g_msg_scratch;
    int an = (g_msg_scratch && a_pos >= 0) ? meshcore_storage_load_contact_msgs(a_pos, am, 20) : 0;
    if (an == 12) {
        a_hist_ok = (strcmp(am[0].text, "A hist 00") == 0);
        for (int i = 0; i < an; i++) if (strstr(am[i].text, "B hist") || strstr(am[i].text, "C hist")) a_hist_ok = false;
    }
    report("U05_A_history_not_shifted_to_BC", a_hist_ok);

    /* Избранное по полному ключу — обновление view в списке */
    uint32_t rf = 0;
    mc_contact_id_t idA; memcpy(idA.pub_key, pkA, 32);
    mc_client_set_contact_favorite(g_app->client(), idA, true, &rf);
    vTaskDelay(pdMS_TO_TICKS(800));
    run_lv([]() { g_app->refreshContactsList(); });
    bool fav_view_ok = false;
    run_lv([&]() {
        for (int i = 0; i < 10; i++) {
            mc_contact_view_t v{};
            if (!g_app->_contacts_module->getContactView(i, &v)) break;
            if (memcmp(v.id.pub_key, pkA, 32) == 0 && v.favorite) fav_view_ok = true;
        }
    });
    report("U06_favorite_view_flag_updates", fav_view_ok);

    /* ---- Срез 3.3: слоты 0,1,2 → удаление 0 → AUTO снова занимает 0 без смешивания историй ---- */
    const char *ch_names[3] = {"#s3a", "#s3b", "#s3c"};
    bool ch_dialogs_ok = true;
    for (int i = 0; i < 3; i++) {
        ui_add_channel_dialog(ch_names[i]);
        bool closed_ok = wait_cond([]() { return g_app->_add_ch_overlay == nullptr; }, 20000);
        ch_dialogs_ok = ch_dialogs_ok && closed_ok;
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    mc_channel_t chs[MC_STORE_MAX_CHANNELS];
    uint8_t nch_s = 0;
    meshcore_storage_snapshot_channels(chs, MC_STORE_MAX_CHANNELS, &nch_s);
    bool slots012 = (nch_s == 3);
    uint8_t hA = 0;
    if (slots012) {
        uint8_t want[3] = {0, 1, 2};
        bool used[8] = {false};
        for (int i = 0; i < 3; i++) {
            uint8_t s = chs[i].index;
            if (s > 2 || used[s]) slots012 = false;
            else used[s] = true;
            if (strcmp(chs[i].name, ch_names[i]) == 0) { /* порядок добавления не гарантируем */ }
        }
        for (int i = 0; i < 3; i++) if (chs[i].name[0]) { /* найдём #s3a хеш для проверки */ }
        mc_channel_t cA;
        if (meshcore_storage_snapshot_channels(chs, MC_STORE_MAX_CHANNELS, &nch_s) >= 0) {
            for (int i = 0; i < nch_s; i++) if (strcmp(chs[i].name, "#s3a") == 0) hA = chs[i].hash;
        }
    }
    bool lp_auto_hashes = lp_has_hash(hA) && hA != 0;
    report("U07_dialog_upsert_slots012_lp_hash_auto", ch_dialogs_ok && slots012 && lp_auto_hashes);
    pin_real_lp_hashes(saved_lp_hashes, saved_nhash); /* в песочнице держим реальный фильтр радио пользователя */

    meshcore_storage_append_outgoing_channel(1, "S3 slot1 marker", MC_MSG_STATUS_SENT, 1700000100);
    uint32_t cnt2_target = 0;
    for (int i = 0; i < 120; i++) {
        char t[48];
        snprintf(t, sizeof(t), "S3 ch2 msg %03d", i);
        meshcore_storage_append_outgoing_channel(2, t, MC_MSG_STATUS_SENT, 1700001000 + i);
    }
    cnt2_target = (uint32_t)meshcore_storage_get_channel_msg_count(2);

    /* Удаление слота 0 через UI методы */
    run_lv([]() { g_app->selectSingleChannelForDelete(0); g_app->applySelectedChannelsDeletion(); });
    {
        uint32_t tw = now_ms();
        while ((uint32_t)(now_ms() - tw) < 20000) {
            mc_channel_t c0;
            if (!meshcore_storage_find_channel_by_slot(0, &c0, nullptr)) break;
            vTaskDelay(pdMS_TO_TICKS(150));
        }
    }
    pin_real_lp_hashes(saved_lp_hashes, saved_nhash);
    mc_channel_t c1, c2;
    bool slot1_ok = meshcore_storage_find_channel_by_slot(1, &c1, nullptr) &&
                    meshcore_storage_get_channel_msg_count(1) == 1 &&
                    history_contains_text_channel(1, "S3 slot1 marker");
    bool slot2_ok = meshcore_storage_find_channel_by_slot(2, &c2, nullptr) &&
                    meshcore_storage_get_channel_msg_count(2) == cnt2_target &&
                    history_contains_text_channel(2, "S3 slot2 marker") == false; /* сообщение marker не писали — проверим ниже отдельно */
    slot2_ok = meshcore_storage_find_channel_by_slot(2, &c2, nullptr) &&
               meshcore_storage_get_channel_msg_count(2) == cnt2_target &&
               history_contains_text_channel(2, "S3 ch2 msg 119");
    report("U08_remove_slot0_preserves_slot1_2_hist", slot1_ok && slot2_ok);

    ui_add_channel_dialog("#s3d");
    wait_cond([]() { return g_app->_add_ch_overlay == nullptr; }, 20000);
    pin_real_lp_hashes(saved_lp_hashes, saved_nhash);
    mc_channel_t new_c0;
    bool got_slot0 = meshcore_storage_find_channel_by_slot(0, &new_c0, nullptr) && strcmp(new_c0.name, "#s3d") == 0;
    report("U09_auto_slot_reuses_lowest_free_0", got_slot0);
    int c0_cnt = meshcore_storage_get_channel_msg_count(0);
    report("U10_new_slot0_history_clean", got_slot0 && c0_cnt == 0);

    ui_open_chat(mc_chat_key_channel(2));
    bool opened_c2 = wait_cond([]() {
        return g_app->_chat_is_open && !g_app->_chat_query_in_flight && g_app->_chat_loaded_count > 0;
    }, 20000);
    bool slot2_view_ok = false, asc_c2 = false;
    run_lv([&]() {
        uint32_t seqs[220];
        int nr = MeshCoreUiSelfTest::collectRealSeqs(g_app->_chat_window.getMessagesContainer(), seqs, 220, &asc_c2);
        slot2_view_ok = opened_c2 && g_app->_chat_key.u.channel_slot == 2 &&
                        MeshCoreUiSelfTest::countTextContains(g_app->_chat_window.getMessagesContainer(), "S3 ch2 msg") > 0 &&
                        MeshCoreUiSelfTest::countTextContains(g_app->_chat_window.getMessagesContainer(), "S3 slot1 marker") == 0 &&
                        nr == (int)g_app->_chat_loaded_count && asc_c2;
    });
    report("U11_open_slot2_chat_shows_its_own_hist", slot2_view_ok);
    ui_chat_back();

    /* ---- Срезы 3.2/3.4: открытый чат B по ключу остаётся B после удаления A перед ним ---- */
    uint8_t pkKA[32], pkKB[32];
    make_test_pk(pkKA, 0x51); make_test_pk(pkKB, 0x52);
    meshcore_storage_add_contact(pkKA, "AA_Keep", MC_CONTACT_CHAT, 0, 5);
    meshcore_storage_add_contact(pkKB, "ZZ_ChatB", MC_CONTACT_CHAT, 0, 5);
    for (int i = 0; i < 10; i++) {
        char t[40]; snprintf(t, sizeof(t), "Auniq keep %d", i);
        meshcore_storage_append_outgoing_contact_key(pkKA, pkKA, t, MC_MSG_STATUS_SENT, 1700002000 + i);
    }
    for (int i = 0; i < 120; i++) {
        char t[40]; snprintf(t, sizeof(t), "Bmsg %03d", i);
        meshcore_storage_append_outgoing_contact_key(pkKB, pkKB, t, MC_MSG_STATUS_SENT, 1700003000 + i);
    }
    run_lv([]() { g_app->_contacts_module->setFilterMode(0); g_app->_contacts_module->setSortMode(1); g_app->_contacts_module->refreshContactsList(); });
    int srcB = -1;
    find_contact_pk_in_module(&srcB, pkKB);
    run_lv([&]() { g_app->onContactClickedFromModule(srcB); });
    bool chatB_open = wait_cond([]() { return g_app->_chat_is_open && !g_app->_chat_query_in_flight && g_app->_chat_loaded_count > 0; }, 20000);
    bool b_view_ok = false;
    run_lv([&]() {
        b_view_ok = chatB_open && g_app->_chat_key.kind == MC_CHAT_DM &&
                    memcmp(g_app->_chat_key.u.contact.pub_key, pkKB, 32) == 0 &&
                    MeshCoreUiSelfTest::countTextContains(g_app->_chat_window.getMessagesContainer(), "Bmsg") > 0 &&
                    MeshCoreUiSelfTest::countTextContains(g_app->_chat_window.getMessagesContainer(), "Auniq keep") == 0;
    });
    report("U12_module_click_opens_B_by_pubkey", b_view_ok);

    mc_contact_id_t idKA; memcpy(idKA.pub_key, pkKA, 32);
    uint32_t rrk = 0;
    mc_client_remove_contact(g_app->client(), idKA, &rrk);
    {
        uint32_t tw = now_ms();
        while ((uint32_t)(now_ms() - tw) < 15000) {
            mc_contact_t tmp;
            if (!meshcore_storage_find_contact_by_key(pkKA, &tmp, nullptr)) break;
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    vTaskDelay(pdMS_TO_TICKS(500));
    bool still_B = false;
    run_lv([&]() {
        still_B = g_app->isChatOpen() && g_app->_chat_key.kind == MC_CHAT_DM &&
                  memcmp(g_app->_chat_key.u.contact.pub_key, pkKB, 32) == 0;
    });
    report("U13_chat_B_stays_B_after_removing_A_before_it", still_B);

    /* Отправка из открытого чата B: один временный пузырь → ровно одна запись и один пузырь */
    bool saw_pending_ph = false;
    run_lv([&]() {
        MeshCoreApp::onChatSend(g_app, "UI3 DM still goes to B");
        for (int i = 0; i < MeshCoreApp::kMaxPendingSends; i++) {
            if (g_app->_pending_sends[i].used && !g_app->_pending_sends[i].store_notified) saw_pending_ph = true;
        }
    });
    bool b_written = false;
    {
        uint32_t tw = now_ms();
        while ((uint32_t)(now_ms() - tw) < 25000) {
            if (history_contains_text_contact(pkKB, "UI3 DM still goes to B", nullptr)) { b_written = true; break; }
            vTaskDelay(pdMS_TO_TICKS(150));
        }
    }
    vTaskDelay(pdMS_TO_TICKS(1200));
    int ph_count = -1;
    run_lv([&]() { ph_count = MeshCoreUiSelfTest::countTextExact(g_app->_chat_window.getMessagesContainer(), "UI3 DM still goes to B"); });
    report("U14_send_one_bubble_no_double_by_reqid", saw_pending_ph && b_written && ph_count == 1);

    /* Догрузка старых при активном приходе новых сообщений — порядок/без дублей */
    uint32_t before_first_idx = 0;
    run_lv([&]() { before_first_idx = g_app->_chat_first_idx; });
    run_lv([&]() { MeshCoreApp::onChatLoadMore(g_app, true); });
    for (int i = 0; i < 5; i++) {
        char t[40]; snprintf(t, sizeof(t), "Bmsg extra %d", i);
        meshcore_storage_append_outgoing_contact_key(pkKB, pkKB, t, MC_MSG_STATUS_SENT, 1700004000 + i);
    }
    bool older_done = wait_cond([]() { return !g_app->_chat_query_in_flight && !g_app->_isLoadingMore; }, 20000);
    bool pg_asc = false, moved_first = false;
    run_lv([&]() {
        uint32_t seqs[230];
        int nreal = MeshCoreUiSelfTest::collectRealSeqs(g_app->_chat_window.getMessagesContainer(), seqs, 230, &pg_asc);
        moved_first = (g_app->_chat_first_idx < before_first_idx) && (nreal > 0) && pg_asc;
    });
    report("U15_older_page_with_new_arrivals_no_dup", older_done && moved_first);

    /* CURSOR_STALE в реальном UI → одна чистая перезагрузка последней страницы */
    uint32_t bogus_gen = 0;
    run_lv([&]() { bogus_gen = g_app->_chat_generation + 777u; g_app->_chat_generation = bogus_gen; });
    run_lv([&]() { MeshCoreApp::onChatLoadMore(g_app, true); });
    bool stale_recovered = wait_cond([&]() {
        return g_app->_chat_is_open && !g_app->_chat_query_in_flight &&
               g_app->_chat_generation != bogus_gen && g_app->_chat_generation != 0;
    }, 20000);
    vTaskDelay(pdMS_TO_TICKS(500));
    bool stale_bottom_ok = false;
    run_lv([&]() { stale_bottom_ok = g_app->_chat_window.isScrolledToBottom(120); });
    report("U16_ui_cursor_stale_clean_reload", stale_recovered && stale_bottom_ok);

    /* Выходим из песочницы, закрываем UI и восстанавливаем пользовательское хранилище полностью */
    lv_stop_app();
    vTaskDelay(pdMS_TO_TICKS(300));
    meshcore_storage_test_fault_set(0, 0, 0, false);
    meshcore_storage_test_set_base_dir("/sdcard/meshcore");
    meshcore_storage_test_reload_from_disk();
    meshcore_storage_sync_channel_hashes();
    clean_dir("/sdcard/mc3s");
    remove_sandbox_dirs("/sdcard/mc3s");

    uint8_t after_nch = 0;
    uint16_t after_nc = 0;
    meshcore_storage_snapshot_channels(nullptr, 0, &after_nch);
    meshcore_storage_snapshot_contacts(nullptr, 0, &after_nc, nullptr, 2000);
    bool fok1b = false, fok2b = false;
    uint32_t user_contacts_fnv_after = fnv1a_file("/sdcard/meshcore/contacts.bin", &fok1b);
    uint32_t user_channels_fnv_after = fnv1a_file("/sdcard/meshcore/channels.bin", &fok2b);
    report("U17_user_storage_files_byte_identical",
           fok1 && fok2 && fok1b && fok2b &&
           user_contacts_fnv_before == user_contacts_fnv_after &&
           user_channels_fnv_before == user_channels_fnv_after &&
           meshcore_storage_get_contact_count() == saved_ncontacts && after_nc == saved_ncontacts &&
           after_nch == saved_nch && g_base_subs == mc_client_core_open_count());

    /* ================= Живые проверки на реальном каталоге ================= */
    lv_start_app();
    wait_cond([]() { return g_app->_client != nullptr; }, 15000);

    /* 1. LP фильтр авто-добавление/удаление нового канала через UI upsert без ручного sync */
    ui_add_channel_dialog("#s3air");
    bool air_added = wait_cond([]() { return g_app->_add_ch_overlay == nullptr; }, 20000);
    mc_channel_t air_ch{};
    uint8_t air_slot = 0xFF;
    bool air_ch_found = false;
    {
        mc_channel_t arr[MC_STORE_MAX_CHANNELS]; uint8_t n = 0;
        meshcore_storage_snapshot_channels(arr, MC_STORE_MAX_CHANNELS, &n);
        for (int i = 0; i < n; i++) {
            if (strcmp(arr[i].name, "#s3air") == 0) { air_ch = arr[i]; air_slot = arr[i].index; air_ch_found = true; break; }
        }
    }
    bool air_lp_hash = air_ch_found && lp_has_hash(air_ch.hash);
    report("U18_live_channel_upsert_updates_LP_filter", air_added && air_lp_hash);

    if (air_ch_found) {
        /* Компаньон присылает пакет на новый канал — маркер для Python-хоста */
        ESP_LOGW(TAG, "UI3_AIR_CH_ARMED slot=%u", (unsigned)air_slot);
        ui_open_chat(mc_chat_key_channel(air_slot));
        bool got_air_pkt = false;
        uint32_t tw = now_ms();
        while ((uint32_t)(now_ms() - tw) < 45000) {
            if (history_contains_text_channel(air_slot, "UI3 air on new ch")) { got_air_pkt = true; break; }
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        vTaskDelay(pdMS_TO_TICKS(600));
        bool ui_bubble_air = false;
        run_lv([&]() {
            ui_bubble_air = (MeshCoreUiSelfTest::countTextContains(g_app->_chat_window.getMessagesContainer(), "UI3 air on new ch") >= 1);
        });
        report("U19_live_packet_on_new_channel_received_in_UI", got_air_pkt && ui_bubble_air);
        ui_chat_back();

        /* Проверка scope через реальный LVGL dropdown событие ("*" / "#name" / "" + default) */
        mc_client_t *cli = g_app->client();
        uint32_t rr1 = 0, rd1 = 0;
        mc_client_add_region(cli, "s3scopetest", &rr1);
        vTaskDelay(pdMS_TO_TICKS(1500));

        run_lv([&]() { g_app->showChannelScopeDialog(air_slot); });

        run_lv([&]() {
            g_app->rebuildChannelScopeDropdown();
            lv_dropdown_set_selected(g_app->_ch_scope_dropdown, 1); /* "*" */
            lv_event_send(g_app->_ch_scope_dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
        });
        bool scope_star_ok = false, scope_star_key_ok = false;
        for (int i = 0; i < 30; i++) {
            mc_channel_t c; uint8_t k16[16];
            if (meshcore_storage_find_channel_by_slot(air_slot, &c, nullptr) && strcmp(c.scope, "*") == 0) {
                scope_star_ok = true;
                scope_star_key_ok = !meshcore_storage_resolve_channel_scope_key(&c, k16);
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }

        run_lv([&]() {
            g_app->rebuildChannelScopeDropdown();
            int ri = g_app->findKnownRegionIndex("s3scopetest");
            if (ri >= 0) {
                lv_dropdown_set_selected(g_app->_ch_scope_dropdown, (uint16_t)(ri + 2));
                lv_event_send(g_app->_ch_scope_dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
            }
        });
        bool scope_name_ok = false, scope_name_key_ok = false;
        for (int i = 0; i < 30; i++) {
            mc_channel_t c; uint8_t k16[16], exp_k[16];
            if (meshcore_storage_find_channel_by_slot(air_slot, &c, nullptr) && strcmp(c.scope, "#s3scopetest") == 0) {
                scope_name_ok = true;
                if (meshcore_storage_resolve_channel_scope_key(&c, k16) &&
                    meshcore_scope_key_from_name("#s3scopetest", exp_k) &&
                    memcmp(k16, exp_k, 16) == 0) scope_name_key_ok = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }

        run_lv([&]() {
            g_app->rebuildChannelScopeDropdown();
            lv_dropdown_set_selected(g_app->_ch_scope_dropdown, 0);
            lv_event_send(g_app->_ch_scope_dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
        });
        bool scope_def_ok = false;
        for (int i = 0; i < 30; i++) {
            mc_channel_t c;
            if (meshcore_storage_find_channel_by_slot(air_slot, &c, nullptr) && strcmp(c.scope, "") == 0) { scope_def_ok = true; break; }
            vTaskDelay(pdMS_TO_TICKS(100));
        }

        mc_client_remove_region(cli, "s3scopetest", &rd1);
        uint32_t trm = now_ms();
        while ((uint32_t)(now_ms() - trm) < 10000 && meshcore_storage_find_region_index("s3scopetest") >= 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        run_lv([]() { g_app->closeChannelScopeDialog(); });
        report("U20_channel_scope_UI_dropdown_star_name_default",
               scope_star_ok && scope_star_key_ok && scope_name_ok && scope_name_key_ok && scope_def_ok &&
               meshcore_storage_find_region_index("s3scopetest") < 0);

        /* Удаление канала через UI и проверка авто-удаления хеша из LP */
        run_lv([&]() { g_app->selectSingleChannelForDelete(air_slot); g_app->applySelectedChannelsDeletion(); });
        {
            uint32_t t2 = now_ms();
            while ((uint32_t)(now_ms() - t2) < 20000) {
                mc_channel_t ctmp;
                if (!meshcore_storage_find_channel_by_slot(air_slot, &ctmp, nullptr)) break;
                vTaskDelay(pdMS_TO_TICKS(150));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(500));
        report("U21_remove_channel_auto_removes_LP_hash",
               !meshcore_storage_find_channel_by_slot(air_slot, &air_ch, nullptr) && !lp_has_hash(air_ch.hash));
    } else {
        report("U19_live_packet_on_new_channel_received_in_UI", false);
        report("U20_channel_scope_UI_dropdown_star_name_default", false);
        report("U21_remove_channel_auto_removes_LP_hash", false);
    }

    /* 2. UI-отправка DM/канал и намеренный FAILED, открытие/закрытие сразу после Send */
    uint8_t lars_pk[32] = {0};
    uint8_t fur_slot = 0xFF;
    bool have_lars = find_contact_pk_by_name("LarsonTest", lars_pk);
    bool have_fur = find_channel_slot_by_name_part("furtest", &fur_slot);

    char dm_txt[48] = {0}, fail_txt[48] = {0}, close_txt[48] = {0}, ch_txt[48] = {0};
    uint32_t run_tag = now_ms() & 0xFFFFu;
    snprintf(dm_txt, sizeof(dm_txt), "UI3 DM %04lx", (unsigned long)run_tag);
    snprintf(fail_txt, sizeof(fail_txt), "UI3 FAIL %04lx", (unsigned long)run_tag);
    snprintf(close_txt, sizeof(close_txt), "UI3 close %04lx", (unsigned long)run_tag);
    snprintf(ch_txt, sizeof(ch_txt), "UI3 CH %04lx", (unsigned long)run_tag);
    ESP_LOGW(TAG, "UI3_TX_STRINGS dm='%s' ch='%s'", dm_txt, ch_txt);

    if (have_lars) {
        ui_open_chat(mc_chat_key_dm(lars_pk));
        ui_wait_chat_idle(15000);
        ui_send_text(dm_txt);
        uint32_t seq_dm = 0;
        uint8_t st_dm = 0;
        bool dm_ok = false;
        uint32_t tw = now_ms();
        while ((uint32_t)(now_ms() - tw) < 25000) {
            if (find_outgoing_seq_contact(lars_pk, dm_txt, &seq_dm, &st_dm) &&
                    (st_dm == MC_MSG_STATUS_SENT
                     || st_dm == MC_MSG_STATUS_DELIVERED
                     )) {
                dm_ok = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(150));
        }
        vTaskDelay(pdMS_TO_TICKS(1200));
        int dm_seq_bubbles = -1;
        run_lv([&]() { dm_seq_bubbles = countBubblesForSeq(g_app->_chat_window.getMessagesContainer(), seq_dm); });
        report("U22_live_UI_DM_SENT_and_1_bubble_for_seq", dm_ok && seq_dm > 0 && dm_seq_bubbles == 1);

        /* Намеренный отказ TX → FAILED в истории и статус «Failed» в пузыре */
        meshcore_test_set_tx_fail(true);
        ui_send_text(fail_txt);
        uint32_t seq_fail = 0;
        uint8_t st_fail = 0;
        bool failed_saved = false;
        {
            uint32_t t2 = now_ms();
            while ((uint32_t)(now_ms() - t2) < 20000) {
                if (find_outgoing_seq_contact(lars_pk, fail_txt, &seq_fail, &st_fail) && st_fail == MC_MSG_STATUS_FAILED) {
                    failed_saved = true;
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(150));
            }
        }
        meshcore_test_set_tx_fail(false);
        vTaskDelay(pdMS_TO_TICKS(1500));
        char st_txt[64] = {0};
        run_lv([&]() {
            bubbleStatusForText(g_app->_chat_window.getMessagesContainer(), fail_txt, st_txt, sizeof(st_txt));
        });
        report("U23_forced_TX_fail_shows_FAILED_not_SENT", failed_saved && strstr(st_txt, "Failed") != nullptr);
        ESP_LOGW(TAG, "UI3 forced fail bubble footer='%s'", st_txt);

        /* Закрыть чат сразу после Send и переоткрыть через 5 с — ровно один пузырь у нашей seq */
        ui_send_text(close_txt);
        ui_chat_back();
        bool chat_closed_clean = !g_app->isChatOpen();
        vTaskDelay(pdMS_TO_TICKS(5000));
        ui_open_chat(mc_chat_key_dm(lars_pk));
        bool reopened_idle = ui_wait_chat_idle(20000);
        uint32_t seq_close = 0;
        bool close_saved = find_outgoing_seq_contact(lars_pk, close_txt, &seq_close, nullptr);
        vTaskDelay(pdMS_TO_TICKS(500));
        int close_seq_bubbles = -1;
        run_lv([&]() { close_seq_bubbles = countBubblesForSeq(g_app->_chat_window.getMessagesContainer(), seq_close); });
        report("U24_close_after_Send_reopen_5s_no_dup", chat_closed_clean && reopened_idle &&
               close_saved && seq_close > 0 && close_seq_bubbles == 1);
        ui_chat_back();
    } else {
        report("U22_live_UI_DM_SENT_and_1_bubble_for_seq", false);
        report("U23_forced_TX_fail_shows_FAILED_not_SENT", false);
        report("U24_close_after_Send_reopen_5s_no_dup", false);
    }

    if (have_fur) {
        ui_open_chat(mc_chat_key_channel(fur_slot));
        ui_wait_chat_idle(15000);
        ui_send_text(ch_txt);
        uint32_t seq_ch = 0;
        bool ch_ok = false;
        uint32_t tw = now_ms();
        while ((uint32_t)(now_ms() - tw) < 25000) {
            if (find_outgoing_seq_channel(fur_slot, ch_txt, &seq_ch)) { ch_ok = true; break; }
            vTaskDelay(pdMS_TO_TICKS(150));
        }
        vTaskDelay(pdMS_TO_TICKS(1200));
        int ch_seq_bubbles = -1;
        run_lv([&]() { ch_seq_bubbles = countBubblesForSeq(g_app->_chat_window.getMessagesContainer(), seq_ch); });
        report("U25_live_UI_furtest_1_bubble_for_seq", ch_ok && seq_ch > 0 && ch_seq_bubbles == 1);
        ui_chat_back();
    } else {
        report("U25_live_UI_furtest_1_bubble_for_seq", false);
    }

    /* ================= Фоновый приём при закрытом UI (5 с) ================= */
    lv_stop_app();
    vTaskDelay(pdMS_TO_TICKS(300));
    report("U26_close_STOP_stops_timers_and_client_sub", ui_closed_clean());

    int unread_before_bg = meshcore_storage_total_unread();
    ESP_LOGW(TAG, "UI3_BG_RX_ARMED"); /* Хост отправит PM «UI3 bg closed pm» от LarsonTest */
    vTaskDelay(pdMS_TO_TICKS(5000)); /* 5 с фонового приёма при закрытом UI по плану 3.6 */

    bool bg_got = false;
    {
        uint32_t tw = now_ms();
        while ((uint32_t)(now_ms() - tw) < 25000) {
            if (have_lars && history_contains_text_contact(lars_pk, "UI3 bg closed pm")) { bg_got = true; break; }
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
    int unread_after_bg = meshcore_storage_total_unread();
    report("U27_closed_UI_LP_storage_still_receive_and_unread", bg_got && unread_after_bg > unread_before_bg &&
           mc_client_core_open_count() == g_base_subs);

    /* ================= 30 циклов жизненного цикла через реальный Brookesia ================= */
    struct CycleMet { uint32_t int_free, psram_free, lv_free, tasks, lv_hwm_bytes; int subs; bool clean; };
    CycleMet mets[30];
    memset(mets, 0, sizeof(mets));
    bool all_clean = true;

    /* Снимок списка открываемых чатов (разные ключи каждый цикл) */
    uint8_t alt_pks[2][32];
    int n_alt_pks = 0;
    if (have_lars) memcpy(alt_pks[n_alt_pks++], lars_pk, 32);
    uint8_t other_pk[32];
    {
        mc_contact_t ctmp;
        uint16_t tot = 0;
        mc_contact_t *arr = (mc_contact_t *)heap_caps_malloc(MC_STORE_MAX_CONTACTS * sizeof(mc_contact_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (arr) {
            meshcore_storage_snapshot_contacts(arr, MC_STORE_MAX_CONTACTS, &tot, nullptr, 1000);
            for (int i = 0; i < tot && n_alt_pks < 2; i++) {
                if (arr[i].type == MC_CONTACT_CHAT && memcmp(arr[i].pub_key, lars_pk, 32) != 0) {
                    memcpy(other_pk, arr[i].pub_key, 32); memcpy(alt_pks[n_alt_pks++], arr[i].pub_key, 32); break;
                }
            }
            heap_caps_free(arr);
        }
    }

    for (int i = 0; i < 30; i++) {
        lv_start_app();
        wait_cond([]() { return g_app->_client != nullptr && g_app->_tabview != nullptr; }, 15000);

        /* Открыть разные чаты (DM и канал), вернуться назад */
        mc_chat_key_t k1 = (i % 2 == 0 && have_lars) ? mc_chat_key_dm(alt_pks[0]) :
                           ((have_fur) ? mc_chat_key_channel(fur_slot) : mc_chat_key_channel(0));
        if (i % 3 == 2 && n_alt_pks > 1) k1 = mc_chat_key_dm(alt_pks[1]);
        ui_open_chat(k1);
        wait_cond([]() { return g_app->_chat_loaded_count > 0 || !g_app->_chat_query_in_flight; }, 6000);
        vTaskDelay(pdMS_TO_TICKS(250));
        ui_chat_back();

        bool clean_step = false;
        if (i % 2 == 0) {
            /* Home → pause → фон 5 с → START resume → STOP close → фон 0.6 с */
            lv_home_app();
            vTaskDelay(pdMS_TO_TICKS(250));
            bool paused_clean = ui_closed_clean();
            vTaskDelay(pdMS_TO_TICKS(5000));
            lv_start_app(); /* для уже запущенного/paused приложения Brookesia делает processResume */
            bool resumed = wait_cond([]() {
                bool ok = false;
                return (g_app->_client != nullptr && g_app->_event_pump_timer != nullptr);
            }, 15000);
            lv_stop_app();
            vTaskDelay(pdMS_TO_TICKS(300));
            clean_step = paused_clean && resumed && ui_closed_clean();
        } else {
            /* Прямое закрытие через STOP (кнопка close/back в main) → фон 5 с */
            lv_stop_app();
            vTaskDelay(pdMS_TO_TICKS(300));
            clean_step = ui_closed_clean();
            vTaskDelay(pdMS_TO_TICKS(5000));
        }

        all_clean = all_clean && clean_step;
        mets[i].subs = mc_client_core_open_count();
        mets[i].clean = clean_step;
        mets[i].int_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        mets[i].psram_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        mets[i].tasks = (uint32_t)uxTaskGetNumberOfTasks();
        run_lv([&]() {
            lv_mem_monitor_t mm;
            lv_mem_monitor(&mm);
            mets[i].lv_free = mm.free_size;
            TaskHandle_t lvth = xTaskGetHandle("taskLVGL");
            mets[i].lv_hwm_bytes = lvth ? (uint32_t)uxTaskGetStackHighWaterMark(lvth) : 0;
        });
        ESP_LOGW(TAG, "UI3_CYCLE i=%d int_free=%lu psram_free=%lu lv_free=%lu tasks=%lu lv_hwm_bytes=%lu subs=%d clean=%d",
                 i, (unsigned long)mets[i].int_free, (unsigned long)mets[i].psram_free,
                 (unsigned long)mets[i].lv_free, (unsigned long)mets[i].tasks,
                 (unsigned long)mets[i].lv_hwm_bytes, mets[i].subs, (int)clean_step);
    }

    report("U28_30cycles_no_leftover_subs_or_timers", all_clean);
    /* Стабильность числа задач после прогрева (с 5-го цикла по 30-й) */
    uint32_t tmin = mets[5].tasks, tmax = mets[5].tasks;
    for (int i = 5; i < 30; i++) { if (mets[i].tasks < tmin) tmin = mets[i].tasks; if (mets[i].tasks > tmax) tmax = mets[i].tasks; }
    report("U29_30cycles_task_count_no_growth", (tmax - tmin) <= 1);

    /* Heap и lv_mem после прогрева: сравнение средних окон [5..9] и [25..29] + min */
    uint64_t s_int_a = 0, s_int_b = 0, s_lv_a = 0, s_lv_b = 0;
    for (int i = 5; i < 10; i++) { s_int_a += mets[i].int_free; s_lv_a += mets[i].lv_free; }
    for (int i = 25; i < 30; i++) { s_int_b += mets[i].int_free; s_lv_b += mets[i].lv_free; }
    int64_t d_int_avg = (int64_t)(s_int_b / 5) - (int64_t)(s_int_a / 5);
    int64_t d_lv_avg = (int64_t)(s_lv_b / 5) - (int64_t)(s_lv_a / 5);
    ESP_LOGW(TAG, "UI3_HEAP_SUMMARY d_int_avg=%lld d_lv_avg=%lld int_first=%lu int_last=%lu lv_first=%lu lv_last=%lu",
             (long long)d_int_avg, (long long)d_lv_avg, (unsigned long)mets[5].int_free,
             (unsigned long)mets[29].int_free, (unsigned long)mets[5].lv_free, (unsigned long)mets[29].lv_free);
    report("U30_internal_ram_no_monotonic_leak", d_int_avg > -8192 && d_lv_avg > -8192);

    /* Стек задач (байты HWM в IDF) — в отчёт DoD */
    ESP_LOGW(TAG, "UI3_STACK_HWM taskLVGL=%lu B mc_client_w=%lu B ui_test_task=%lu B",
             (unsigned long)mets[29].lv_hwm_bytes,
             (unsigned long)mc_client_service_worker_hwm_bytes(),
             (unsigned long)uxTaskGetStackHighWaterMark(NULL));

    lv_stop_app();
    vTaskDelay(pdMS_TO_TICKS(300));

    /* Не оставляем поднятого клиента теста или открытого UI — возвращаем приложение в обычный режим */
    ESP_LOGW(TAG, "UI3_SUMMARY pass=%u fail=%u", s_pass, s_fail);
    ESP_LOGW(TAG, "UI3_DONE");
}

static void ui_test_task_entry(void *arg)
{
    (void)arg;
    run_all_tests();
    vTaskDelete(NULL);
}


};

extern "C" void mc_ui_selftest_register(void *app_ptr, void *phone_ptr)
{
    g_app = static_cast<MeshCoreApp *>(app_ptr);
    g_phone = static_cast<ESP_Brookesia_Phone *>(phone_ptr);
    xTaskCreate(MeshCoreUiSelfTest::ui_test_task_entry, "mc_ui3_test", 20480, NULL, 3, NULL);
}

extern "C" void mc_ui_selftest_notify_s12_done(void)
{
    s_s12_done = true;
}

#else

#include "mc_ui_selftest.h"
extern "C" void mc_ui_selftest_register(void *app_ptr, void *phone_ptr) { (void)app_ptr; (void)phone_ptr; }
extern "C" void mc_ui_selftest_notify_s12_done(void) {}

#endif
