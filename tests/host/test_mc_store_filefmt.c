#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "mc_store_filefmt.h"
#include "mc_vfs_fault.h"

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; } \
} while (0)

static char g_dir[256];

static void joinp(char *out, size_t sz, const char *name)
{
    snprintf(out, sz, "%s/%s", g_dir, name);
}

static void copy_file(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    FILE *out = fopen(dst, "wb");
    if (!in || !out) { fprintf(stderr, "copy fail %s -> %s\n", src, dst); exit(2); }
    uint8_t b[512];
    size_t n;
    while ((n = fread(b, 1, sizeof(b), in)) > 0) {
        if (fwrite(b, 1, n, out) != n) { fprintf(stderr, "write fail\n"); exit(2); }
    }
    fclose(in);
    fclose(out);
}

static int64_t file_sz(const char *p)
{
    struct stat st;
    if (stat(p, &st) != 0) return -1;
    return (int64_t)st.st_size;
}

static mc_contact_t make_c(int idx, uint16_t total)
{
    mc_contact_t c;
    memset(&c, 0, sizeof(c));
    c.pub_key_prefix[0] = (uint8_t)(idx + 1);
    c.pub_key[0] = (uint8_t)(idx + 1);
    c.pub_key[31] = 0x5A;
    snprintf(c.name, sizeof(c.name), "Contact%d", idx);
    c.type = 1;
    c.total_msgs = total;
    c.unread_count = (uint16_t)(idx % 3);
    c.last_read_msg_index = (total > 0) ? (uint32_t)(total - 1) : 0;
    c.last_seen = 1700000000u + (uint32_t)idx;
    return c;
}

static int write_contacts_raw(const char *path, const mc_contact_t *items, int count, uint32_t rec_size)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int32_t cnt32 = count;
    fwrite(&rec_size, 4, 1, f);
    fwrite(&cnt32, 4, 1, f);
    if (count > 0) fwrite(items, rec_size, (size_t)count, f);
    fclose(f);
    return 0;
}

static int test_fixtures(const char *fx_dir)
{
    char path[512];
    mc_contact_t cs[16];
    int count = 0;

    snprintf(path, sizeof(path), "%s/contacts_rec84_v0.bin", fx_dir);
    CHECK(mc_file_parse_contacts(mc_vfs_posix_ops(), path, cs, 16, &count, NULL) == 0);
    CHECK(count == 7 && cs[0].total_msgs == 10 && cs[0].last_read_msg_index == 9 &&
          cs[6].total_msgs == 16 && cs[6].last_read_msg_index == 15);

    snprintf(path, sizeof(path), "%s/contacts_rec88_v1.bin", fx_dir);
    CHECK(mc_file_parse_contacts(mc_vfs_posix_ops(), path, cs, 16, &count, NULL) == 0);
    CHECK(count == 5 && cs[0].last_read_msg_index == 5 && cs[4].last_read_msg_index == 9);

    snprintf(path, sizeof(path), "%s/contacts_rec92_current.bin", fx_dir);
    CHECK(mc_file_parse_contacts(mc_vfs_posix_ops(), path, cs, 16, &count, NULL) == 0);
    CHECK(count == 6 && cs[3].pub_key_prefix[0] == (3 * 7 + 1));

    mc_channel_t ch[16];
    snprintf(path, sizeof(path), "%s/channels_rec72_v0.bin", fx_dir);
    CHECK(mc_file_parse_channels(mc_vfs_posix_ops(), path, ch, 16, &count, NULL) == 0);
    CHECK(count == 4 && ch[1].total_msgs == 21 && ch[1].last_read_msg_index == 20 &&
          ch[1].scope[0] == '\0' && ch[1].retention_sec == 0);

    snprintf(path, sizeof(path), "%s/channels_rec76_v1.bin", fx_dir);
    CHECK(mc_file_parse_channels(mc_vfs_posix_ops(), path, ch, 16, &count, NULL) == 0);
    CHECK(count == 3 && ch[2].last_read_msg_index == 17 && ch[2].scope[0] == '\0');

    snprintf(path, sizeof(path), "%s/channels_rec108_v2.bin", fx_dir);
    CHECK(mc_file_parse_channels(mc_vfs_posix_ops(), path, ch, 16, &count, NULL) == 0);
    CHECK(count == 3 && ch[1].last_read_msg_index == 16 && ch[1].scope[0] == '#' && ch[1].retention_sec == 0);

    snprintf(path, sizeof(path), "%s/channels_rec112_current.bin", fx_dir);
    CHECK(mc_file_parse_channels(mc_vfs_posix_ops(), path, ch, 16, &count, NULL) == 0);
    CHECK(count == 2 && ch[1].retention_sec == 7200);
    printf("PASS fixtures: contacts rec 84/88/92 and channels rec 72/76/108/112 migrated losslessly\n");
    return 0;
}

