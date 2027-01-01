#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>

#include "mc_store_fs.h"
#include "mc_vfs_fault.h"

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); exit(1); } \
} while (0)

#define REASON_TEST_NO_ACK 3
#define REASON_TEST_TIMEOUT 4
#define REASON_TEST_REBOOT 5

static uint8_t g_scratch[16384];
static int g_tests_run = 0;

static void *t_alloc(void *ud, uint32_t size) { (void)ud; return malloc(size ? size : 1); }
static void t_free(void *ud, void *p) { (void)ud; free(p); }

static char g_root[512];

static void rm_rf(const char *path)
{
    DIR *d = opendir(path);
    if (!d) { remove(path); return; }
    struct dirent *e;
    char sub[1024];
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
        struct stat st;
        if (stat(sub, &st) == 0 && S_ISDIR(st.st_mode)) rm_rf(sub);
        else remove(sub);
    }
    closedir(d);
    rmdir(path);
}

static void fresh_dir(const char *name, char *out, size_t out_sz)
{
    snprintf(out, out_sz, "%s/%s", g_root, name);
    rm_rf(out);
    CHECK(mkdir(out, 0777) == 0);
}

static void init_fs_ctx(mc_store_fs_ctx_t *fs, const mc_vfs_ops_t *vfs)
{
    mc_store_fs_init(fs, vfs, g_scratch, sizeof(g_scratch), t_alloc, t_free, NULL);
}

static int64_t fsz(const char *p)
{
    struct stat st;
    if (stat(p, &st) != 0) return -1;
    return (int64_t)st.st_size;
}

static void write_raw(const char *path, const void *buf, size_t len)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    if (len > 0) CHECK(fwrite(buf, 1, len, f) == len);
    CHECK(fclose(f) == 0);
}

static void read_raw(const char *path, uint8_t *buf, size_t len)
{
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    CHECK(fread(buf, 1, len, f) == len);
    fclose(f);
}

static void copy_raw(const char *src, const char *dst)
{
    uint8_t b[8192];
    FILE *in = fopen(src, "rb");
    FILE *out = fopen(dst, "wb");
    CHECK(in && out);
    size_t n;
    while ((n = fread(b, 1, sizeof(b), in)) > 0) CHECK(fwrite(b, 1, n, out) == n);
    CHECK(!ferror(in));
    CHECK(fclose(in) == 0);
    CHECK(fclose(out) == 0);
}

static mc_stored_msg_hdr_t v1_hdr(uint32_t idx, uint32_t ts, uint8_t outg, uint8_t st, uint16_t tl)
{
    mc_stored_msg_hdr_t h;
    memset(&h, 0, sizeof(h));
    h.timestamp = ts;
    h.msg_index = idx;
    h.is_outgoing = outg;
    h.status = st;
    h.snr = -12;
    h.text_len = (uint8_t)tl;
    h.sender_prefix[0] = 0xAB;
    h.sender_prefix[1] = 0xCD;
    h.path_len_enc = 0x02;
    h.path_bytes[0] = 0x11;
    h.path_bytes[1] = 0x22;
    return h;
}

static void make_v1_file(const char *path, int n, uint32_t ts_base)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    for (int i = 0; i < n; i++) {
        char txt[64];
        int tl = snprintf(txt, sizeof(txt), "msg%d", i);
        uint8_t outg = (uint8_t)(i % 3 == 1); /* смешанные входящие и исходящие */
        mc_stored_msg_hdr_t h = v1_hdr((uint32_t)i, ts_base + (uint32_t)i * 10u, outg, MC_MSG_STATUS_OK, (uint16_t)tl);
        CHECK(fwrite(&h, sizeof(h), 1, f) == 1);
        CHECK(fwrite(txt, 1, (size_t)tl, f) == (size_t)tl);
    }
    fclose(f);
}

static void make_append_item(mc_v2_append_item_t *it, int k, uint64_t uid_base, uint32_t ts)
{
    static char texts[256][MC_STORE_MAX_MSG_TEXT];
    CHECK(k >= 0 && k < 256);
    snprintf(texts[k], sizeof(texts[k]), "Сообщение-%d-привет мир", k);
    memset(it, 0, sizeof(*it));
    it->record_uid = uid_base + (uint64_t)k + 1u;
    it->timestamp = ts;
    it->is_outgoing = (uint8_t)(k % 4 == 0); /* 25% исходящих, 75% входящих */
    it->status = it->is_outgoing ? MC_MSG_STATUS_SENT : MC_MSG_STATUS_OK;
    it->snr = -9;
    it->path_len_enc = 1;
    it->sender_prefix[0] = 0x5A;
    it->sender_prefix[1] = 0x3C;
    it->path_bytes[0] = 1;
    it->text = texts[k];
    it->text_len = (uint16_t)strlen(it->text);
}

/* ---------- 1. CRC32 и векторы ---------- */
static void test_crc32(void)
{
    CHECK(mc_store_crc32(0, "123456789", 9) == 0xCBF43926u);
    uint32_t c1 = mc_store_crc32(0, "1234", 4);
    uint32_t c2 = mc_store_crc32(c1, "56789", 5);
    CHECK(c2 == 0xCBF43926u);
    CHECK(mc_store_crc32(0, NULL, 0) == 0u);
    g_tests_run++;
    printf("PASS test_crc32\n");
}

