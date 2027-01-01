#include "mc_s4_store_test.h"

#include "sdkconfig.h"

#if defined(CONFIG_MESHOK_MC_TEST_FAULTS) && defined(CONFIG_MESHOK_MC_STAGE4_AUTOTEST)

#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_heap_caps.h"

#include "meshcore_storage.h"
#include "sleep_manager.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "s4_test";

#define S4_SANDBOX_DIR   "/sdcard/meshcore_v2_test"
#define S4_RTC_MAGIC     0x53344252u /* "S4BR" */
#define S4_RTC_VERSION   6u
#define S4_DONE_STEP     999u
#define S4_TOTAL_STEPS   24u

#define S4_BASE_APPEND_N   6
#define S4_BATCH_PER_STEP  5

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t step;
    uint32_t pass;
    uint32_t fail;
    uint32_t crash_missed;
    uint32_t base_contacts;
    uint32_t step_fail_code[25]; /* бит0 = post-crash проверка, бит1 = finish проверка */
    uint32_t crc;
} s4_rtc_t;

static s4_rtc_t s_rtc;
static const char *S4_STATE_PATH = "/sdcard/meshcore_v2_test/s4_state.bin";

static mc_message_t *g_msgs = NULL; /* PSRAM, 64 элемента — все тестовые чаты <= 64 записей */