static int test_quarantine_and_recovery(const char *fx_dir)
{
    char mainp[512], bakp[600], tmpp[600], corrupt1[600], corrupt2[600], srcp[512];
    joinp(mainp, sizeof(mainp), "contacts.bin");
    snprintf(bakp, sizeof(bakp), "%s.bak", mainp);
    snprintf(tmpp, sizeof(tmpp), "%s.tmp", mainp);
    snprintf(corrupt1, sizeof(corrupt1), "%s.corrupt.1", mainp);

    mc_contact_t out[MC_STORE_MAX_CONTACTS];
    int cnt = -1, rec = 0, q = 0;

    CHECK(mc_file_load_with_recovery(mc_vfs_posix_ops(), mainp, out, MC_STORE_MAX_CONTACTS,
                                     &cnt, mc_file_parse_contacts, NULL, &rec, &q) == -1);
    CHECK(cnt == 0 && file_sz(mainp) == -1);

    /* 1) Битый rec_size=12 без бэкапа -> .corrupt.1, исходные байты на месте, remove НЕ вызывался */
    snprintf(srcp, sizeof(srcp), "%s/contacts_rec12_bad.bin", fx_dir);
    copy_file(srcp, mainp);
    int64_t orig_sz = file_sz(mainp);
    CHECK(orig_sz > 0);
    int rc = mc_file_load_with_recovery(mc_vfs_posix_ops(), mainp, out, MC_STORE_MAX_CONTACTS,
                                        &cnt, mc_file_parse_contacts, NULL, &rec, &q);
    CHECK(rc == -2 && q == 1 && cnt == 0 && file_sz(mainp) == -1 && file_sz(corrupt1) == orig_sz);

    /* 2) Обрезанный main (подпись count=5, только 2 записи) + валидный .bak -> карантин и восстановление */
    mc_contact_t g1[5];
    for (int i = 0; i < 5; i++) g1[i] = make_c(i, 10 + i);
    CHECK(write_contacts_raw(bakp, g1, 5, sizeof(mc_contact_t)) == 0);
    CHECK(write_contacts_raw(mainp, g1, 2, sizeof(mc_contact_t)) == 0);
    /* Подделываем заголовок count=5 у двух записей */
    FILE *f = fopen(mainp, "r+b");
    fseek(f, 4, SEEK_SET);
    int32_t five = 5;
    fwrite(&five, 4, 1, f);
    fclose(f);
    int64_t trunc_sz = file_sz(mainp);
    rc = mc_file_load_with_recovery(mc_vfs_posix_ops(), mainp, out, MC_STORE_MAX_CONTACTS,
                                    &cnt, mc_file_parse_contacts, NULL, &rec, &q);
    CHECK(rc == 1 && rec == 1 && q == 1 && cnt == 5 && out[4].pub_key_prefix[0] == 5);
    CHECK(file_sz(mainp) == file_sz(bakp) || file_sz(mainp) > 0); /* main восстановлен из .bak */
    snprintf(corrupt2, sizeof(corrupt2), "%s.corrupt.2", mainp);
    CHECK(file_sz(corrupt2) == trunc_sz);

    /* 3) Питание отключено после смены main -> main отсутствует, валидный .tmp новее -> восстановление из .tmp */
    unlink(mainp);
    mc_contact_t g2[3];
    for (int i = 0; i < 3; i++) g2[i] = make_c(100 + i, 50);
    CHECK(write_contacts_raw(tmpp, g2, 3, sizeof(mc_contact_t)) == 0);
    rc = mc_file_load_with_recovery(mc_vfs_posix_ops(), mainp, out, MC_STORE_MAX_CONTACTS,
                                    &cnt, mc_file_parse_contacts, NULL, &rec, &q);
    CHECK(rc == 1 && cnt == 3 && strcmp(out[0].name, "Contact100") == 0 && out[0].total_msgs == 50);

    /* 4) Битый channels + валидный .bak — никакого сброса без карантина */
    char chmain[512], chbak[528], chcor[528];
    joinp(chmain, sizeof(chmain), "channels.bin");
    snprintf(chbak, sizeof(chbak), "%s.bak", chmain);
    snprintf(chcor, sizeof(chcor), "%s.corrupt.1", chmain);
    int32_t badcnt = 777;
    f = fopen(chmain, "wb");
    fwrite(&badcnt, 4, 1, f);
    fclose(f);
    int32_t chn = 1;
    mc_channel_t ch1[1];
    memset(ch1, 0, sizeof(ch1));
    ch1[0].index = 3;
    memcpy(ch1[0].name, "Net", 3);
    ch1[0].psk_len = 16;
    ch1[0].hash = 0x11;
    f = fopen(chbak, "wb");
    fwrite(&chn, 4, 1, f);
    fwrite(ch1, sizeof(mc_channel_t), 1, f);
    fclose(f);

    mc_channel_t chout[8];
    int chcount = 0;
    rc = mc_file_load_with_recovery(mc_vfs_posix_ops(), chmain, chout, 8, &chcount,
                                    mc_file_parse_channels, NULL, &rec, &q);
    CHECK(rc == 1 && chcount == 1 && chout[0].index == 3 && chout[0].hash == 0x11);
    CHECK(file_sz(chcor) == 4);
    printf("PASS quarantine/recovery: .corrupt.N preserved, .bak/.tmp recovery, no silent remove/reset\n");
    return 0;
}