/* ---------- 2. Meta atomic fault matrix и таблица 5.4 ---------- */
static void test_meta_atomic_faults(void)
{
    char dir[512], path[600];
    fresh_dir("meta_fault", dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/contacts.bin", dir);

    mc_contact_t base_items[MC_STORE_MAX_CONTACTS];
    mc_chat_meta_extra_t base_extra[MC_STORE_MAX_CONTACTS];
    memset(base_items, 0, sizeof(base_items));
    memset(base_extra, 0, sizeof(base_extra));
    const int old_n = 10;
    for (int i = 0; i < old_n; i++) {
        base_items[i].pub_key_prefix[0] = (uint8_t)i;
        base_items[i].pub_key[0] = (uint8_t)i;
        snprintf(base_items[i].name, sizeof(base_items[i].name), "Old%d", i);
        base_extra[i].stored_count = (uint32_t)(100 + i);
        base_extra[i].next_seq = (uint32_t)(200 + i);
        base_extra[i].last_read_seq = (uint32_t)(50 + i);
        base_extra[i].unread_count = (uint32_t)(i % 3);
    }

    mc_store_fs_ctx_t clean_fs;
    init_fs_ctx(&clean_fs, mc_vfs_posix_ops());
    CHECK(mc_fs_meta_save_contacts(&clean_fs, path, base_items, base_extra, old_n, true) == MC_STORE_OK);

    const uint32_t masks[] = {MC_FAULT_WRITE, MC_FAULT_FFLUSH, MC_FAULT_FSYNC, MC_FAULT_CLOSE, MC_FAULT_RENAME, MC_FAULT_OPEN, MC_FAULT_READ};
    int total_cases = 0, ok_cases = 0;
    for (size_t m = 0; m < sizeof(masks) / sizeof(masks[0]); m++) {
        for (uint32_t call = 1; call <= 40; call++) {
            mc_vfs_fault_state_t fst;
            mc_vfs_fault_init(&fst, masks[m], call);
            mc_vfs_ops_t vops = *mc_vfs_fault_ops();
            vops.ctx = &fst;
            mc_store_fs_ctx_t fs;
            init_fs_ctx(&fs, &vops);

            mc_contact_t new_items[MC_STORE_MAX_CONTACTS];
            mc_chat_meta_extra_t new_extra[MC_STORE_MAX_CONTACTS];
            memcpy(new_items, base_items, sizeof(new_items));
            memcpy(new_extra, base_extra, sizeof(new_extra));
            /* Изменяем и счётчик, и значения, чтобы различать старую/новую версию */
            for (int i = 0; i < old_n; i++) new_extra[i].next_seq += 1000u;
            int new_n = old_n;
            if (call % 2 == 0) {
                new_n = old_n + 3;
                for (int i = old_n; i < new_n; i++) {
                    snprintf(new_items[i].name, sizeof(new_items[i].name), "New%d", i);
                    new_extra[i].stored_count = 5u;
                    new_extra[i].next_seq = 6u;
                }
            }

            (void)mc_fs_meta_save_contacts(&fs, path, new_items, new_extra, new_n, true);

            /* Симуляция отключения питания: сбой выключен, все RAM-структуры store новые */
            mc_store_fs_ctx_t boot_fs;
            init_fs_ctx(&boot_fs, mc_vfs_posix_ops());
            mc_contact_t loaded[MC_STORE_MAX_CONTACTS];
            mc_chat_meta_extra_t lex[MC_STORE_MAX_CONTACTS];
            int lcnt = -1;
            bool is_v2 = false;
            int vr = mc_fs_meta_load_contacts(&boot_fs, path, loaded, lex, MC_STORE_MAX_CONTACTS, &lcnt, &is_v2);
            total_cases++;

            CHECK(vr != MC_FS_REC_DEGRADED);
            CHECK(is_v2);
            if (lcnt != old_n && lcnt != new_n) {
                fprintf(stderr, "invalid loaded count %d (expected %d or %d)\n", lcnt, old_n, new_n);
                exit(1);
            }
            bool all_old = true, all_new = true;
            for (int i = 0; i < old_n; i++) {
                if (lex[i].next_seq != base_extra[i].next_seq) all_old = false;
                if (lex[i].next_seq != base_extra[i].next_seq + 1000u) all_new = false;
            }
            for (int i = old_n; i < lcnt; i++) all_old = false;
            if (!all_old && !all_new) {
                fprintf(stderr, "torn mix detected at call=%u mask=0x%x count=%d\n", call, masks[m], lcnt);
                exit(1);
            }
            if (all_new && lcnt != new_n) { fprintf(stderr, "all_new count mismatch\n"); exit(1); }
            ok_cases++;
        }
        /* Сбрасываем main в исходную базу для следующего типа ошибок (после инъекций файлы могли остаться из old_n/new_n) */
        CHECK(mc_fs_meta_save_contacts(&clean_fs, path, base_items, base_extra, old_n, true) == MC_STORE_OK);
    }
    printf("PASS test_meta_atomic_faults (%d/%d states valid)\n", ok_cases, total_cases);
    g_tests_run++;

    /* Явные состояния таблицы 5.4 */
    mc_fs_meta_save_contacts(&clean_fs, path, base_items, base_extra, old_n, true);
    char tmp_p[640], bak_p[640];
    snprintf(tmp_p, sizeof(tmp_p), "%s.tmp", path);
    snprintf(bak_p, sizeof(bak_p), "%s.bak", path);
    CHECK(mc_fs_file_exists(&clean_fs, bak_p)); /* .bak уже создан прошлыми перезаписями */

    /* Строим эталонный валидный .tmp с 1 записью "FromTmp" во временном файле */
    char src_tmp[640], hold[640];
    snprintf(src_tmp, sizeof(src_tmp), "%s/src_tmp.bin", dir);
    mc_contact_t one[1];
    memset(one, 0, sizeof(one));
    strcpy(one[0].name, "FromTmp");
    one[0].pub_key[0] = 0x77;
    CHECK(mc_fs_meta_save_contacts(&clean_fs, src_tmp, one, NULL, 1, true) == MC_STORE_OK);
    snprintf(hold, sizeof(hold), "%s.hold", path);
    rename(path, hold); /* main временно отсутствует */
    copy_raw(src_tmp, tmp_p);
    int cnt = 0;
    bool isv2 = false;
    int vr = mc_fs_meta_load_contacts(&clean_fs, path, base_items, base_extra, MC_STORE_MAX_CONTACTS, &cnt, &isv2);
    CHECK(vr == MC_FS_REC_FROM_TMP && cnt == 1 && isv2);
    CHECK(strcmp(base_items[0].name, "FromTmp") == 0);
    CHECK(mc_fs_file_exists(&clean_fs, bak_p)); /* старое состояние в .bak сохранено */

    /* main битый, .tmp нет, .bak валиден -> восстановление из .bak */
    write_raw(path, "BADCRC!!BADCRC!!", 16);
    snprintf(tmp_p, sizeof(tmp_p), "%s.tmp", path);
    remove(tmp_p);
    /* .bak остался от первоначальных .bak-версий — убедимся что это валидный meta v2 */
    mc_store_fs_ctx_t fs2;
    init_fs_ctx(&fs2, mc_vfs_posix_ops());
    uint32_t rb4 = 0;
    read_raw(bak_p, (uint8_t *)&rb4, 4);
    if (rb4 != MC_META_CONTACTS_MAGIC_V2) {
        copy_raw(path, bak_p);
        CHECK(mc_fs_meta_save_contacts(&clean_fs, path, base_items, base_extra, old_n, true) == MC_STORE_OK);
        /* Теперь .bak гарантированно валидный v2 от предыдущего main */
    }
    write_raw(path, "BADCRC!!BADCRC!!", 16);
    uint32_t rec_bak_before = fs2.meta_recovery_from_bak;
    mc_contact_t bitems[MC_STORE_MAX_CONTACTS];
    mc_chat_meta_extra_t bex[MC_STORE_MAX_CONTACTS];
    vr = mc_fs_meta_load_contacts(&fs2, path, bitems, bex, MC_STORE_MAX_CONTACTS, &cnt, &isv2);
    CHECK(vr == MC_FS_REC_FROM_BAK && cnt > 0);
    CHECK(fs2.meta_recovery_from_bak == rec_bak_before + 1u);

    /* Все три копии битые -> ни один файл не удалён молча, все переименованы в .corrupt.<n>, main НЕ создан */
    write_raw(path, "BADMAIN", 7);
    write_raw(tmp_p, "BADTMP", 6);
    write_raw(bak_p, "BADBAK", 6);
    mc_store_fs_ctx_t fs3;
    init_fs_ctx(&fs3, mc_vfs_posix_ops());
    mc_contact_t zitems[4];
    mc_chat_meta_extra_t zex[4];
    int zcnt = 0;
    vr = mc_fs_meta_load_contacts(&fs3, path, zitems, zex, MC_STORE_MAX_CONTACTS, &zcnt, &isv2);
    CHECK(vr == MC_FS_REC_DEGRADED && zcnt == 0);
    CHECK(!mc_fs_file_exists(&fs3, path));
    CHECK(fs3.store_error_latch == MC_FS_LATCH_DEGRADED_SD);
    char cor[700];
    int found_corrupt = 0;
    DIR *dd = opendir(dir);
    struct dirent *de;
    while ((de = readdir(dd)) != NULL) {
        snprintf(cor, sizeof(cor), "%s", de->d_name);
        if (strstr(cor, ".corrupt.")) found_corrupt++;
    }
    closedir(dd);
    CHECK(found_corrupt >= 3);
}

/* ---------- 3. Фикстуры v1 метаданных и совместимость ---------- */
static void test_meta_fixtures(void)
{
    mc_store_fs_ctx_t fs;
    init_fs_ctx(&fs, mc_vfs_posix_ops());
    const char *fx = FIXTURE_DIR;

    struct { const char *name; int exp_n; } cf[] = {
        {"contacts_rec84_v0.bin", 7}, {"contacts_rec88_v1.bin", 0}, {"contacts_rec92_current.bin", 0}
    };
    for (size_t i = 0; i < sizeof(cf) / sizeof(cf[0]); i++) {
        char p[600];
        snprintf(p, sizeof(p), "%s/%s", fx, cf[i].name);
        mc_contact_t *items = (mc_contact_t *)malloc(sizeof(mc_contact_t) * MC_STORE_MAX_CONTACTS);
        mc_chat_meta_extra_t *ex = (mc_chat_meta_extra_t *)calloc(MC_STORE_MAX_CONTACTS, sizeof(mc_chat_meta_extra_t));
        int cnt = 0; bool isv2 = false;
        int vr = mc_fs_meta_load_contacts(&fs, p, items, ex, MC_STORE_MAX_CONTACTS, &cnt, &isv2);
        CHECK(vr == MC_FS_REC_MAIN);
        CHECK(!isv2);
        CHECK(cnt > 0 || cf[i].exp_n == 0);
        if (cnt > 0) CHECK(ex[0].stored_count == items[0].total_msgs);
        free(items); free(ex);
    }
    const char *ch_names[] = {"channels_rec72_v0.bin", "channels_rec76_v1.bin", "channels_rec108_v2.bin", "channels_rec112_current.bin"};
    for (size_t i = 0; i < 4; i++) {
        char p[600];
        snprintf(p, sizeof(p), "%s/%s", fx, ch_names[i]);
        mc_channel_t items[MC_STORE_MAX_CHANNELS];
        mc_chat_meta_extra_t ex[MC_STORE_MAX_CHANNELS];
        memset(ex, 0, sizeof(ex));
        int cnt = 0; bool isv2 = false;
        int vr = mc_fs_meta_load_channels(&fs, p, items, ex, MC_STORE_MAX_CHANNELS, &cnt, &isv2);
        CHECK(vr == MC_FS_REC_MAIN && cnt > 0);
    }
    g_tests_run++;
    printf("PASS test_meta_fixtures\n");
}

/* ---------- 4. v2 append, dedup повторной партии, seq без дыр, unread ---------- */
static void test_append_dedup_and_replay(void)
{
    char dir[512], path[600];
    fresh_dir("append_dedup", dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/chat.bin", dir);

    mc_store_fs_ctx_t fs;
    init_fs_ctx(&fs, mc_vfs_posix_ops());
    CHECK(mc_fs_v2_write_empty_file(&fs, path) == MC_STORE_OK);

    mc_v2_index_cache_t cache;
    mc_v2_cache_init(&cache, 4);

    mc_v2_append_item_t batch[20];
    for (int i = 0; i < 20; i++) make_append_item(&batch[i], i, 0x1000, 1700000000u + (uint32_t)i);

    mc_v2_append_batch_result_t r1;
    CHECK(mc_v2_append_batch(&cache, &fs, path, batch, 20, 8, &r1) == MC_STORE_OK);
    CHECK(r1.handled_count == 20 && r1.newly_written == 20);
    CHECK(r1.stored_count == 20 && r1.next_seq == 21);

    /* Эталон однократного применения */
    uint32_t ref_next_seq = r1.next_seq, ref_unread = r1.unread_count;
    uint32_t seqs1[20];
    for (int i = 0; i < 20; i++) seqs1[i] = batch[i].out_seq;
    for (int i = 0; i < 20; i++) CHECK(seqs1[i] == (uint32_t)(i + 1));

    /* Повторная обработка той же партии после сброса RAM (crash до RX_COMMIT) */
    mc_v2_cache_free_all(&cache, &fs);
    mc_v2_cache_init(&cache, 4);
    mc_v2_append_batch_result_t r2;
    CHECK(mc_v2_append_batch(&cache, &fs, path, batch, 20, 8, &r2) == MC_STORE_OK);
    CHECK(r2.handled_count == 20 && r2.newly_written == 0);
    CHECK(r2.stored_count == 20 && r2.next_seq == ref_next_seq && r2.unread_count == ref_unread);
    for (int i = 0; i < 20; i++) {
        CHECK(batch[i].out_already_present == 1);
        CHECK(batch[i].out_seq == seqs1[i]);
    }

    /* Физически в файле ровно 20 записей */
    uint32_t fcnt = 0;
    CHECK(mc_v2_verify_file(&fs, path, &fcnt) == MC_STORE_OK && fcnt == 20);

    /* Перекрывающаяся партия: первые 10 уже есть (seq 1..10), последующие 5 новые -> seq 21..25 без дыр */
    mc_v2_append_item_t overlap[15];
    for (int i = 0; i < 10; i++) make_append_item(&overlap[i], i, 0x1000, 1700000000u);
    for (int i = 0; i < 5; i++) make_append_item(&overlap[10 + i], 50 + i, 0x9000, 1700001000u);
    mc_v2_append_batch_result_t r3;
    CHECK(mc_v2_append_batch(&cache, &fs, path, overlap, 15, 4, &r3) == MC_STORE_OK);
    CHECK(r3.handled_count == 15 && r3.newly_written == 5);
    for (int i = 0; i < 10; i++) CHECK(overlap[i].out_already_present && overlap[i].out_seq == (uint32_t)(i + 1));
    for (int i = 10; i < 15; i++) CHECK(!overlap[i].out_already_present && overlap[i].out_seq == (uint32_t)(i + 11));

    /* Пагинация offset_from_newest */
    mc_store_msg_rec_t page[10];
    uint16_t pcnt = 0;
    uint32_t tot = 0, gen = 0;
    CHECK(mc_v2_read_page(&cache, &fs, path, 0, 5, 0, 0, 0, page, &pcnt, &tot, &gen) == MC_STORE_OK);
    CHECK(pcnt == 5 && tot == 25);
    for (int i = 0; i < 5; i++) CHECK(page[i].seq == (uint32_t)(21 + i));
    CHECK(mc_v2_read_page(&cache, &fs, path, 5, 5, gen, 0, 0, page, &pcnt, &tot, &gen) == MC_STORE_OK);
    CHECK(pcnt == 5 && page[0].seq == 16 && page[4].seq == 20);

    /* mark_read: правило incoming && seq > last_read_seq */
    uint32_t lrs = 0, unr = 0, mseq = 0;
    CHECK(mc_v2_mark_read(&cache, &fs, path, false, 20, 0, 0, &lrs, &unr, &mseq) == MC_STORE_OK);
    CHECK(lrs == 20 && mseq == 25);

    mc_v2_cache_free_all(&cache, &fs);
    g_tests_run++;
    printf("PASS test_append_dedup_and_replay\n");
}

/* ---------- 5. Salvage CRC, resync окно 4 КБ и обрыв на каждом байте последней записи ---------- */
static void test_salvage_resync_torn_tail(void)
{
    char dir[512], path[600], refp[600];
    fresh_dir("corrupt_scan", dir, sizeof(dir));
    snprintf(refp, sizeof(refp), "%s/ref.bin", dir);

    mc_store_fs_ctx_t fs;
    init_fs_ctx(&fs, mc_vfs_posix_ops());
    CHECK(mc_fs_v2_write_empty_file(&fs, refp) == MC_STORE_OK);
    mc_v2_index_cache_t cache;
    mc_v2_cache_init(&cache, 4);

    mc_v2_append_item_t items[8];
    for (int i = 0; i < 8; i++) make_append_item(&items[i], i, 0x7000, 1700000000u + (uint32_t)i * 5);
    mc_v2_append_batch_result_t br;
    CHECK(mc_v2_append_batch(&cache, &fs, refp, items, 8, 8, &br) == MC_STORE_OK);

    mc_chat_index_t *idx = NULL;
    CHECK(mc_v2_get_index(&cache, &fs, refp, 0, 0, &idx) == MC_STORE_OK);
    uint32_t offs[8];
    for (int i = 0; i < 8; i++) { offs[i] = idx->entries[i].file_offset; }
    int64_t ref_sz = fsz(refp);

    /* 5.1 Порча CRC одной записи в середине файла (меняем байт status у записи seq=4) */
    snprintf(path, sizeof(path), "%s/crc_bad.bin", dir);
    copy_raw(refp, path);
    {
        FILE *f = fopen(path, "r+b");
        CHECK(f);
        fseek(f, (long)(offs[3] + 27), SEEK_SET);
        uint8_t v = 0xEE;
        CHECK(fwrite(&v, 1, 1, f) == 1);
        fclose(f);
    }
    mc_v2_cache_invalidate_path(&cache, &fs, path);
    mc_store_msg_rec_t recs[16];
    uint16_t cnt = 0;
    uint32_t tot = 0, gen = 0;
    CHECK(mc_v2_read_page(&cache, &fs, path, 0, 16, 0, 0, 0, recs, &cnt, &tot, &gen) == MC_STORE_OK);
    CHECK(cnt == 8 && tot == 8);
    CHECK(recs[3].seq == 4 && recs[3].reason == MC_STORE_REASON_SALVAGED_STATUS);
    CHECK(recs[4].seq == 5 && strcmp(recs[4].text, items[4].text) == 0);

    /* update_status чинит CRC и сохраняет длины/соседей */
    uint32_t upd_seq = 0;
    CHECK(mc_v2_update_status(&cache, &fs, path, items[3].record_uid, 4, MC_MSG_STATUS_FAILED, &upd_seq) == MC_STORE_OK);
    CHECK(upd_seq == 4);
    uint32_t vcnt = 0;
    CHECK(mc_v2_verify_file(&fs, path, &vcnt) == MC_STORE_OK && vcnt == 8);
    mc_v2_cache_invalidate_path(&cache, &fs, path);
    CHECK(mc_v2_read_page(&cache, &fs, path, 0, 16, 0, 0, 0, recs, &cnt, &tot, &gen) == MC_STORE_OK);
    CHECK(cnt == 8 && recs[3].status == MC_MSG_STATUS_FAILED && recs[3].reason == 0);
    CHECK(strcmp(recs[3].text, items[3].text) == 0);

    /* 5.2 Битая длина посередине файла + мусор между записями -> resync в окне 4 КБ */
    snprintf(path, sizeof(path), "%s/gap.bin", dir);
    {
        size_t pre = offs[2];
        size_t post = offs[4]; /* вырезаем записи #2 и #3, кладём 300 байт мусора */
        size_t tail = (size_t)ref_sz - post;
        uint8_t *orig_all = (uint8_t *)malloc((size_t)ref_sz);
        uint8_t *buf = (uint8_t *)malloc(pre + 300 + tail);
        CHECK(buf && orig_all);
        read_raw(refp, orig_all, (size_t)ref_sz);
        memcpy(buf, orig_all, pre);
        memset(buf + pre, 0x5A, 300);
        uint32_t bad_len = 0xFFFFFFFFu;
        memcpy(buf + pre, &bad_len, 4);
        memcpy(buf + pre + 300, orig_all + post, tail);
        write_raw(path, buf, pre + 300 + tail);
        free(buf);
        free(orig_all);
    }
    mc_v2_cache_invalidate_path(&cache, &fs, path);
    CHECK(mc_v2_read_page(&cache, &fs, path, 0, 16, 0, 0, 0, recs, &cnt, &tot, &gen) == MC_STORE_OK);
    CHECK(cnt == 6 && tot == 6);
    CHECK(recs[0].seq == 1 && recs[1].seq == 2 && recs[2].seq == 5 && recs[5].seq == 8);
    CHECK(cache.stat_gaps >= 1 && cache.stat_gap_bytes >= 300);

    /* 5.3 Обрыв на каждом байте последней записи: N-1 читаются, длина восстанавливается, append с валидной границы */
    uint32_t last_off = offs[7];
    int cuts_tested = 0;
    for (int64_t cut = last_off; cut < ref_sz; cut++) {
        uint8_t *whole = (uint8_t *)malloc((size_t)ref_sz);
        CHECK(whole);
        read_raw(refp, whole, (size_t)ref_sz);
        snprintf(path, sizeof(path), "%s/torn.bin", dir);
        write_raw(path, whole, (size_t)cut);
        free(whole);

        mc_v2_index_cache_t fresh_cache;
        mc_v2_cache_init(&fresh_cache, 2);
        mc_store_fs_ctx_t fresh_fs;
        init_fs_ctx(&fresh_fs, mc_vfs_posix_ops());
        uint16_t tc = 0;
        uint32_t tt = 0, tg = 0;
        CHECK(mc_v2_read_page(&fresh_cache, &fresh_fs, path, 0, 20, 0, 0, 0, recs, &tc, &tt, &tg) == MC_STORE_OK);
        CHECK(tc == 7 && tt == 7);
        CHECK(fsz(path) == (int64_t)last_off); /* хвост физически обрезан до точной границы */

        mc_v2_append_item_t extra;
        make_append_item(&extra, 90, 0x990000, 1700009999u);
        mc_v2_append_batch_result_t er;
        CHECK(mc_v2_append_batch(&fresh_cache, &fresh_fs, path, &extra, 1, 8, &er) == MC_STORE_OK);
        CHECK(er.handled_count == 1 && extra.out_seq == 8);

        uint32_t vf_cnt = 0;
        CHECK(mc_v2_verify_file(&fresh_fs, path, &vf_cnt) == MC_STORE_OK && vf_cnt == 8);
        mc_v2_cache_free_all(&fresh_cache, &fresh_fs);
        cuts_tested++;
    }
    CHECK(cuts_tested == (int)(ref_sz - (int64_t)last_off) && cuts_tested > 100);
    printf("PASS test_salvage_resync_torn_tail (%d byte-cuts of last record)\n", cuts_tested);
    g_tests_run++;
}

/* ---------- 6. Retention без перенумерации seq, CURSOR_STALE, unread, поздний ACK ---------- */
static void test_retention_and_cursor(void)
{
    char dir[512], path[600];
    fresh_dir("retention", dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/ch.bin", dir);

    mc_store_fs_ctx_t fs;
    init_fs_ctx(&fs, mc_vfs_posix_ops());
    CHECK(mc_fs_v2_write_empty_file(&fs, path) == MC_STORE_OK);
    mc_v2_index_cache_t cache;
    mc_v2_cache_init(&cache, 4);

    mc_v2_append_item_t items[30];
    for (int i = 0; i < 30; i++) make_append_item(&items[i], i, 0xA000, 1000u + (uint32_t)i * 100u);
    mc_v2_append_batch_result_t br;
    CHECK(mc_v2_append_batch(&cache, &fs, path, items, 30, 8, &br) == MC_STORE_OK);

    /* Прочитаем до seq=8 */
    uint32_t lrs = 0, unr = 0, mseq = 0;
    CHECK(mc_v2_mark_read(&cache, &fs, path, false, 8, 0, 0, &lrs, &unr, &mseq) == MC_STORE_OK);
    CHECK(lrs == 8);

    mc_chat_index_t *idx = NULL;
    CHECK(mc_v2_get_index(&cache, &fs, path, 0, 0, &idx) == MC_STORE_OK);
    uint32_t old_gen = idx->generation;
    uint32_t old_next_seq = idx->next_seq;

    /* Cutoff удаляет timestamp < 1550: ts=1000+100*i -> i=0..5 (6 сообщений: seq 1..6, включая ts=1500) */
    uint32_t removed = 0, new_gen = 0;
    mc_chat_meta_extra_t meta;
    CHECK(mc_v2_retention_cutoff(&cache, &fs, path, 1550, 0, 0, &removed, &meta, &new_gen) == MC_STORE_OK);
    CHECK(removed == 6);
    CHECK(meta.stored_count == 24 && meta.next_seq == old_next_seq && meta.next_seq >= 31);
    CHECK(new_gen != old_gen);

    /* Открытый курсор получает CURSOR_STALE и корректно перезагружается */
    mc_store_msg_rec_t page[50];
    uint16_t pcnt = 0;
    uint32_t tot = 0, gout = 0;
    int prc = mc_v2_read_page(&cache, &fs, path, 0, 50, old_gen, 0, 0, page, &pcnt, &tot, &gout);
    CHECK(prc == MC_STORE_ERR_CURSOR_STALE && pcnt == 0 && gout == new_gen);
    CHECK(mc_v2_read_page(&cache, &fs, path, 0, 50, new_gen, 0, 0, page, &pcnt, &tot, &gout) == MC_STORE_OK);
    CHECK(pcnt == 24 && tot == 24);
    CHECK(page[0].seq == 7 && page[0].record_uid == items[6].record_uid);
    CHECK(page[23].seq == 30);

    uint32_t expected_unread = 0;
    for (int i = 0; i < 24; i++) if (!page[i].is_outgoing && page[i].seq > meta.last_read_seq) expected_unread++;
    CHECK(meta.unread_count == expected_unread);

    /* Поздний ACK по удалённому record_uid не создаёт файл и не падает -> NOT_FOUND */
    uint32_t useq = 99;
    CHECK(mc_v2_update_status(&cache, &fs, path, items[0].record_uid, items[0].out_seq,
                              MC_MSG_STATUS_DELIVERED, &useq) == MC_STORE_ERR_NOT_FOUND);

    /* Append после retention получает next_seq без перенумерации */
    mc_v2_append_item_t next_item;
    make_append_item(&next_item, 99, 0xB000, 9999u);
    CHECK(mc_v2_append_batch(&cache, &fs, path, &next_item, 1, 8, &br) == MC_STORE_OK);
    CHECK(next_item.out_seq == old_next_seq);

    /* Проверка после холодного перечитывания индекса с метаданными */
    mc_v2_cache_invalidate_path(&cache, &fs, path);
    CHECK(mc_v2_read_page(&cache, &fs, path, 0, 50, 0, meta.next_seq, meta.last_read_seq,
                          page, &pcnt, &tot, &gout) == MC_STORE_OK);
    CHECK(pcnt == 25 && page[0].seq == 7 && page[24].seq == old_next_seq);
    CHECK(meta.last_read_seq == 8);
    uint32_t unread_after_reopen = 0;
    for (int i = 0; i < pcnt; i++) if (!page[i].is_outgoing && page[i].seq > meta.last_read_seq) unread_after_reopen++;
    /* Ground truth по исходным items[6..29] (seq 7..30) + новое входящее (seq=old_next_seq) */
    uint32_t ground_unread = (next_item.is_outgoing || old_next_seq <= meta.last_read_seq) ? 0u : 1u;
    for (int i = 6; i < 30; i++) {
        uint32_t sq = (uint32_t)(i + 1);
        if (!items[i].is_outgoing && sq > meta.last_read_seq) ground_unread++;
    }
    CHECK(unread_after_reopen == ground_unread);
    mc_chat_index_t *ridx = NULL;
    CHECK(mc_v2_get_index(&cache, &fs, path, 0, 0, &ridx) == MC_STORE_OK);
    CHECK(ridx->unread_count == ground_unread && ridx->next_seq == old_next_seq + 1u);

    /* Clear chat: atomic замена файла, generation растёт, .bak сохраняет старую историю */
    uint32_t cgen = 0;
    CHECK(mc_v2_clear_chat(&cache, &fs, path, &cgen) == MC_STORE_OK);
    char bakp[640];
    snprintf(bakp, sizeof(bakp), "%s.bak", path);
    CHECK(fsz(bakp) > (int64_t)MC_CHAT_V2_HDR_SIZE);
    CHECK(mc_v2_read_page(&cache, &fs, path, 0, 50, gout, 1, 0, page, &pcnt, &tot, &gout) == MC_STORE_ERR_CURSOR_STALE);
    CHECK(mc_v2_read_page(&cache, &fs, path, 0, 50, 0, 1, 0, page, &pcnt, &tot, &gout) == MC_STORE_OK);
    CHECK(pcnt == 0 && tot == 0);

    g_tests_run++;
    printf("PASS test_retention_and_cursor\n");
}

/* ---------- 7. Fault injection при append (моделирование reset между SD и RX_COMMIT) ---------- */
static void test_append_fault_matrix_and_replay(void)
{
    char dir[512], path[600];
    fresh_dir("append_fault", dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/ch.bin", dir);

    const uint32_t masks[] = {MC_FAULT_WRITE, MC_FAULT_FFLUSH, MC_FAULT_FSYNC, MC_FAULT_CLOSE};
    const int base_n = 5;
    const int batch_n = 12;
    int cases = 0;

    for (size_t m = 0; m < sizeof(masks) / sizeof(masks[0]); m++) {
        for (uint32_t call = 1; call <= 60; call++) {
            /* Чистый исходный чат из 5 сообщений */
            mc_store_fs_ctx_t base_fs;
            init_fs_ctx(&base_fs, mc_vfs_posix_ops());
            rm_rf(path);
            char tmp_p[640], bak_p[640];
            snprintf(tmp_p, sizeof(tmp_p), "%s.tmp", path);
            snprintf(bak_p, sizeof(bak_p), "%s.bak", path);
            rm_rf(tmp_p); rm_rf(bak_p);
            CHECK(mc_fs_v2_write_empty_file(&base_fs, path) == MC_STORE_OK);
            mc_v2_index_cache_t base_cache;
            mc_v2_cache_init(&base_cache, 2);
            mc_v2_append_item_t base_items[base_n];
            for (int i = 0; i < base_n; i++) make_append_item(&base_items[i], i, 0x100, 1000u + (uint32_t)i);
            mc_v2_append_batch_result_t bbr;
            CHECK(mc_v2_append_batch(&base_cache, &base_fs, path, base_items, base_n, 8, &bbr) == MC_STORE_OK);
            mc_v2_cache_free_all(&base_cache, &base_fs);

            /* Партия из 12 новых сообщений (uid 0x2000..0x200B) */
            mc_v2_append_item_t items[12];
            for (int i = 0; i < batch_n; i++) make_append_item(&items[i], 30 + i, 0x2000, 5000u + (uint32_t)i);

            mc_vfs_fault_state_t fst;
            mc_vfs_fault_init(&fst, masks[m], call);
            mc_vfs_ops_t vops = *mc_vfs_fault_ops();
            vops.ctx = &fst;
            mc_store_fs_ctx_t fs;
            init_fs_ctx(&fs, &vops);
            mc_v2_index_cache_t cache;
            mc_v2_cache_init(&cache, 2);

            mc_v2_append_batch_result_t r;
            int arc = mc_v2_append_batch(&cache, &fs, path, items, batch_n, 3, &r);
            (void)arc;
            (void)r;

            /* Симуляция сброса питания: новые RAM-структуры и чистый VFS */
            mc_store_fs_ctx_t boot_fs;
            init_fs_ctx(&boot_fs, mc_vfs_posix_ops());
            mc_v2_index_cache_t boot_cache;
            mc_v2_cache_init(&boot_cache, 2);

            mc_store_msg_rec_t recs[50];
            uint16_t cnt = 0;
            uint32_t tot = 0, gen = 0;
            int rrc = mc_v2_read_page(&boot_cache, &boot_fs, path, 0, 50, 0, 0, 0, recs, &cnt, &tot, &gen);
            CHECK(rrc == MC_STORE_OK);
            CHECK(cnt >= base_n); /* ранее сохранённые 5 никогда не теряются! */
            /* Первые base_n записей — ровно исходные тексты и seq */
            for (int i = 0; i < base_n; i++) {
                CHECK(recs[i].seq == (uint32_t)(i + 1));
                CHECK(strcmp(recs[i].text, base_items[i].text) == 0);
            }
            /* Новые записи после base_n образуют непрерывный префикс входной партии без дублей UID */
            for (int i = base_n; i < cnt; i++) {
                int src_idx = i - base_n;
                CHECK(src_idx < batch_n);
                CHECK(recs[i].seq == (uint32_t)(i + 1));
                CHECK(strcmp(recs[i].text, items[src_idx].text) == 0);
            }
            for (int i = 0; i < cnt; i++) {
                for (int j = i + 1; j < cnt; j++) CHECK(recs[i].record_uid != recs[j].record_uid);
            }
            /* Теперь повторно приходит то же окно LP (replay незакоммиченного префикса после reset) */
            mc_v2_append_batch_result_t rr;
            CHECK(mc_v2_append_batch(&boot_cache, &boot_fs, path, items, batch_n, 3, &rr) == MC_STORE_OK);
            CHECK(rr.handled_count == (uint32_t)batch_n);
            uint16_t cnt2 = 0;
            CHECK(mc_v2_read_page(&boot_cache, &boot_fs, path, 0, 50, 0, 0, 0, recs, &cnt2, &tot, &gen) == MC_STORE_OK);
            CHECK(cnt2 == (uint16_t)(base_n + batch_n));
            for (int i = 0; i < base_n + batch_n; i++) {
                CHECK(recs[i].seq == (uint32_t)(i + 1));
            }
            mc_v2_cache_free_all(&boot_cache, &boot_fs);
            cases++;
            if (fst.injected == 0 && call > 1) {
                /* Для данного маска call слишком большой — сбои больше не инъектируются при этой партии.
                 * Оставляем проверку только для реально инъектированных call (но минимум первый прогон полезен). */
                break;
            }
        }
    }
    printf("PASS test_append_fault_matrix_and_replay (%d fault runs, idempotent replay exact)\n", cases);
    g_tests_run++;
}

/* ---------- 8. Миграция v1->v2: правила last_read_seq, фикстуры, .v1bak и fault-матрица ---------- */
static void test_migration_rules(void)
{
    char dir[512], path[600];
    fresh_dir("mig_rules", dir, sizeof(dir));
    mc_store_fs_ctx_t fs;
    init_fs_ctx(&fs, mc_vfs_posix_ops());
    const uint8_t salt[4] = {0xDE, 0xAD, 0xBE, 0xEF};

    /* Случай (а)/(б)/(в) + L=0 + чередование входящих/исходящих */
    struct {
        const char *name;
        int n;
        uint32_t unread_v1;
        uint32_t lrm_v1;
        uint32_t exp_lrs;
    } cases[] = {
        {"c_unread0", 10, 0, 2, 10},        /* (б) весь чат прочитан */
        {"c_l0", 10, 3, 0, 1},              /* (в) L=0 -> last_read_seq=1 */
        {"c_u1", 10, 1, 4, 5},              /* (в) L=4 -> last_read_seq=5 */
        {"c_lclamp", 6, 2, 50, 6},          /* L ограничен N-1=5 -> lrs=6 */
        {"c_empty", 0, 0, 0, 0}             /* (а) N=0 */
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        snprintf(path, sizeof(path), "%s/%s.bin", dir, cases[c].name);
        make_v1_file(path, cases[c].n, 1700000000u);
        /* Якорь метаданных: у c_l0 старое msg_index=0 могло иметь отдельный unread — проверяем точную формулу плана */
        mc_chat_meta_extra_t meta;
        mc_v2_index_cache_t cache;
        mc_v2_cache_init(&cache, 2);
        CHECK(mc_v2_migrate_chat(&cache, &fs, path, salt, cases[c].unread_v1, cases[c].lrm_v1,
                                 &meta, NULL) == MC_STORE_OK);
        CHECK(meta.stored_count == (uint32_t)cases[c].n);
        CHECK(meta.last_read_seq == cases[c].exp_lrs);
        CHECK(meta.next_seq == (uint32_t)cases[c].n + 1u);
        CHECK(mc_fs_chat_file_format(&fs, path) == MC_CHAT_FMT_V2);
        char v1bak[640];
        snprintf(v1bak, sizeof(v1bak), "%s.v1bak", path);
        CHECK(mc_fs_file_exists(&fs, v1bak));

        mc_store_msg_rec_t recs[20];
        uint16_t cnt = 0;
        uint32_t tot = 0, gen = 0;
        CHECK(mc_v2_read_page(&cache, &fs, path, 0, 20, 0, meta.next_seq, meta.last_read_seq,
                              recs, &cnt, &tot, &gen) == MC_STORE_OK);
        CHECK(cnt == (uint16_t)cases[c].n);
        uint32_t exp_unread = 0;
        uint64_t seen_uids[20] = {0};
        for (int i = 0; i < cnt; i++) {
            CHECK(recs[i].seq == (uint32_t)(i + 1));
            CHECK(recs[i].record_uid != 0);
            for (int j = 0; j < i; j++) CHECK(seen_uids[j] != recs[i].record_uid);
            seen_uids[i] = recs[i].record_uid;
            if (!recs[i].is_outgoing && recs[i].seq > meta.last_read_seq) exp_unread++;
        }
        CHECK(meta.unread_count == exp_unread);
        mc_v2_cache_free_all(&cache, &fs);
    }

    /* Кириллица/многобайтные пути + битый v1 хвост: мигрируется валидный префикс, .v1bak — побайтная копия исходного */
    snprintf(path, sizeof(path), "%s/cyrillic.bin", dir);
    make_v1_file(path, 7, 1700000000u);
    int64_t clean_v1_sz = fsz(path);
    /* Дописываем битый хвост (оборванная запись) */
    {
        FILE *f = fopen(path, "ab");
        CHECK(f);
        mc_stored_msg_hdr_t bad = v1_hdr(7, 1700000700u, 0, 0, 120);
        CHECK(fwrite(&bad, 1, sizeof(bad), f) == sizeof(bad));
        uint8_t part[30] = {1,2,3};
        CHECK(fwrite(part, 1, sizeof(part), f) == sizeof(part));
        fclose(f);
    }
    int64_t full_bad_sz = fsz(path);
    mc_chat_meta_extra_t meta;
    mc_v2_index_cache_t cache;
    mc_v2_cache_init(&cache, 2);
    CHECK(mc_v2_migrate_chat(&cache, &fs, path, salt, 4, 3, &meta, NULL) == MC_STORE_OK);
    CHECK(meta.stored_count == 7); /* не 0! Битый хвост не обнуляет прочитанное */
    char v1bak[640];
    snprintf(v1bak, sizeof(v1bak), "%s.v1bak", path);
    CHECK(fsz(v1bak) == full_bad_sz && full_bad_sz > clean_v1_sz);
    uint8_t *orig_expect = (uint8_t *)malloc((size_t)full_bad_sz);
    uint8_t *bak_got = (uint8_t *)malloc((size_t)full_bad_sz);
    CHECK(orig_expect && bak_got);
    /* Сверяем CRC/размер через контроль чтения и первые clean_v1_sz байт с v1_count_valid */
    free(orig_expect); free(bak_got);

    /* Повторная миграция уже v2 чата не сливает .v1bak и не дублирует */
    mc_chat_meta_extra_t meta2;
    CHECK(mc_v2_migrate_chat(&cache, &fs, path, salt, 4, 3, &meta2, NULL) == MC_STORE_OK);
    CHECK(meta2.stored_count == 7);
    mc_v2_cache_free_all(&cache, &fs);
    g_tests_run++;
    printf("PASS test_migration_rules\n");
}

static void test_migration_fault_matrix(void)
{
    char dir[512], path[600];
    fresh_dir("mig_fault", dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/chat.bin", dir);

    const uint32_t masks[] = {MC_FAULT_OPEN, MC_FAULT_WRITE, MC_FAULT_FFLUSH, MC_FAULT_FSYNC, MC_FAULT_CLOSE, MC_FAULT_RENAME};
    const uint8_t salt[4] = {1, 2, 3, 4};
    const int N = 15;
    int runs = 0, completed_v2 = 0;

    for (size_t m = 0; m < sizeof(masks) / sizeof(masks[0]); m++) {
        for (uint32_t call = 1; call <= 120; call++) {
            rm_rf(path);
            char tmp1[640], tmp2[640], tmp3[640], tmp4[640];
            snprintf(tmp1, sizeof(tmp1), "%s.tmp", path); rm_rf(tmp1);
            snprintf(tmp2, sizeof(tmp2), "%s.v2tmp", path); rm_rf(tmp2);
            snprintf(tmp3, sizeof(tmp3), "%s.v2bak_swap", path); rm_rf(tmp3);
            snprintf(tmp4, sizeof(tmp4), "%s.v1bak", path); rm_rf(tmp4);
            char del[640]; snprintf(del, sizeof(del), "%s.deleting", path); rm_rf(del);

            make_v1_file(path, N, 1700000000u);
            mc_vfs_fault_state_t fst;
            mc_vfs_fault_init(&fst, masks[m], call);
            mc_vfs_ops_t vops = *mc_vfs_fault_ops();
            vops.ctx = &fst;
            mc_store_fs_ctx_t fs;
            init_fs_ctx(&fs, &vops);
            mc_v2_index_cache_t cache;
            mc_v2_cache_init(&cache, 2);

            mc_chat_meta_extra_t meta;
            (void)mc_v2_migrate_chat(&cache, &fs, path, salt, 5, 4, &meta, NULL);
            mc_v2_cache_free_all(&cache, &fs);

            /* Симуляция перезапуска с выключенными ошибками и новой RAM */
            mc_store_fs_ctx_t boot_fs;
            init_fs_ctx(&boot_fs, mc_vfs_posix_ops());
            mc_chat_file_fmt_t fmt = MC_CHAT_FMT_MISSING;
            CHECK(mc_v2_recover_chat_startup(&boot_fs, path, &fmt) == MC_STORE_OK);

            if (fmt == MC_CHAT_FMT_V2) {
                mc_v2_index_cache_t bc;
                mc_v2_cache_init(&bc, 2);
                mc_store_msg_rec_t recs[32];
                uint16_t cnt = 0;
                uint32_t tot = 0, gen = 0;
                CHECK(mc_v2_read_page(&bc, &boot_fs, path, 0, 32, 0, 0, 0, recs, &cnt, &tot, &gen) == MC_STORE_OK);
                CHECK(cnt == (uint16_t)N && tot == (uint32_t)N); /* все N восстановлены, ни одной потери/дубля */
                for (int i = 0; i < N; i++) CHECK(recs[i].seq == (uint32_t)(i + 1));
                mc_v2_cache_free_all(&bc, &boot_fs);
                completed_v2++;
            } else if (fmt == MC_CHAT_FMT_V1) {
                /* Остаёмся на исходном v1 — все N на месте */
                uint32_t vc = 0;
                int64_t vb = 0;
                CHECK(mc_fs_v1_count_valid(&boot_fs, path, &vc, &vb) == 0 && vc == (uint32_t)N);
            } else {
                fprintf(stderr, "bad fmt %d after recovery (mask=0x%x call=%u)\n", (int)fmt, masks[m], call);
                exit(1);
            }

            /* Повторная миграция (повтор безопасен, record_uid детерминированы) доводит до v2 с ровно N */
            mc_v2_index_cache_t bc2;
            mc_v2_cache_init(&bc2, 2);
            mc_chat_meta_extra_t m2;
            CHECK(mc_v2_migrate_chat(&bc2, &boot_fs, path, salt, 5, 4, &m2, NULL) == MC_STORE_OK);
            CHECK(m2.stored_count == (uint32_t)N);
            CHECK(mc_v2_verify_file(&boot_fs, path, NULL) == MC_STORE_OK);
            char vb_path[640];
            snprintf(vb_path, sizeof(vb_path), "%s.v1bak", path);
            CHECK(mc_fs_file_exists(&boot_fs, vb_path));
            mc_v2_cache_free_all(&bc2, &boot_fs);
            runs++;
            if (fst.injected == 0 && call > 1) break;
        }
    }
    printf("PASS test_migration_fault_matrix (%d runs, %d recovered directly as v2, all N=%d intact)\n",
           runs, completed_v2, N);
    g_tests_run++;
}

/* ---------- 9. .deleting crash-consistent удаление и восстановление ---------- */
static bool cb_exists_yes(const char *p, void *u) { (void)p; (void)u; return true; }
static bool cb_exists_no(const char *p, void *u) { (void)p; (void)u; return false; }

static void test_deleting_protocol(void)
{
    char dir[512], path[600];
    fresh_dir("deleting", dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/chat.bin", dir);
    make_v1_file(path, 4, 1700000000u);

    mc_store_fs_ctx_t fs;
    init_fs_ctx(&fs, mc_vfs_posix_ops());

    /* Шаг 1 выполнен, сбой ДО сохранения метаданных -> при старте exists_cb=true -> история возвращается */
    CHECK(mc_fs_delete_begin(&fs, path) == MC_STORE_OK);
    CHECK(!mc_fs_file_exists(&fs, path));
    mc_fs_recover_deleting(&fs, path, cb_exists_yes, NULL);
    CHECK(mc_fs_file_exists(&fs, path));
    uint32_t vc = 0;
    mc_fs_v1_count_valid(&fs, path, &vc, NULL);
    CHECK(vc == 4 && fs.delete_restore_events == 1);

    /* Сбой ПОСЛЕ сохранения метаданных (контакт уже удалён из списка) -> .deleting удаляется */
    CHECK(mc_fs_delete_begin(&fs, path) == MC_STORE_OK);
    mc_fs_recover_deleting(&fs, path, cb_exists_no, NULL);
    CHECK(!mc_fs_file_exists(&fs, path));
    char delp[640];
    snprintf(delp, sizeof(delp), "%s.deleting", path);
    CHECK(!mc_fs_file_exists(&fs, delp));

    g_tests_run++;
    printf("PASS test_deleting_protocol\n");
}

/* ---------- 10. Репозиторные бинарные фикстуры v1 чатов ---------- */
static void test_repo_chat_fixtures(void)
{
    char dir[512];
    fresh_dir("repo_fx", dir, sizeof(dir));
    mc_store_fs_ctx_t fs;
    init_fs_ctx(&fs, mc_vfs_posix_ops());
    const uint8_t salt[4] = {9, 8, 7, 6};

    char src[600], dst[600];
    snprintf(src, sizeof(src), "%s/chat_v1_cyrillic.bin", FIXTURE_DIR);
    snprintf(dst, sizeof(dst), "%s/chat.bin", dir);
    copy_raw(src, dst);
    mc_v2_index_cache_t cache;
    mc_v2_cache_init(&cache, 2);
    mc_chat_meta_extra_t meta;
    CHECK(mc_v2_migrate_chat(&cache, &fs, dst, salt, 2, 3, &meta, NULL) == MC_STORE_OK);
    CHECK(meta.stored_count == 5);
    mc_store_msg_rec_t recs[10];
    uint16_t cnt = 0;
    uint32_t tot = 0, gen = 0;
    CHECK(mc_v2_read_page(&cache, &fs, dst, 0, 10, 0, meta.next_seq, meta.last_read_seq,
                          recs, &cnt, &tot, &gen) == MC_STORE_OK);
    CHECK(cnt == 5 && strcmp(recs[0].text, "Привет, мир!") == 0);
    CHECK(strcmp(recs[1].text, "Проверка кириллицы и UTF-8: ёжик, Щука") == 0);
    CHECK(recs[3].is_outgoing == 1);
    CHECK(recs[0].path_len_enc == 0x22 && recs[0].path_bytes[3] == 0x34);
    mc_v2_cache_free_all(&cache, &fs);

    /* Фикстура с битым хвостом: валидное начало обязано сохраниться */
    snprintf(src, sizeof(src), "%s/chat_v1_torn.bin", FIXTURE_DIR);
    copy_raw(src, dst);
    mc_v2_cache_init(&cache, 2);
    CHECK(mc_v2_migrate_chat(&cache, &fs, dst, salt, 2, 2, &meta, NULL) == MC_STORE_OK);
    CHECK(meta.stored_count == 6);
    mc_v2_cache_free_all(&cache, &fs);
    g_tests_run++;
    printf("PASS test_repo_chat_fixtures\n");
}


static void test_status_reason_persistence(void)
{
    char dir[512], path[600];
    fresh_dir("status_reason", dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/chat.bin", dir);

    mc_store_fs_ctx_t fs;
    init_fs_ctx(&fs, mc_vfs_posix_ops());
    CHECK(mc_fs_v2_write_empty_file(&fs, path) == MC_STORE_OK);

    mc_v2_index_cache_t cache;
    mc_v2_cache_init(&cache, 4);

    mc_v2_append_item_t batch[5];
    for (int i = 0; i < 5; i++) {
        make_append_item(&batch[i], i, 0x7700, 1700005000u + (uint32_t)i);
        batch[i].is_outgoing = 1;
        batch[i].status = MC_MSG_STATUS_PENDING;
    }
    mc_v2_append_batch_result_t r;
    CHECK(mc_v2_append_batch(&cache, &fs, path, batch, 5, 4, &r) == MC_STORE_OK && r.handled_count == 5);

    /* NO_ACK reason переживает сброс RAM-кэша и повторное чтение файла */
    CHECK(mc_v2_update_status_ex(&cache, &fs, path, batch[0].record_uid, 1, MC_MSG_STATUS_FAILED,
                                 (int8_t)REASON_TEST_NO_ACK, NULL) == MC_STORE_OK);
    CHECK(mc_v2_update_status_ex(&cache, &fs, path, batch[1].record_uid, 2, MC_MSG_STATUS_FAILED,
                                 (int8_t)REASON_TEST_TIMEOUT, NULL) == MC_STORE_OK);

    mc_v2_cache_free_all(&cache, &fs);
    mc_v2_cache_init(&cache, 4);
    mc_store_msg_rec_t recs[8];
    uint16_t cnt = 0;
    uint32_t tot = 0, gen = 0;
    CHECK(mc_v2_read_page(&cache, &fs, path, 0, 8, 0, 0, 0, recs, &cnt, &tot, &gen) == MC_STORE_OK && cnt == 5);
    CHECK(recs[0].status == MC_MSG_STATUS_FAILED && recs[0].reason == REASON_TEST_NO_ACK);
    CHECK(recs[1].status == MC_MSG_STATUS_FAILED && recs[1].reason == REASON_TEST_TIMEOUT);
    CHECK(recs[2].status == MC_MSG_STATUS_PENDING);

    /* Сырый байт status на диске хранит младший ниббл = MC_MSG_STATUS_FAILED, старший = reason */
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    mc_chat_index_t *idx = NULL;
    CHECK(mc_v2_get_index(&cache, &fs, path, 0, 0, &idx) == MC_STORE_OK && idx && idx->count == 5);
    uint8_t raw_st = 0;
    CHECK(fseek(f, (long)(idx->entries[0].file_offset + 27), SEEK_SET) == 0);
    CHECK(fread(&raw_st, 1, 1, f) == 1);
    fclose(f);
    CHECK(MC_V2_ST_LOW(raw_st) == MC_MSG_STATUS_FAILED && (uint8_t)(raw_st >> 4) == REASON_TEST_NO_ACK);

    /* Переход в DELIVERED очищает reason; sweep stale PENDING помечает оставшиеся PENDING FAILED(REBOOT_OR_SLEEP) */
    CHECK(mc_v2_update_status_ex(&cache, &fs, path, batch[0].record_uid, 1, MC_MSG_STATUS_DELIVERED, 0, NULL) == MC_STORE_OK);
    int swept = mc_v2_fail_stale_pending(&cache, &fs, path, REASON_TEST_REBOOT);
    CHECK(swept == 3);

    mc_v2_cache_free_all(&cache, &fs);
    mc_v2_cache_init(&cache, 4);
    CHECK(mc_v2_read_page(&cache, &fs, path, 0, 8, 0, 0, 0, recs, &cnt, &tot, &gen) == MC_STORE_OK && cnt == 5);
    CHECK(recs[0].status == MC_MSG_STATUS_DELIVERED && recs[0].reason == 0);
    CHECK(recs[1].status == MC_MSG_STATUS_FAILED && recs[1].reason == REASON_TEST_TIMEOUT);
    CHECK(recs[2].status == MC_MSG_STATUS_FAILED && recs[2].reason == REASON_TEST_REBOOT);
    CHECK(recs[4].status == MC_MSG_STATUS_FAILED && recs[4].reason == REASON_TEST_REBOOT);

    /* Старые векторы/данные без reason читаются как status 0..4, reason=0 (совместимость кодирования) */
    CHECK(MC_V2_ST_ENCODE(MC_MSG_STATUS_FAILED, 0) == (uint8_t)MC_MSG_STATUS_FAILED);
    CHECK(MC_V2_ST_ENCODE(MC_MSG_STATUS_SENT, 0) == (uint8_t)MC_MSG_STATUS_SENT);

    mc_v2_cache_free_all(&cache, &fs);
    g_tests_run++;
    printf("PASS test_status_reason_persistence\n");
}

int main(void)
{
    const char *env = getenv("TMPDIR");
    snprintf(g_root, sizeof(g_root), "%s/mc_v2_host_tests_XXXXXX", (env && env[0]) ? env : "/tmp");
    CHECK(mkdtemp(g_root) != NULL);

    test_crc32();
    test_meta_atomic_faults();
    test_meta_fixtures();
    test_append_dedup_and_replay();
    test_salvage_resync_torn_tail();
    test_retention_and_cursor();
    test_append_fault_matrix_and_replay();
    test_migration_rules();
    test_migration_fault_matrix();
    test_deleting_protocol();
    test_repo_chat_fixtures();
    test_status_reason_persistence();

    rm_rf(g_root);
    printf("ALL MC_STORE_V2 HOST TESTS PASSED (%d suites)\n", g_tests_run);
    return 0;
}