static uint32_t rtc_crc_calc(const s4_rtc_t *r)
{
    const uint32_t *p = (const uint32_t *)r;
    uint32_t h = 0x9E3779B9u;
    for (size_t i = 0; i < (sizeof(s4_rtc_t) / sizeof(uint32_t)) - 1u; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static void rtc_save(void)
{
    s_rtc.magic = S4_RTC_MAGIC;
    s_rtc.version = S4_RTC_VERSION;
    s_rtc.crc = rtc_crc_calc(&s_rtc);
    /* Сохраняем состояние ДО включения TVF restart-хука, поэтому эта запись не влияет на счётчики crash-call */
    char tmp_p[96];
    snprintf(tmp_p, sizeof(tmp_p), "%s.tmp", S4_STATE_PATH);
    FILE *f = fopen(tmp_p, "wb");
    if (!f) return;
    size_t nw = fwrite(&s_rtc, 1, sizeof(s_rtc), f);
    fflush(f);
    int cc = fclose(f);
    if (nw == sizeof(s_rtc) && cc == 0) {
        remove(S4_STATE_PATH);
        rename(tmp_p, S4_STATE_PATH);
    } else {
        remove(tmp_p);
    }
}

static void rtc_load_from_file(void)
{
    memset(&s_rtc, 0, sizeof(s_rtc));
    FILE *f = fopen(S4_STATE_PATH, "rb");
    if (!f) return;
    size_t nr = fread(&s_rtc, 1, sizeof(s_rtc), f);
    fclose(f);
    if (nr != sizeof(s_rtc)) memset(&s_rtc, 0, sizeof(s_rtc));
}

static bool rtc_valid(void)
{
    return s_rtc.magic == S4_RTC_MAGIC && s_rtc.version == S4_RTC_VERSION &&
           s_rtc.crc == rtc_crc_calc(&s_rtc);
}

static void record_check(bool ok, const char *name)
{
    if (ok) {
        s_rtc.pass++;
        ESP_LOGW(TAG, "S4_CHECK %-40s PASS", name);
    } else {
        s_rtc.fail++;
        ESP_LOGE(TAG, "S4_CHECK %-40s FAIL", name);
    }
}

static void mk_pk(uint8_t *out32, uint32_t group, uint32_t idx)
{
    memset(out32, 0, 32);
    out32[0] = 0xA5u;
    out32[1] = (uint8_t)group;
    out32[2] = (uint8_t)idx;
    out32[3] = (uint8_t)(group ^ 0x5A);
    for (int i = 4; i < 32; i++) out32[i] = (uint8_t)(group + idx * 3u + (uint32_t)i);
}

static void clean_sandbox_dir(void)
{
    /* Строгий guard: работаем только с нашим изолированным каталогом. */
    if (strcmp(S4_SANDBOX_DIR, "/sdcard/meshcore_v2_test") != 0) return;
    const char *subs[4] = {"chat", "chan", "", "."};
    for (int s = 0; s < 4; s++) {
        char dpath[128];
        snprintf(dpath, sizeof(dpath), "%s/%s", S4_SANDBOX_DIR, subs[s]);
        DIR *d = opendir(dpath);
        if (!d) continue;
        struct dirent *e;
        char full[256];
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            snprintf(full, sizeof(full), "%s/%s", dpath, e->d_name);
            remove(full);
        }
        closedir(d);
        if (subs[s][0] == '.' || subs[s][0] == '\0') {
            /* после очистки подкаталогов — подкаталоги уже есть (создаёт set_base_dir), ничего лишнего */
        }
    }
}

static void switch_to_sandbox_v2(void)
{
    meshcore_storage_test_set_base_dir(S4_SANDBOX_DIR);
    meshcore_storage_test_reload_from_disk();
    meshcore_storage_test_enable_v2_mode(true);
}

/* Читает весь тестовый чат одним вызовом (limit <= MC_LOAD_STAGING_MAX = 64). */
static int read_whole_chat(bool is_dm, const uint8_t *pk, uint8_t slot, uint32_t expected_gen,
                           int *out_count, uint32_t *out_total, uint32_t *out_gen)
{
    uint32_t tot = 0, gen = 0;
    int n = meshcore_storage_query_chat_page_ex(is_dm, pk, slot, g_msgs, 64, 0, expected_gen,
                                                &tot, &gen, 15000);
    if (out_count) *out_count = (n >= 0) ? n : 0;
    if (out_total) *out_total = tot;
    if (out_gen) *out_gen = gen;
    return n;
}

/* Проверяет отсутствие дублей UID и seq и (для v2) ненулевые record_uid. */
static bool check_no_dups(int n, bool expect_v2_uids, uint32_t *out_uid_dups)
{
    uint32_t dups = 0;
    bool ok = (n >= 0);
    for (int i = 0; i < n; i++) {
        if (expect_v2_uids && g_msgs[i].record_uid == 0) ok = false;
        for (int j = i + 1; j < n; j++) {
            if (g_msgs[i].seq == g_msgs[j].seq) ok = false;
            if (g_msgs[i].record_uid != 0 && g_msgs[i].record_uid == g_msgs[j].record_uid) {
                ok = false;
                dups++;
            }
        }
    }
    if (out_uid_dups) *out_uid_dups = dups;
    return ok;
}

/* ---- Шаги 1-6: append crash на v2 DM чате k_append ---- */

static void append_item_fields(uint32_t step, uint32_t j, char *txt, size_t txt_sz, uint32_t *ts, uint32_t *req)
{
    snprintf(txt, txt_sz, "S4AP-s%lu-i%lu", (unsigned long)step, (unsigned long)j);
    *ts = 1700200000u + step * 100u + j;
    *req = 0xB0000000u + step * 16u + j;
}

static void step_append_issue_clean_batch(uint32_t step)
{
    uint8_t pk[32];
    mk_pk(pk, 1, 0);
    for (uint32_t j = 0; j < S4_BATCH_PER_STEP; j++) {
        char txt[48];
        uint32_t ts, req;
        append_item_fields(step, j, txt, sizeof(txt), &ts, &req);
        uint32_t seq = 0;
        meshcore_storage_append_outgoing_contact_ex(pk, NULL, txt, MC_MSG_STATUS_SENT, ts, req, &seq, NULL);
    }
}

/* ---- Проверки после сбоя для шагов 1..6 ---- */
static bool verify_append_after_crash(uint32_t step)
{
    uint8_t pk[32];
    mk_pk(pk, 1, 0);
    uint32_t expected_start = S4_BASE_APPEND_N + S4_BATCH_PER_STEP * (step - 1u);
    int n = 0;
    uint32_t tot = 0, gen = 0, dups = 0;
    int r = read_whole_chat(true, pk, 0, 0, &n, &tot, &gen);
    bool ok = (r >= 0) && (n == (int)tot) && (tot >= expected_start) && (tot <= expected_start + S4_BATCH_PER_STEP);
    ok = ok && check_no_dups(n, true, &dups);
    /* Первые expected_start записей — непрерывная серия seq 1..expected_start (ни одна старая не потеряна) */
    for (int i = 0; ok && i < n; i++) {
        if (g_msgs[i].seq != (uint32_t)(i + 1)) ok = false;
    }
    ESP_LOGW(TAG, "S4_BOOT_CHECK append step=%lu total=%lu (range %lu..%lu) uid_dups=%lu ok=%d",
             (unsigned long)step, (unsigned long)tot,
             (unsigned long)expected_start, (unsigned long)(expected_start + S4_BATCH_PER_STEP),
             (unsigned long)dups, (int)ok);
    return ok;
}

/* ---- Шаги 7-12: метаданные v2 crash ---- */

static void step_meta_issue_ops(uint32_t step)
{
    for (uint32_t j = 0; j < 8; j++) {
        uint8_t pk[32];
        mk_pk(pk, 0x40 + step, j);
        char nm[24];
        snprintf(nm, sizeof(nm), "M%lu_%lu", (unsigned long)step, (unsigned long)j);
        meshcore_storage_add_contact(pk, nm, 1, 1, -9);
    }
    meshcore_storage_flush_barrier(10000);
}

static bool verify_meta_after_crash(uint32_t step)
{
    bool ce = true, che = true;
    meshcore_storage_test_get_load_errors(&ce, &che);
    int ccnt = meshcore_storage_get_contact_count();
    int base_c = (s_rtc.base_contacts > 0) ? (int)s_rtc.base_contacts : 11;
    bool ok = (!ce && !che && ccnt >= base_c);
    /* Исходные контакты групп 1,2,3 должны оставаться */
    for (uint32_t g = 1; g <= 3; g++) {
        for (uint32_t i = 0; i < 6; i++) {
            if ((g == 1 && i > 0) || (g == 3 && i > 2)) continue;
            uint8_t pk[32];
            mk_pk(pk, g, i);
            if (!meshcore_storage_find_contact_by_key(pk, NULL, NULL)) ok = false;
        }
    }
    /* Все записи контактов в RAM корректны по структуре (никакой полусобранной записи) */
    int sample = (ccnt < 64) ? ccnt : 64;
    mc_contact_t tmp;
    for (int i = 0; i < sample; i++) {
        if (!meshcore_storage_copy_contact(i, &tmp)) { ok = false; break; }
        if (strnlen(tmp.name, sizeof(tmp.name)) == sizeof(tmp.name)) ok = false;
        uint8_t any = 0;
        for (int k = 0; k < 32; k++) any |= tmp.pub_key[k];
        if (any == 0) ok = false;
    }
    ESP_LOGW(TAG, "S4_BOOT_CHECK meta step=%lu contacts=%d ce=%d che=%d ok=%d",
             (unsigned long)step, ccnt, (int)ce, (int)che, (int)ok);
    return ok;
}

/* ---- Шаги 13-18: миграция v1 -> v2 crash ---- */

static void mig_chat_params(uint32_t mig_idx, uint8_t pk[32], uint32_t *ts_base)
{
    mk_pk(pk, 2, mig_idx); /* группа 2 = 6 контактов для миграции */
    *ts_base = 1700500000u + mig_idx * 1000u;
}

static bool verify_mig_chat_complete_v2(uint32_t mig_idx)
{
    uint8_t pk[32];
    uint32_t ts_base = 0;
    mig_chat_params(mig_idx, pk, &ts_base);
    int n = 0;
    uint32_t tot = 0, gen = 0;
    int r = read_whole_chat(true, pk, 0, 0, &n, &tot, &gen);
    bool ok = (r >= 0 && n == 10 && tot == 10);
    if (ok) ok = check_no_dups(n, true, NULL);
    char exp_txt[80];
    for (int i = 0; ok && i < 10; i++) {
        snprintf(exp_txt, sizeof(exp_txt), "V1FIX-%d-u%lu-%d", i, (unsigned long)(ts_base % 1000u), i);
        if (strcmp(g_msgs[i].text, exp_txt) != 0 || g_msgs[i].seq != (uint32_t)(i + 1)) ok = false;
    }
    /* last_read_seq по правилу (в): N=10, unread_v1=4 -> L = 5 -> last_read_seq = 6 */
    uint32_t exp_unread = 0;
    for (int i = 0; i < n; i++) if (!g_msgs[i].is_outgoing && g_msgs[i].seq > 6u) exp_unread++;
    mc_contact_t cafter;
    int pos = -1;
    bool found = meshcore_storage_find_contact_by_key(pk, &cafter, &pos);
    if (!found || cafter.unread_count != exp_unread) ok = false;
    if (found && pos >= 0) {
        uint32_t clrs[512] = {0};
        uint32_t chl[8] = {0};
        meshcore_storage_read_seqs_snapshot(clrs, chl);
        if (clrs[pos] != 6u) ok = false;
    }
    ESP_LOGW(TAG, "S4_MIG_CHECK mig=%lu n=%d tot=%lu ok=%d", (unsigned long)mig_idx, n, (unsigned long)tot, (int)ok);
    return ok;
}

static bool verify_mig_after_crash_any_state(uint32_t mig_idx)
{
    uint8_t pk[32];
    uint32_t ts_base = 0;
    mig_chat_params(mig_idx, pk, &ts_base);
    int n = 0;
    uint32_t tot = 0, gen = 0;
    int r = read_whole_chat(true, pk, 0, 0, &n, &tot, &gen);
    /* Допускается v1 (record_uid==0) или v2 (все record_uid!=0), но ровно N=10 исходных записей! */
    bool ok = (r >= 0 && n == 10 && tot == 10);
    bool has_uid = false;
    for (int i = 0; ok && i < 10; i++) {
        if (g_msgs[i].record_uid != 0) has_uid = true;
        char exp_txt[80];
        snprintf(exp_txt, sizeof(exp_txt), "V1FIX-%d-u%lu-%d", i, (unsigned long)(ts_base % 1000u), i);
        if (strcmp(g_msgs[i].text, exp_txt) != 0) ok = false;
        /* В v1 после миграции seq = i+1; в v1 исходном seq тоже msg_index+1 = i+1 */
        if (g_msgs[i].seq != (uint32_t)(i + 1)) ok = false;
    }
    if (has_uid && ok) ok = check_no_dups(n, true, NULL);
    ESP_LOGW(TAG, "S4_BOOT_CHECK mig-crash mig=%lu n=%d has_v2_uids=%d ok=%d", (unsigned long)mig_idx, n, (int)has_uid, (int)ok);
    return ok;
}

/* ---- Шаги 19-21: retention crash на каналах 5,6,7 ---- */
#define S4_RET_CUTOFF 1700601000u

static void populate_ret_channel(uint8_t slot)
{
    for (int i = 0; i < 20; i++) {
        char txt[40];
        snprintf(txt, sizeof(txt), "S4RET-ch%u-i%d", (unsigned)slot, i);
        uint32_t ts = (i < 10) ? (1700600000u + (uint32_t)i) : (1700602000u + (uint32_t)i);
        meshcore_storage_append_outgoing_channel_ex(slot, txt, MC_MSG_STATUS_SENT, ts,
                                                    0xC0000000u + (uint32_t)slot * 100u + (uint32_t)i, NULL, NULL);
    }
}

static bool verify_ret_after_crash(uint8_t slot)
{
    int n = 0;
    uint32_t tot = 0, gen = 0;
    int r = read_whole_chat(false, NULL, slot, 0, &n, &tot, &gen);
    bool ok = (r >= 0 && n == (int)tot);
    /* Либо 20 (коммит не дошёл), либо 10 (компакция завершена), seq сохраняются без перенумерации */
    if (ok) ok = check_no_dups(n, true, NULL);
    if (ok && tot == 20) {
        for (int i = 0; i < 20; i++) if (g_msgs[i].seq != (uint32_t)(i + 1)) ok = false;
    } else if (ok && tot == 10) {
        for (int i = 0; i < 10; i++) if (g_msgs[i].seq != (uint32_t)(i + 11)) ok = false;
    } else {
        ok = false;
    }
    ESP_LOGW(TAG, "S4_BOOT_CHECK retention-crash slot=%u total=%lu ok=%d", (unsigned)slot, (unsigned long)tot, (int)ok);
    return ok;
}

/* Запуск шага S: настраивает TVF esp_restart() и вызывает целевую операцию. */
static bool s_step_crashed_expected = false;

static void run_crash_operation(uint32_t step)
{
    vTaskDelay(pdMS_TO_TICKS(250)); /* даём USB-JTAG выгрузить лог предыдущей проверки */
    meshcore_storage_test_restart_clear();

    if (step >= 1 && step <= 6) {
        /* Выбираем разные типы операций и точки вызова */
        int op = 1; /* TVF_WRITE по умолчанию */
        uint32_t cn = 2;
        switch (step) {
            case 1: op = 1; cn = 1; break; /* WRITE в файле истории */
            case 2: op = 2; cn = 1; break; /* FFLUSH/FSYNC партии */
            case 3: op = 1; cn = 6; break; /* WRITE позже в серии сообщений */
            case 4: op = 3; cn = 1; break; /* CLOSE файла истории */
            case 5: op = 4; cn = 1; break; /* RENAME при сохранении meta contacts.bin */
            case 6: op = 2; cn = 5; break; /* FFLUSH на сохранении метаданных */
        }
        meshcore_storage_test_restart_set(op, cn);
        step_append_issue_clean_batch(step);
        meshcore_storage_test_restart_clear();
    } else if (step >= 7 && step <= 12) {
        int op = 1;
        uint32_t cn = 1;
        switch (step) {
            case 7: op = 1; cn = 2; break;  /* WRITE .tmp метаданных */
            case 8: op = 2; cn = 2; break;  /* FFLUSH/FSYNC метаданных */
            case 9: op = 4; cn = 1; break;  /* RENAME main->.bak */
            case 10: op = 4; cn = 2; break; /* RENAME .tmp->main */
            case 11: op = 3; cn = 2; break; /* CLOSE после сбоя окна */
            case 12: op = 1; cn = 5; break; /* WRITE поздний */
        }
        meshcore_storage_test_restart_set(op, cn);
        step_meta_issue_ops(step);
        meshcore_storage_test_restart_clear();
    } else if (step >= 13 && step <= 18) {
        uint32_t mig_idx = step - 13u;
        uint8_t pk[32];
        uint32_t ts_base = 0;
        mig_chat_params(mig_idx, pk, &ts_base);
        meshcore_storage_test_enable_v2_mode(true);
        int op = 1;
        uint32_t cn = 1;
        switch (step) {
            case 13: op = 1; cn = 3; break;  /* WRITE .v2tmp запись */
            case 14: op = 2; cn = 1; break;  /* FFLUSH .v2tmp перед верификацией */
            case 15: op = 4; cn = 2; break;  /* RENAME main->.v2bak_swap (после rename .v1bak) */
            case 16: op = 4; cn = 3; break;  /* RENAME .v2tmp->main (следующий rename после swap) */
            case 17: op = 1; cn = 12; break; /* WRITE внутри копирования .v1bak */
            case 18: op = 3; cn = 2; break;  /* CLOSE после записи .v2tmp/.v1bak */
        }
        meshcore_storage_test_restart_set(op, cn);
        mc_message_t *qbuf = g_msgs;
        uint32_t tot = 0, gen = 0;
        (void)meshcore_storage_query_chat_page_ex(true, pk, 0, qbuf, 10, 0, 0, &tot, &gen, 20000);
        meshcore_storage_test_restart_clear();
    } else if (step >= 19 && step <= 21) {
        uint8_t slot = (uint8_t)(5 + (step - 19u));
        int op = (step == 19) ? 1 : ((step == 20) ? 4 : 2);
        uint32_t cn = (step == 20) ? 1 : 2; /* slot 5: write, slot 6: rename main->.bak, slot 7: flush */
        meshcore_storage_test_restart_set(op, cn);
        (void)meshcore_storage_test_clean_retention_slot(slot, S4_RET_CUTOFF);
        meshcore_storage_test_restart_clear();
    } else if (step == 22 || step == 23) {
        uint8_t pk[32];
        mk_pk(pk, 3, step - 22u); /* g3: контакты 0 и 1 (в Phase A также сделаем базовые 12 сообщений) */
        for (int j = 0; j < 6; j++) {
            char txt[40];
            snprintf(txt, sizeof(txt), "S4FL-s%lu-i%d", (unsigned long)step, j);
            uint32_t req = 0xE0000000u + step * 64u + (uint32_t)j;
            meshcore_storage_append_outgoing_contact_ex(pk, NULL, txt, MC_MSG_STATUS_SENT,
                                                        1700800000u + step * 100u + (uint32_t)j, req, NULL, NULL);
        }
        meshcore_storage_test_restart_set((step == 22) ? 2 : 4, (step == 22) ? 3 : 1);
        meshcore_storage_flush_barrier(15000);
        meshcore_storage_test_restart_clear();
    } else if (step == 24) {
        uint8_t pk[32];
        mk_pk(pk, 3, 2); /* g3 контакт 2 — 12 базовых сообщений, проверяем clear crash */
        meshcore_storage_test_restart_set(4, 2); /* RENAME .tmp->main при clear */
        {
            /* Удаляем через публичный find + clear_contact_msgs на store_task */
            int cidx = -1;
            meshcore_storage_find_contact_by_key(pk, NULL, &cidx);
            if (cidx >= 0) meshcore_storage_clear_contact_msgs(cidx);
        }
        meshcore_storage_test_restart_clear();
    }

    /* Если esp_restart() не сработал внутри операции — фиксируем пропуск точки и всё равно перезапускаемся */
    uint32_t total_seen = meshcore_storage_test_restart_calls_seen(1) + meshcore_storage_test_restart_calls_seen(2) +
                          meshcore_storage_test_restart_calls_seen(3) + meshcore_storage_test_restart_calls_seen(4);
    ESP_LOGE(TAG, "S4_CRASH_HOOK_MISS step=%lu vfs_calls_seen=%lu — fallback esp_restart()",
             (unsigned long)step, (unsigned long)total_seen);
    s_rtc.fail++;
    s_rtc.crash_missed++;
    s_rtc.step = step; /* после перезапуска verify+finish выполнится для этого шага */
    rtc_save();
    esp_rom_delay_us(30000);
    esp_restart();
}

static void verify_and_finish_step(uint32_t step)
{
    bool ok = true;
    uint32_t fail_bits = 0;
    if (step >= 1 && step <= 6) {
        bool pre_ok = verify_append_after_crash(step);
        ok = pre_ok;
        if (!pre_ok) fail_bits |= 1u;
        step_append_issue_clean_batch(step); /* идемпотентный догон тех же 5 сообщений (те же request_id/ts) */
        uint8_t pk[32];
        mk_pk(pk, 1, 0);
        int n = 0;
        uint32_t tot = 0, gen = 0;
        read_whole_chat(true, pk, 0, 0, &n, &tot, &gen);
        uint32_t exp_final = S4_BASE_APPEND_N + S4_BATCH_PER_STEP * step;
        bool done_ok = (n == (int)exp_final && tot == exp_final) && check_no_dups(n, true, NULL);
        for (int i = 0; done_ok && i < n; i++) if (g_msgs[i].seq != (uint32_t)(i + 1)) done_ok = false;
        if (!done_ok) fail_bits |= 2u;
        ok = ok && done_ok;
        ESP_LOGW(TAG, "S4_FINISH append step=%lu final=%lu expected=%lu ok=%d",
                 (unsigned long)step, (unsigned long)tot, (unsigned long)exp_final, (int)done_ok);
    } else if (step >= 7 && step <= 12) {
        ok = verify_meta_after_crash(step);
        step_meta_issue_ops(step);
        for (uint32_t j = 0; j < 8; j++) {
            uint8_t pk[32];
            mk_pk(pk, 0x40 + step, j);
            if (!meshcore_storage_find_contact_by_key(pk, NULL, NULL)) ok = false;
        }
    } else if (step >= 13 && step <= 18) {
        uint32_t mig_idx = step - 13u;
        ok = verify_mig_after_crash_any_state(mig_idx);
        /* Чистый повтор ленивой миграции при включённом v2 флаге */
        meshcore_storage_test_enable_v2_mode(true);
        uint8_t pk[32];
        uint32_t ts_base = 0;
        mig_chat_params(mig_idx, pk, &ts_base);
        int n = 0; uint32_t tot = 0, gen = 0;
        read_whole_chat(true, pk, 0, 0, &n, &tot, &gen);
        bool after_ok = verify_mig_chat_complete_v2(mig_idx);
        ok = ok && after_ok && n == 10;
        (void)ts_base;
    } else if (step >= 19 && step <= 21) {
        uint8_t slot = (uint8_t)(5 + (step - 19u));
        ok = verify_ret_after_crash(slot);
        (void)meshcore_storage_test_clean_retention_slot(slot, S4_RET_CUTOFF);
        int n = 0; uint32_t tot = 0, gen = 0;
        read_whole_chat(false, NULL, slot, 0, &n, &tot, &gen);
        bool fin_ok = (n == 10 && tot == 10) && check_no_dups(n, true, NULL);
        for (int i = 0; fin_ok && i < 10; i++) if (g_msgs[i].seq != (uint32_t)(i + 11)) fin_ok = false;
        ok = ok && fin_ok;
    } else if (step == 22 || step == 23) {
        uint8_t pk[32];
        mk_pk(pk, 3, step - 22u);
        int n = 0; uint32_t tot = 0, gen = 0;
        read_whole_chat(true, pk, 0, 0, &n, &tot, &gen);
        /* 12 исходных базовых + 0..6 новых — ранее сохранённые не потеряны */
        ok = (n >= 12 && n <= 18 && n == (int)tot) && check_no_dups(n, true, NULL);
        for (int i = 0; ok && i < 12; i++) if (g_msgs[i].seq != (uint32_t)(i + 1)) ok = false;
    } else if (step == 24) {
        uint8_t pk[32];
        mk_pk(pk, 3, 2);
        int n = 0; uint32_t tot = 0, gen = 0;
        read_whole_chat(true, pk, 0, 0, &n, &tot, &gen);
        /* Clear crash: либо старая история целиком (12), либо чистый пустой v2 (0), никаких обрезков */
        ok = (n == (int)tot) && (tot == 0 || tot == 12);
        if (n > 0) ok = ok && check_no_dups(n, true, NULL);
    }

    if (!ok && fail_bits == 0) fail_bits = 1u;
    if (step < 25) s_rtc.step_fail_code[step] = fail_bits;
    char label[48];
    snprintf(label, sizeof(label), "step_%02lu_post_crash", (unsigned long)step);
    record_check(ok, label);
    rtc_save();
}

static void run_phase_a_and_prepare_base(void)
{
    memset(&s_rtc, 0, sizeof(s_rtc));
    s_rtc.step = 0;
    rtc_save();

    meshcore_storage_test_restart_clear();
    clean_sandbox_dir();
    meshcore_storage_test_set_base_dir(S4_SANDBOX_DIR);
    meshcore_storage_test_reload_from_disk();
    meshcore_storage_test_enable_v2_mode(true);

    uint8_t pk[32];
    /* Группа 1: контакт 0 — чат append crash */
    mk_pk(pk, 1, 0);
    meshcore_storage_add_contact(pk, "S4_AppendDM", 1, 1, -7);

    /* Группа 2: 6 контактов миграции */
    for (uint32_t i = 0; i < 6; i++) {
        uint32_t tsb = 0;
        mig_chat_params(i, pk, &tsb);
        meshcore_storage_add_contact(pk, "S4_MigDM", 1, 1, -7);
        /* Пишем v1 историю напрямую (флаг миграции не влияет на тестовый writer v1) */
        int wrc = meshcore_storage_test_write_v1_chat(true, pk, 0, 10, tsb, 4);
        char lbl[40];
        snprintf(lbl, sizeof(lbl), "phaseA_v1_fixture_%lu", (unsigned long)i);
        record_check(wrc == 0, lbl);
    }
    /* Группа 3: 3 контакта (0,1 — шаги 22/23 flush; 2 — шаг 24 clear) */
    for (uint32_t i = 0; i < 3; i++) {
        mk_pk(pk, 3, i);
        meshcore_storage_add_contact(pk, "S4_FlushDM", 1, 1, -7);
        if (i == 2) {
            for (int m = 0; m < 12; m++) {
                char txt[40];
                snprintf(txt, sizeof(txt), "S4CLR-base-%d", m);
                meshcore_storage_append_outgoing_contact_ex(pk, NULL, txt, MC_MSG_STATUS_SENT,
                                                            1700700000u + (uint32_t)m, 0xD1000000u + (uint32_t)m, NULL, NULL);
            }
        } else {
            for (int m = 0; m < 12; m++) {
                char txt[40];
                snprintf(txt, sizeof(txt), "S4FL-base-%d", m);
                meshcore_storage_append_outgoing_contact_ex(pk, NULL, txt, MC_MSG_STATUS_SENT,
                                                            1700710000u + (uint32_t)m, 0xD2000000u + i * 100u + (uint32_t)m, NULL, NULL);
            }
        }
    }

    ESP_LOGW(TAG, "S4A progress: contacts written, starting base messages");
    /* Базовые 6 сообщений в v2 чате append-контакта */
    mk_pk(pk, 1, 0);
    for (int i = 0; i < S4_BASE_APPEND_N; i++) {
        char txt[40];
        snprintf(txt, sizeof(txt), "S4AP-base-%d", i);
        meshcore_storage_append_outgoing_contact_ex(pk, NULL, txt, MC_MSG_STATUS_SENT,
                                                    1700100000u + (uint32_t)i, 0xA0000000u + (uint32_t)i, NULL, NULL);
    }

    /* Каналы: 4 для общих проверок, 5/6/7 для retention шагов */
    for (uint8_t slot = 4; slot <= 7; slot++) {
        uint8_t psk[16];
        memset(psk, 0x10 + slot, sizeof(psk));
        char nm[16];
        snprintf(nm, sizeof(nm), "S4Ch%u", (unsigned)slot);
        meshcore_storage_set_channel(slot, nm, psk, 16);
    }
    populate_ret_channel(5);
    populate_ret_channel(6);
    populate_ret_channel(7);

    ESP_LOGW(TAG, "S4A progress: base fixtures ready, running checks");
    /* --- Проверки Phase A --- */
    int n = 0; uint32_t tot = 0, gen1 = 0;
    uint8_t base_pk0[32];
    mk_pk(base_pk0, 1, 0);
    int r = read_whole_chat(true, base_pk0, 0, 0, &n, &tot, &gen1);
    record_check(r == 6 && tot == 6 && check_no_dups(n, true, NULL), "phaseA_append_base_v2_seq_1_6");

    /* Идемпотентность одинакового (request_id, timestamp) для исходящего — в ОТДЕЛЬНОМ контакте,
     * чтобы не менять базовое число сообщений в чате append-crash шагов 1..6. */
    uint8_t dedup_pk[32];
    mk_pk(dedup_pk, 4, 5);
    meshcore_storage_add_contact(dedup_pk, "S4_DedupStatus", 1, 1, -7);
    uint32_t s_a = 0, s_b = 0;
    uint64_t u_a = 0, u_b = 0;
    meshcore_storage_append_outgoing_contact_ex(dedup_pk, NULL, "S4-dedup-once", MC_MSG_STATUS_SENT,
                                                1700111111u, 0xDEAD1111u, &s_a, &u_a);
    meshcore_storage_append_outgoing_contact_ex(dedup_pk, NULL, "S4-dedup-once", MC_MSG_STATUS_SENT,
                                                1700111111u, 0xDEAD1111u, &s_b, &u_b);
    int n2 = 0; uint32_t tot2 = 0, g2 = 0;
    read_whole_chat(true, dedup_pk, 0, 0, &n2, &tot2, &g2);
    record_check(s_a == s_b && u_a == u_b && u_a != 0 && tot2 == 1, "phaseA_outgoing_idempotent_request_id");

    /* Ленивая миграция v1 чата группы 2 (индекс 0) проверяется НЕ здесь — его история нужна для шага 13!
     * Проверим миграцию на отдельном контакте группы 4: */
    uint8_t mig_test_pk[32];
    mk_pk(mig_test_pk, 4, 0);
    meshcore_storage_add_contact(mig_test_pk, "S4_MigRuleTest", 1, 1, -7);
    /* N=10, unread=4, is_out = (i%3==1) -> сделаем проверку правила last_read_seq = L+1 через метаданные/страницу */
    meshcore_storage_test_write_v1_chat(true, mig_test_pk, 0, 10, 1700900000u, 4);
    /* После write_v1_chat aux->fmt_v2 = 0, но s_migrate_v2_runtime=true — первый query мигрирует */
    int mr = read_whole_chat(true, mig_test_pk, 0, 0, &n, &tot, &gen1);
    bool mig_ok = (mr == 10 && tot == 10) && check_no_dups(n, true, NULL);
    /* N=10, unread_v1=4, lri = 9-4 = 5 -> last_read_seq = 6; непрочитанные входящие = count(!out && seq>6) */
    uint32_t exp_ur = 0;
    for (int i = 0; mig_ok && i < 10; i++) {
        if (g_msgs[i].seq != (uint32_t)(i + 1) || g_msgs[i].record_uid == 0) mig_ok = false;
        if (!g_msgs[i].is_outgoing && g_msgs[i].seq > 6u) exp_ur++;
    }
    mc_contact_t c_after;
    bool cfound = meshcore_storage_find_contact_by_key(mig_test_pk, &c_after, NULL);
    record_check(mig_ok && cfound && c_after.total_msgs == 10 && c_after.unread_count == exp_ur,
                 "phaseA_lazy_migrate_seq_and_unread_rule");

    /* update_status по record_uid на записи v2 */
    int nn = 0; uint32_t tt = 0, gg = 0;
    read_whole_chat(true, dedup_pk, 0, 0, &nn, &tt, &gg);
    bool found_dedup = false;
    uint64_t target_uid = 0;
    uint32_t target_seq = 0;
    for (int i = 0; i < nn; i++) {
        if (strcmp(g_msgs[i].text, "S4-dedup-once") == 0) { found_dedup = true; target_uid = g_msgs[i].record_uid; target_seq = g_msgs[i].seq; }
    }
    esp_err_t uerr = meshcore_storage_update_message_status(dedup_pk, 0, true, target_uid, target_seq, MC_MSG_STATUS_FAILED);
    meshcore_storage_test_reload_from_disk(); /* сбрасывает кэш индексов — чтение идёт с диска */
    meshcore_storage_test_enable_v2_mode(true);
    read_whole_chat(true, dedup_pk, 0, 0, &nn, &tt, &gg);
    bool st_ok = false;
    for (int i = 0; i < nn; i++) {
        if (g_msgs[i].record_uid == target_uid) st_ok = (g_msgs[i].status == MC_MSG_STATUS_FAILED);
    }
    record_check(found_dedup && uerr == ESP_OK && st_ok, "phaseA_update_status_persisted_on_sd");

    /* Retention v2 на канале 4: 5 старых + 5 новых, seq без перенумерации и CURSOR_STALE */
    for (int i = 0; i < 10; i++) {
        uint32_t ts = (i < 5) ? (1700300000u + (uint32_t)i) : (1700390000u + (uint32_t)i);
        char txt[32];
        snprintf(txt, sizeof(txt), "S4CH4-item-%d", i);
        meshcore_storage_append_outgoing_channel_ex(4, txt, MC_MSG_STATUS_SENT, ts, 0x44000000u + (uint32_t)i, NULL, NULL);
    }
    uint32_t c4_gen1 = 0, c4_tot1 = 0, c4_cnt1 = 0;
    uint16_t dummy_cnt = 0; (void)dummy_cnt;
    {
        uint32_t tot = 0, gen = 0;
        int rc0 = meshcore_storage_query_chat_page_ex(false, NULL, 4, g_msgs, 64, 0, 0, &tot, &gen, 10000);
        (void)rc0;
        c4_gen1 = gen; c4_tot1 = tot; c4_cnt1 = (uint32_t)tot;
    }
    int rem = meshcore_storage_test_clean_retention_slot(4, 1700350000u);
    uint32_t c4_gen_after = 0, c4_tot_after = 0;
    int stale_rc = meshcore_storage_query_chat_page_ex(false, NULL, 4, g_msgs, 64, 0, c4_gen1, &c4_tot_after, &c4_gen_after, 10000);
    int fresh_n = meshcore_storage_query_chat_page_ex(false, NULL, 4, g_msgs, 64, 0, 0, &c4_tot_after, &c4_gen_after, 10000);
    bool ret_ok = (rem == 5) && (stale_rc == -3) && (c4_gen_after != c4_gen1) &&
                  (fresh_n == 5) && (c4_tot1 == 10);
    if (ret_ok) {
        /* Оставшиеся 5 имеют seq = 6..10 (не перенумерованы в 1..5!) */
        for (int i = 0; i < 5; i++) if (g_msgs[i].seq != (uint32_t)(i + 6)) ret_ok = false;
    }
    record_check(ret_ok, "phaseA_retention_no_renumber_and_cursor_stale");
    (void)c4_cnt1;

    /* Удаление контакта через .deleting с сохранением метаданных */
    uint8_t del_pk[32];
    mk_pk(del_pk, 4, 9);
    meshcore_storage_add_contact(del_pk, "S4_DeleteMe", 1, 1, -7);
    for (int i = 0; i < 3; i++) {
        meshcore_storage_append_outgoing_contact_ex(del_pk, NULL, "todelete", MC_MSG_STATUS_SENT, 1700333000u + (uint32_t)i, 0x4400u + (uint32_t)i, NULL, NULL);
    }
    meshcore_storage_remove_contact_by_key(del_pk);
    meshcore_storage_test_reload_from_disk();
    meshcore_storage_test_enable_v2_mode(true);
    bool still_there = meshcore_storage_find_contact_by_key(del_pk, NULL, NULL);
    record_check(!still_there, "phaseA_remove_contact_deleting_clean");

    /* Возвращаем ключи миграционных чатов 0..5 в гарантированно v1 состояние для Phase B:
     * (мы мигрировали только индекс 0? Нет — мигрировали отдельный mig_test_pk группы 4, mig_idx 0..5 не тронуты!) */
    for (uint32_t i = 0; i < 6; i++) {
        uint8_t mpk[32];
        uint32_t tsb = 0;
        mig_chat_params(i, mpk, &tsb);
        /* Проверим формат через query при выключенной миграции */
        meshcore_storage_test_enable_v2_mode(false);
        uint32_t t1 = 0, g1x = 0;
        int n1 = meshcore_storage_query_chat_page_ex(true, mpk, 0, g_msgs, 64, 0, 0, &t1, &g1x, 10000);
        if (!(n1 == 10 && g_msgs[0].record_uid == 0)) {
            (void)meshcore_storage_test_write_v1_chat(true, mpk, 0, 10, tsb, 4);
        }
    }
    meshcore_storage_test_enable_v2_mode(true);

    s_rtc.base_contacts = (uint32_t)meshcore_storage_get_contact_count();
    s_rtc.step = 1; /* следующий boot обрабатывает шаг 1 после esp_restart() */
    rtc_save();

    ESP_LOGW(TAG, "S4A_SUMMARY pass=%lu fail=%lu — starting Phase B 24 esp_restart() steps",
             (unsigned long)s_rtc.pass, (unsigned long)s_rtc.fail);
}

void mc_s4_store_test_boot_hook(void)
{
    if (!meshcore_storage_is_inited()) return;
    sleep_set_auto_timeout(0);

    if (!g_msgs) {
        g_msgs = (mc_message_t *)heap_caps_calloc(64, sizeof(mc_message_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!g_msgs) {
            ESP_LOGE(TAG, "Failed to allocate PSRAM test buffer");
            return;
        }
    }

    rtc_load_from_file();
    if (!rtc_valid()) {
        run_phase_a_and_prepare_base();
        if (s_rtc.fail > 0) {
            s_rtc.step = S4_DONE_STEP;
            rtc_save();
            ESP_LOGE(TAG, "S4_ALL_SUMMARY pass=%lu fail=%lu (Phase A failed, Phase B skipped)",
                     (unsigned long)s_rtc.pass, (unsigned long)s_rtc.fail);
            ESP_LOGW(TAG, "S4_TEST_DONE");
            return;
        }
        /* Сразу выполняем шаг 1 (он вызовет esp_restart() внутри I/O) */
        run_crash_operation(1);
        return;
    }

    if (s_rtc.step >= 1 && s_rtc.step <= S4_TOTAL_STEPS) {
        uint32_t cur_step = s_rtc.step;
        /* Переключаемся на sandbox v2 (после перезагрузки init грузил дефолтный каталог) */
        switch_to_sandbox_v2();

        /* Проверяем post-crash состояние и доводим шаг до чистого состояния */
        verify_and_finish_step(cur_step);

        if (cur_step < S4_TOTAL_STEPS) {
            s_rtc.step = cur_step + 1u;
            rtc_save();
            run_crash_operation(cur_step + 1u);
            return;
        } else {
            s_rtc.step = S4_DONE_STEP;
            rtc_save();
            meshcore_storage_test_restart_clear();
            /* Возвращаем боевой каталог в RAM, песочница остаётся на SD */
            meshcore_storage_test_set_base_dir("/sdcard/meshcore");
            meshcore_storage_test_reload_from_disk();
            ESP_LOGW(TAG, "S4_ALL_SUMMARY pass=%lu fail=%lu crashes_target=%u crash_missed=%lu",
                     (unsigned long)s_rtc.pass, (unsigned long)s_rtc.fail,
                     (unsigned)S4_TOTAL_STEPS, (unsigned long)s_rtc.crash_missed);
            for (uint32_t si = 1; si <= S4_TOTAL_STEPS; si++) {
                if (s_rtc.step_fail_code[si] != 0) {
                    ESP_LOGE(TAG, "S4_STEP_FAIL_DETAIL step=%lu code=0x%lx",
                             (unsigned long)si, (unsigned long)s_rtc.step_fail_code[si]);
                }
            }
            ESP_LOGW(TAG, "S4_TEST_DONE");
            return;
        }
    }

    /* step == S4_DONE_STEP — тест уже пройден на этом RTC-сеансе, не повторяем */
    ESP_LOGI(TAG, "S4 test already completed for this RTC session (step=%lu)", (unsigned long)s_rtc.step);
}

#else

void mc_s4_store_test_boot_hook(void) {}

#endif