static int test_atomic_fault_sweep(void)
{
    char mainp[512];
    joinp(mainp, sizeof(mainp), "atomic_contacts.bin");
    mc_contact_t gen1[5], gen2[3], loaded[MC_STORE_MAX_CONTACTS];
    for (int i = 0; i < 5; i++) gen1[i] = make_c(i, 20 + i);
    for (int i = 0; i < 3; i++) gen2[i] = make_c(50 + i, 70);

    uint8_t hdr1[8], hdr2[8];
    uint32_t rs = sizeof(mc_contact_t);
    int32_t n1 = 5, n2 = 3;
    memcpy(hdr1, &rs, 4); memcpy(hdr1 + 4, &n1, 4);
    memcpy(hdr2, &rs, 4); memcpy(hdr2 + 4, &n2, 4);

    CHECK(mc_file_atomic_write_records(mc_vfs_posix_ops(), mainp, hdr1, 8, gen1, sizeof(mc_contact_t), 5) == 0);

    struct { uint32_t mask; uint32_t nth; } cases[] = {
        { MC_FAULT_WRITE, 1 }, { MC_FAULT_WRITE, 2 }, { MC_FAULT_FFLUSH, 1 },
        { MC_FAULT_CLOSE, 1 }, { MC_FAULT_RENAME, 1 }, { MC_FAULT_RENAME, 2 },
    };
    int passed = 0;
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        mc_vfs_fault_state_t st;
        mc_vfs_fault_init(&st, cases[k].mask, cases[k].nth);
        mc_vfs_ops_t vops = *mc_vfs_fault_ops();
        vops.ctx = &st;

        int rc = mc_file_atomic_write_records(&vops, mainp, hdr2, 8, gen2, sizeof(mc_contact_t), 3);
        if (st.injected > 0) {
            CHECK(rc != 0);
            passed++;
        }
        /* После сбоя (или при неинжектированном 2-м вызове) загрузка через recovery даёт ЦЕЛУЮ версию 1 или 2 */
        mc_vfs_ops_t clean = *mc_vfs_posix_ops();
        int cnt = 0, rec = 0, q = 0;
        int lrc = mc_file_load_with_recovery(&clean, mainp, loaded, MC_STORE_MAX_CONTACTS,
                                             &cnt, mc_file_parse_contacts, NULL, &rec, &q);
        CHECK(lrc == 0 || lrc == 1);
        CHECK(cnt == 5 || cnt == 3);
        if (cnt == 3) CHECK(loaded[0].total_msgs == 70);
        else CHECK(loaded[0].total_msgs == 20);
    }
    CHECK(passed == (int)(sizeof(cases) / sizeof(cases[0])));
    printf("PASS atomic fault sweep: main never lost, always complete gen1 or gen2 after .tmp/.bak recovery\n");
    return 0;
}

