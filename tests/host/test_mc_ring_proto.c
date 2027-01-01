#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mc_ring_proto.h"

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; } \
} while (0)

static uint8_t *g_fram = NULL;
static uint8_t g_fram_hdr_area[MC_FRAM_HDR_SIZE];
static int g_read_calls = 0, g_write_calls = 0;
static int g_abort_call_no = 0;
static int g_always_abort_wr = 0;
static int pump_calls = 0;

static int mock_read(uint32_t faddr, uint8_t *buf, uint32_t len)
{
    if (faddr < MC_FRAM_DATA_BASE || faddr + len > MC_FRAM_DATA_BASE + MC_FRAM_DATA_SIZE) return -1;
    uint32_t off = faddr - MC_FRAM_DATA_BASE;
    g_read_calls++;
    if (g_abort_call_no && g_read_calls == g_abort_call_no) return -2;
    memcpy(buf, g_fram + off, len);
    return 0;
}

static int mock_write(uint32_t faddr, const uint8_t *buf, uint32_t len)
{
    if (faddr < MC_FRAM_DATA_BASE || faddr + len > MC_FRAM_DATA_BASE + MC_FRAM_DATA_SIZE) return -1;
    uint32_t off = faddr - MC_FRAM_DATA_BASE;
    g_write_calls++;
    if (g_always_abort_wr) return -2;
    if (g_abort_call_no && g_write_calls == g_abort_call_no) return -2;
    memcpy(g_fram + off, buf, len);
    return 0;
}

static int mock_read_hdr_raw(mc_fram_hdr_t *out)
{
    memcpy(out, g_fram_hdr_area, sizeof(*out));
    return 0;
}

static int mock_write_hdr_sealed(const mc_fram_hdr_t *hdr)
{
    if (g_always_abort_wr) return -2;
    memcpy(g_fram_hdr_area, hdr, sizeof(*hdr));
    return 0;
}

static void mock_pump(void) { pump_calls++; }

static mc_fram_io_t make_io(uint8_t retries)
{
    mc_fram_io_t io = {
        .read_data = mock_read, .write_data = mock_write,
        .read_hdr = mock_read_hdr_raw, .write_hdr_sealed = mock_write_hdr_sealed,
        .pump = mock_pump, .max_retries = retries,
    };
    return io;
}

static void make_record(uint8_t *buf, uint8_t payload_byte, uint8_t len, uint64_t ts)
{
    mc_buf_entry_hdr_t eh = { .len = len, .snr = 10, .timestamp = ts };
    memcpy(buf, &eh, MC_BUF_ENTRY_HDR_SIZE);
    memset(buf + MC_BUF_ENTRY_HDR_SIZE, payload_byte, len);
}

static int test_hdr_parse_and_migration(void)
{
    mc_fram_hdr_t h, out;
    mc_fram_hdr_v2_empty(&h);
    h.write_ptr = 12345; h.read_ptr = 12000; h.used_bytes = 345; h.msg_count = 3;
    mc_fram_hdr_seal(&h);
    uint8_t raw[MC_FRAM_HDR_SIZE];
    memcpy(raw, &h, sizeof(h));
    CHECK(mc_fram_hdr_parse_and_migrate(raw, &out) == MC_FRAM_HDR_STATE_V2_OK);
    CHECK(out.used_bytes == 345 && out.msg_count == 3);

    /* v2 с младшими 16 битами write_ptr == 1 не путается с v1 version@4 */
    h.write_ptr = 65537; h.read_ptr = 65200; h.used_bytes = 337; h.msg_count = 4;
    mc_fram_hdr_seal(&h);
    memcpy(raw, &h, sizeof(h));
    CHECK(mc_fram_hdr_parse_and_migrate(raw, &out) == MC_FRAM_HDR_STATE_V2_OK);
    CHECK(out.write_ptr == 65537 && out.msg_count == 4);

    /* v1 валидный */
    uint8_t v1[MC_FRAM_HDR_SIZE];
    memset(v1, 0, sizeof(v1));
    uint32_t magic = MC_FRAM_MAGIC;
    uint16_t ver = 1, w = 65000, r = 64000, mc = 5, crc;
    uint32_t ts = 100, td = 40;
    memcpy(v1 + 0, &magic, 4); memcpy(v1 + 4, &ver, 2); memcpy(v1 + 6, &w, 2);
    memcpy(v1 + 8, &r, 2); memcpy(v1 + 10, &mc, 2); memcpy(v1 + 12, &ts, 4); memcpy(v1 + 16, &td, 4);
    crc = fram_hdr_crc16(v1, 28);
    memcpy(v1 + 28, &crc, 2);
    CHECK(mc_fram_hdr_parse_and_migrate(v1, &out) == MC_FRAM_HDR_STATE_FROM_V1);
    CHECK(out.version == 2 && out.msg_count == 5 && out.write_ptr == 65000 && out.read_ptr == 64000);
    CHECK(out.used_bytes == 1000);
    CHECK(mc_fram_hdr_v2_is_valid(&out));

    /* Точный пересчёт used_bytes по записям во FRAM с wrap через 65536 и границу 224736 */
    g_fram = (uint8_t *)calloc(1, MC_FRAM_DATA_SIZE);
    CHECK(g_fram != NULL);
    uint32_t pos = 65000;
    uint64_t expected_bytes = 0;
    for (int i = 0; i < 5; i++) {
        uint8_t rec[300];
        uint8_t plen = (uint8_t)(50 + i * 10);
        make_record(rec, (uint8_t)(0x40 + i), plen, 1000 + i);
        uint32_t rlen = MC_BUF_ENTRY_HDR_SIZE + plen;
        CHECK(mc_fram_write_ring_bytes(mock_write, pos, rec, rlen) == 0);
        pos = mc_ring_advance(pos, rlen, MC_FRAM_DATA_SIZE);
        expected_bytes += rlen;
    }
    uint32_t measured = 0;
    CHECK(mc_fram_migrated_measure_used(mock_read, 65000, 5, &measured) == 0);
    CHECK(measured == expected_bytes);
    /* Проверка wrap на конце MC_FRAM_DATA_SIZE (>224 КБ, точно >65535) */
    pos = MC_FRAM_DATA_SIZE - 15;
    uint8_t big[100];
    for (int i = 0; i < 100; i++) big[i] = (uint8_t)i;
    CHECK(mc_fram_write_ring_bytes(mock_write, pos, big, 100) == 0);
    uint8_t back[100] = {0};
    CHECK(mc_fram_read_ring_bytes(mock_read, pos, back, 100) == 0);
    CHECK(memcmp(big, back, 100) == 0);
    free(g_fram); g_fram = NULL;

    /* Битый CRC v1 -> CORRUPT; 0xFF -> FRESH; битый CRC v2 -> CORRUPT */
    v1[28] ^= 0xFF;
    CHECK(mc_fram_hdr_parse_and_migrate(v1, &out) == MC_FRAM_HDR_STATE_CORRUPT);
    memset(v1, 0xFF, sizeof(v1));
    CHECK(mc_fram_hdr_parse_and_migrate(v1, &out) == MC_FRAM_HDR_STATE_FRESH);
    mc_fram_hdr_v2_empty(&h); h.msg_count = 2; h.used_bytes = 60;
    memset(v1, 0, sizeof(v1)); memcpy(v1, &h, sizeof(h)); v1[30] ^= 1;
    CHECK(mc_fram_hdr_parse_and_migrate(v1, &out) == MC_FRAM_HDR_STATE_CORRUPT);
    return 0;
}