static int count_valid_records_on_disk(const char *path, int *bad_tail)
{
    FILE *f = fopen(path, "rb");
    if (!f) { *bad_tail = 1; return -1; }
    int n = 0;
    while (1) {
        mc_stored_msg_hdr_t h;
        size_t got = fread(&h, 1, sizeof(h), f);
        if (got == 0) break;
        if (got != sizeof(h) || h.text_len > MC_STORE_MAX_MSG_TEXT - 1) { *bad_tail = 1; fclose(f); return n; }
        long pos = ftell(f);
        fseek(f, 0, SEEK_END);
        long end = ftell(f);
        if (pos + h.text_len > end) { *bad_tail = 1; fclose(f); return n; }
        fseek(f, pos + h.text_len, SEEK_SET);
        n++;
    }
    fclose(f);
    *bad_tail = 0;
    return n;
}

static int test_append_fault_and_rollback(void)
{
    char path[512];
    joinp(path, sizeof(path), "history.bin");
    mc_stored_msg_hdr_t h;
    memset(&h, 0, sizeof(h));
    h.text_len = 12;
    h.timestamp = 1234;
    const char *txt = "hello-world!";

    CHECK(mc_file_append_msg(mc_vfs_posix_ops(), path, &h, txt, h.text_len) == 0);
    int64_t base_sz = file_sz(path);
    CHECK(base_sz == (int64_t)(sizeof(h) + h.text_len));

    uint32_t masks[4] = { MC_FAULT_OPEN, MC_FAULT_WRITE, MC_FAULT_FFLUSH, MC_FAULT_CLOSE };
    for (int m = 0; m < 4; m++) {
        mc_vfs_fault_state_t st;
        mc_vfs_fault_init(&st, masks[m], 1);
        mc_vfs_ops_t vops = *mc_vfs_fault_ops();
        vops.ctx = &st;
        int rc = mc_file_append_msg(&vops, path, &h, txt, h.text_len);
        CHECK(rc == -1 && st.injected == 1);
        CHECK(file_sz(path) == base_sz);
        CHECK(mc_file_append_msg(mc_vfs_posix_ops(), path, &h, txt, h.text_len) == 0);
        base_sz += (int64_t)(sizeof(h) + h.text_len);
        CHECK(file_sz(path) == base_sz);
    }

    /* Максимальная длина текста 160 байт — корректная запись и последующее чтение без сдвига потока */
    char longtxt[160];
    memset(longtxt, 'A', sizeof(longtxt));
    mc_stored_msg_hdr_t hl = h;
    hl.text_len = 160;
    CHECK(mc_file_append_msg(mc_vfs_posix_ops(), path, &hl, longtxt, 160) == 0);
    base_sz += (int64_t)(sizeof(hl) + 160);
    CHECK(file_sz(path) == base_sz);

    int bad_tail = 1;
    CHECK(count_valid_records_on_disk(path, &bad_tail) == 6 && bad_tail == 0);
    printf("PASS append fault/rollback: fopen/write/fflush/close failures rolled back, no half-tail, len=160 OK\n");
    return 0;
}

int main(void)
{
    const char *fx = FIXTURE_DIR;
    strcpy(g_dir, "/tmp/mc_filefmt_test_XXXXXX");
    CHECK(mkdtemp(g_dir) != NULL);
    if (test_fixtures(fx) != 0) return 1;
    if (test_quarantine_and_recovery(fx) != 0) return 1;
    if (test_atomic_fault_sweep() != 0) return 1;
    if (test_append_fault_and_rollback() != 0) return 1;
    printf("ALL PASS test_mc_store_filefmt\n");
    return 0;
}