static int test_flush_and_nondestructive_peek_and_retry(void)
{
    g_fram = (uint8_t *)calloc(1, MC_FRAM_DATA_SIZE);
    CHECK(g_fram != NULL);
    mc_fram_hdr_t h0;
    mc_fram_hdr_v2_empty(&h0);
    memcpy(g_fram_hdr_area, &h0, sizeof(h0));
    mc_fram_io_t io = make_io(4);

    /* Большое смещение >128 КиБ: стартуем write_ptr/read_ptr из середины кольца (130 КБ) */
    h0.write_ptr = 130000; h0.read_ptr = 130000; h0.used_bytes = 0; h0.msg_count = 0;
    mc_fram_hdr_seal(&h0);
    memcpy(g_fram_hdr_area, &h0, sizeof(h0));

    uint8_t *ring = (uint8_t *)calloc(1, MC_MSG_BUFFER_SIZE);
    CHECK(ring != NULL);
    uint16_t head = 0;
    for (int i = 0; i < 10; i++) {
        uint8_t rec[64];
        make_record(rec, (uint8_t)(0x10 + i), 20, 1000 + i);
        uint16_t rlen = MC_BUF_ENTRY_HDR_SIZE + 20;
        for (int b = 0; b < rlen; b++) ring[(head + b) % MC_MSG_BUFFER_SIZE] = rec[b];
        head = (uint16_t)((head + rlen) % MC_MSG_BUFFER_SIZE);
    }

    /* 1. Успешный flush от write_ptr=130000 (>128 КиБ — старое 16-битное поле сломалось бы) */
    mc_fram_hdr_t out_h; uint16_t out_bytes = 0;
    int32_t cnt = mc_fram_flush_ram_prefix(&io, ring, 0, head, &out_h, &out_bytes);
    CHECK(cnt == 10 && out_bytes == 300 && out_h.used_bytes == 300 && out_h.msg_count == 10);
    CHECK(out_h.write_ptr == (130000 + 300) % MC_FRAM_DATA_SIZE);

    /* 2. Неразрушающий peek из FRAM: повторный peek даёт то же окно, заголовок не меняется */
    uint8_t win1[MC_DUMP_BUFFER_SIZE], win2[MC_DUMP_BUFFER_SIZE];
    uint16_t m1 = 0, m2 = 0; bool t1 = false, t2 = false, c1 = false, c2 = false;
    uint16_t b1 = mc_fram_peek_window_into(&io, out_h.read_ptr, out_h.used_bytes, out_h.msg_count,
                                           win1, MC_DUMP_BUFFER_SIZE, &m1, &t1, &c1);
    uint16_t b2 = mc_fram_peek_window_into(&io, out_h.read_ptr, out_h.used_bytes, out_h.msg_count,
                                           win2, MC_DUMP_BUFFER_SIZE, &m2, &t2, &c2);
    CHECK(b1 == 300 && b1 == b2 && m1 == 10 && m2 == 10 && memcmp(win1, win2, b1) == 0);
    mc_fram_hdr_t chk_h; 
    CHECK(mc_fram_read_hdr_retry(&io, &chk_h, (mc_fram_hdr_state_t *)0, NULL) == 0);
    CHECK(chk_h.read_ptr == 130000 && chk_h.msg_count == 10 && chk_h.used_bytes == 300);

    /* 3. Постоянный обрыв s_lora_req (-2) на flush -> отрицательный код (-2, НЕ 255, не положительный успех) */
    g_always_abort_wr = 1;
    int32_t rc_flush = mc_fram_flush_ram_prefix(&io, ring, 0, head, &out_h, &out_bytes);
    CHECK(rc_flush < 0 && rc_flush != 255);
    g_always_abort_wr = 0;
    CHECK(mc_fram_read_hdr_retry(&io, &chk_h, (mc_fram_hdr_state_t *)0, NULL) == 0);
    CHECK(chk_h.msg_count == 10 && chk_h.used_bytes == 300); /* заголовок не испорчен после частичной записи */

    /* 4. Нет места во FRAM (-3): ничего не пишется */
    mc_fram_hdr_t fullh = chk_h;
    fullh.used_bytes = MC_FRAM_DATA_SIZE - 5; mc_fram_hdr_seal(&fullh);
    memcpy(g_fram_hdr_area, &fullh, sizeof(fullh));
    cnt = mc_fram_flush_ram_prefix(&io, ring, 0, head, NULL, NULL);
    CHECK(cnt == -3);

    /* 5. RAM peek с wrap 2-КБ кольца и недописанным хвостом */
    uint8_t *ram = (uint8_t *)calloc(1, MC_MSG_BUFFER_SIZE);
    CHECK(ram != NULL);
    uint16_t rtail = 2000;
    uint32_t wp = rtail;
    for (int i = 0; i < 6; i++) {
        uint8_t rec[64]; make_record(rec, (uint8_t)(0x20 + i), 30, 2000 + i);
        uint16_t rlen = MC_BUF_ENTRY_HDR_SIZE + 30;
        for (int b = 0; b < rlen; b++) ram[(wp + b) % MC_MSG_BUFFER_SIZE] = rec[b];
        wp = (wp + rlen) % MC_MSG_BUFFER_SIZE;
    }
    uint16_t rhead = (uint16_t)wp;
    uint16_t rm = 0; bool rcorrupt = true;
    uint16_t rb = mc_ram_peek_window(ram, rtail, rhead, win1, MC_DUMP_BUFFER_SIZE, &rm, &rcorrupt);
    CHECK(rb == 6 * (MC_BUF_ENTRY_HDR_SIZE + 30) && rm == 6 && !rcorrupt);
    uint16_t partial_head = (uint16_t)((rtail + (MC_BUF_ENTRY_HDR_SIZE + 30) + 7) % MC_MSG_BUFFER_SIZE);
    rb = mc_ram_peek_window(ram, rtail, partial_head, win1, MC_DUMP_BUFFER_SIZE, &rm, &rcorrupt);
    CHECK(rm == 1 && rcorrupt); /* вторая запись недописана — не попадает в окно */

    /* 6. Commit boundary validation на окне */
    uint16_t items = 0;
    uint16_t first2 = 2 * (MC_BUF_ENTRY_HDR_SIZE + 30);
    CHECK(mc_window_validate_commit_bytes(win1, 6 * (MC_BUF_ENTRY_HDR_SIZE + 30), first2, &items) == 0 && items == 2);
    CHECK(mc_window_validate_commit_bytes(win1, 6 * (MC_BUF_ENTRY_HDR_SIZE + 30), first2 + 1, &items) != 0);
    CHECK(mc_window_validate_commit_bytes(win1, 100, 200, &items) != 0);

    free(ram);
    free(ring);
    free(g_fram);
    (void)pump_calls;
    printf("PASS extended flush/peek/retry/migration checks\n");
    return 0;
}

int main(void)
{
    if (test_hdr_parse_and_migration() != 0) return 1;
    if (test_flush_and_nondestructive_peek_and_retry() != 0) return 2;
    return 0;
}
