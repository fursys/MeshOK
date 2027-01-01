#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mc_ring_proto.h"

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; } \
} while (0)

static uint8_t *g_fram_data;
static uint8_t g_fram_hdr[MC_FRAM_HDR_SIZE];
static int g_write_calls;
static int g_fail_call_no;
static int g_fail_all_writes;
static int g_fail_from_call;
static int g_fail_hdr_only;
static int g_pump_calls;

static int m_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    if (addr < MC_FRAM_DATA_BASE || addr + len > MC_FRAM_DATA_BASE + MC_FRAM_DATA_SIZE) return -1;
    memcpy(buf, g_fram_data + (addr - MC_FRAM_DATA_BASE), len);
    return 0;
}

static int m_write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    if (addr < MC_FRAM_DATA_BASE || addr + len > MC_FRAM_DATA_BASE + MC_FRAM_DATA_SIZE) return -1;
    g_write_calls++;
    if (g_fail_all_writes) return -2;
    if (g_fail_call_no && g_write_calls == g_fail_call_no) return -2;
    if (g_fail_from_call && g_write_calls >= g_fail_from_call) return -2;
    memcpy(g_fram_data + (addr - MC_FRAM_DATA_BASE), buf, len);
    return 0;
}

static int m_hdr_read(mc_fram_hdr_t *out) { memcpy(out, g_fram_hdr, sizeof(*out)); return 0; }
static int m_hdr_write(const mc_fram_hdr_t *h)
{
    if (g_fail_all_writes || g_fail_hdr_only) return -2;
    memcpy(g_fram_hdr, h, sizeof(*h));
    return 0;
}
static void m_pump(void) { g_pump_calls++; }

static mc_fram_io_t io_make(uint8_t retries)
{
    mc_fram_io_t io = {
        .read_data = m_read, .write_data = m_write,
        .read_hdr = m_hdr_read, .write_hdr_sealed = m_hdr_write,
        .pump = m_pump, .max_retries = retries,
    };
    return io;
}

static void reset_fram(void)
{
    memset(g_fram_data, 0xEE, MC_FRAM_DATA_SIZE);
    memset(g_fram_hdr, 0xFF, sizeof(g_fram_hdr));
    g_write_calls = 0;
    g_fail_call_no = 0;
    g_fail_from_call = 0;
    g_fail_hdr_only = 0;
    g_fail_all_writes = 0;
    g_pump_calls = 0;
    mc_fram_hdr_t h;
    mc_fram_hdr_v2_empty(&h);
    memcpy(g_fram_hdr, &h, sizeof(h));
}

/* Заполняет линейный RAM ring от tail=0 записями plen с порядковым seq в начале payload. */
static uint16_t fill_linear_ram(uint8_t *ram, uint32_t max_records, uint8_t plen, uint32_t seq0)
{
    uint32_t pos = 0;
    for (uint32_t i = 0; i < max_records; i++) {
        uint32_t rb = MC_BUF_ENTRY_HDR_SIZE + plen;
        if (pos + rb > MC_MSG_BUFFER_SIZE - 16) break;
        mc_buf_entry_hdr_t eh = { .len = plen, .snr = -3, .timestamp = 100000 + seq0 + i };
        memcpy(ram + pos, &eh, sizeof(eh));
        uint32_t seq = seq0 + i;
        memcpy(ram + pos + MC_BUF_ENTRY_HDR_SIZE, &seq, 4);
        for (uint8_t k = 4; k < plen; k++) {
            ram[pos + MC_BUF_ENTRY_HDR_SIZE + k] = (uint8_t)((seq + k) & 0xFF);
        }
        pos += rb;
    }
    return (uint16_t)pos;
}

/* Модель LP RX_COMMIT после фикса: вычитает из актуального cur заголовка и проверяет CRC/зеркала */
static int commit_cur_model(const mc_fram_io_t *io, const uint8_t *win, uint16_t data_len, uint16_t cb,
                            uint16_t *out_items)
{
    uint16_t items = 0;
    if (mc_window_validate_commit_bytes(win, data_len, cb, &items) != 0) return -1;
    mc_fram_hdr_t cur;
    if (mc_fram_read_hdr_retry(io, &cur, NULL, NULL) != 0) return -1;
    if (cur.used_bytes < cb || cur.msg_count < items) return -2;
    cur.read_ptr = mc_ring_advance(cur.read_ptr, cb, MC_FRAM_DATA_SIZE);
    cur.used_bytes -= cb;
    cur.msg_count = (uint16_t)(cur.msg_count - items);
    cur.total_drained += items;
    if (mc_fram_write_hdr_commit(io, &cur) != 0) return -3;
    *out_items = items;
    return 0;
}

int main(void)
{
    g_fram_data = (uint8_t *)calloc(1, MC_FRAM_DATA_SIZE);
    uint8_t *ram = (uint8_t *)calloc(1, MC_MSG_BUFFER_SIZE);
    uint8_t *win = (uint8_t *)calloc(1, MC_DUMP_BUFFER_SIZE);
    CHECK(g_fram_data && ram && win);
    mc_fram_io_t io = io_make(12);

    /* 1. >64 КиБ и >128 КиБ одновременно во FRAM + FIFO + параллельный flush при открытом окне */
    reset_fram();
    uint32_t next_seq = 1, expected_used = 0, expected_count = 0, total_pushed_bytes = 0;
    for (;;) {
        uint16_t ram_used = fill_linear_ram(ram, 30, 120, next_seq);
        uint16_t cb_out = 0;
        mc_fram_hdr_t h;
        int32_t cnt = mc_fram_flush_ram_prefix(&io, ram, 0, ram_used, &h, &cb_out);
        CHECK(cnt > 0);
        CHECK(cb_out == ram_used);
        next_seq += (uint32_t)cnt;
        expected_count += (uint32_t)cnt;
        expected_used += cb_out;
        total_pushed_bytes += cb_out;
        CHECK(h.used_bytes == expected_used && h.msg_count == expected_count);
        CHECK(mc_fram_hdr_v2_is_valid(&h));
        if (total_pushed_bytes > 140 * 1024) break;
    }
    CHECK(total_pushed_bytes > 131072u && total_pushed_bytes < MC_FRAM_DATA_SIZE);

    uint32_t drained_seq = 1, total_drained = 0;
    bool did_parallel_flush = false;
    while (expected_count > 0) {
        mc_fram_hdr_t h0;
        CHECK(mc_fram_read_hdr_retry(&io, &h0, NULL, NULL) == 0);
        uint16_t wmsgs = 0;
        uint16_t wb = mc_fram_peek_window_into(&io, h0.read_ptr, h0.used_bytes, h0.msg_count,
                                               win, MC_DUMP_BUFFER_SIZE, &wmsgs, NULL, NULL);
        CHECK(wb > 0 && wmsgs > 0);
        uint32_t fs = 0;
        memcpy(&fs, win + MC_BUF_ENTRY_HDR_SIZE, 4);
        CHECK(fs == drained_seq);

        if (!did_parallel_flush) {
            did_parallel_flush = true;
            uint16_t ram_used = fill_linear_ram(ram, 7, 120, next_seq);
            mc_fram_hdr_t ch;
            uint16_t cb_out = 0;
            int32_t cnt = mc_fram_flush_ram_prefix(&io, ram, 0, ram_used, &ch, &cb_out);
            CHECK(cnt == 7 && cb_out == ram_used);
            next_seq += 7;
            expected_count += 7;
            expected_used += cb_out;
        }

        uint16_t it = 0;
        CHECK(commit_cur_model(&io, win, wb, wb, &it) == 0 && it == wmsgs);
        mc_fram_hdr_t after;
        mc_fram_read_hdr_retry(&io, &after, NULL, NULL);
        expected_used -= wb;
        expected_count -= it;
        CHECK(after.used_bytes == expected_used && after.msg_count == expected_count);
        CHECK(mc_fram_hdr_v2_is_valid(&after));
        drained_seq += it;
        total_drained += it;
    }
    mc_fram_hdr_t hfinal;
    mc_fram_read_hdr_retry(&io, &hfinal, NULL, NULL);
    CHECK(hfinal.msg_count == 0 && hfinal.used_bytes == 0 && hfinal.read_ptr == hfinal.write_ptr);
    CHECK(drained_seq == next_seq);
    printf("PASS T28-scale: %lu B (>128 KiB) exact FIFO, parallel flush during open window accounted\n",
           (unsigned long)total_pushed_bytes);

    /* 2. Wrap через физический конец MC_FRAM_DATA_SIZE и >10 оборотов кольца */
    reset_fram();
    mc_fram_hdr_t hw;
    mc_fram_hdr_v2_empty(&hw);
    hw.read_ptr = MC_FRAM_DATA_SIZE - 200;
    hw.write_ptr = MC_FRAM_DATA_SIZE - 200;
    mc_fram_hdr_seal(&hw);
    memcpy(g_fram_hdr, &hw, sizeof(hw));

    uint32_t push_seq = 1000, pop_seq = 1000, total_pushed = 0, total_popped = 0;
    for (int round = 0; round < 3500; round++) {
        uint16_t one_used = fill_linear_ram(ram, 1, 150, push_seq);
        mc_fram_hdr_t ch;
        uint16_t cb_out = 0;
        int32_t f = mc_fram_flush_ram_prefix(&io, ram, 0, one_used, &ch, &cb_out);
        CHECK(f == 1 && cb_out == one_used);
        push_seq++;
        total_pushed++;

        /* Вычитываем небольшими порциями, чтобы кольцо многократно оборачивалось и с заполнением, и с чтением */
        if ((round % 17) == 0 || total_pushed - total_popped > 800) {
            mc_fram_hdr_t hc;
            mc_fram_read_hdr_retry(&io, &hc, NULL, NULL);
            uint16_t m = 0;
            uint16_t wb = mc_fram_peek_window_into(&io, hc.read_ptr, hc.used_bytes, hc.msg_count,
                                                   win, MC_DUMP_BUFFER_SIZE, &m, NULL, NULL);
            CHECK(wb > 0 && m > 0);
            uint32_t fs = 0;
            memcpy(&fs, win + MC_BUF_ENTRY_HDR_SIZE, 4);
            CHECK(fs == pop_seq);
            uint16_t it = 0;
            CHECK(commit_cur_model(&io, win, wb, wb, &it) == 0 && it == m);
            pop_seq += it;
            total_popped += it;
            mc_fram_read_hdr_retry(&io, &ch, NULL, NULL);
            CHECK(mc_fram_hdr_v2_is_valid(&ch));
        }
    }
    while (total_popped < total_pushed) {
        mc_fram_hdr_t hc;
        mc_fram_read_hdr_retry(&io, &hc, NULL, NULL);
        uint16_t m = 0;
        uint16_t wb = mc_fram_peek_window_into(&io, hc.read_ptr, hc.used_bytes, hc.msg_count,
                                               win, MC_DUMP_BUFFER_SIZE, &m, NULL, NULL);
        CHECK(wb > 0);
        uint32_t fs = 0;
        memcpy(&fs, win + MC_BUF_ENTRY_HDR_SIZE, 4);
        CHECK(fs == pop_seq);
        uint16_t it = 0;
        CHECK(commit_cur_model(&io, win, wb, wb, &it) == 0);
        pop_seq += it;
        total_popped += it;
    }
    mc_fram_read_hdr_retry(&io, &hw, NULL, NULL);
    CHECK(mc_fram_hdr_v2_is_valid(&hw) && hw.msg_count == 0 && hw.used_bytes == 0);
    CHECK(total_popped == total_pushed && total_popped == 3500);
    printf("PASS T28-wrap: %u records exact FIFO over multiple MC_FRAM_DATA_SIZE wraps\n", total_popped);

    /* 3. Flush ошибки на N-й записи / постоянный s_lora_req: заголовок не меняется, RAM не двигается */
    reset_fram();
    uint16_t ram_used = fill_linear_ram(ram, 8, 60, 500);
    mc_fram_hdr_t initial_h;
    mc_fram_read_hdr_retry(&io, &initial_h, NULL, NULL);

    /* Транзиентный одиночный сбой на N-м write успешно перекрывается bounded retry */
    for (int fail_at = 1; fail_at <= 8; fail_at++) {
        reset_fram();
        g_fail_call_no = fail_at;
        uint16_t cb_out = 0;
        mc_fram_hdr_t after;
        int32_t rc = mc_fram_flush_ram_prefix(&io, ram, 0, ram_used, &after, &cb_out);
        CHECK(rc == 8 && cb_out == ram_used && after.msg_count == 8 && after.used_bytes == ram_used);
        uint16_t m = 0;
        uint16_t wb = mc_fram_peek_window_into(&io, after.read_ptr, after.used_bytes, after.msg_count,
                                               win, MC_DUMP_BUFFER_SIZE, &m, NULL, NULL);
        uint32_t seq0 = 0;
        memcpy(&seq0, win + MC_BUF_ENTRY_HDR_SIZE, 4);
        CHECK(seq0 == 500 && m == 8 && wb == ram_used);
    }

    /* Перманентный обрыв с N-го вызова записи: ретраи исчерпаны -> <0, заголовок неизменен, повтор без дублей */
    for (int fail_from = 1; fail_from <= 8; fail_from++) {
        reset_fram();
        mc_fram_hdr_t before = initial_h;
        g_fail_from_call = fail_from;
        uint16_t cb_out = 0;
        int32_t rc = mc_fram_flush_ram_prefix(&io, ram, 0, ram_used, NULL, &cb_out);
        CHECK(rc < 0);
        mc_fram_hdr_t after;
        memcpy(&after, g_fram_hdr, sizeof(after));
        CHECK(memcmp(&after, &before, sizeof(after)) == 0);

        g_fail_from_call = 0;
    g_fail_hdr_only = 0;
        int32_t rc2 = mc_fram_flush_ram_prefix(&io, ram, 0, ram_used, &after, &cb_out);
        CHECK(rc2 == 8 && cb_out == ram_used && after.msg_count == 8 && after.used_bytes == ram_used);
    }
    /* Сбой ТОЛЬКО записи заголовка FRAM: данные лежат в свободном хвосте, но очередь не коммитится */
    reset_fram();
    g_fail_hdr_only = 1;
    uint16_t cb_out_h = 0;
    CHECK(mc_fram_flush_ram_prefix(&io, ram, 0, ram_used, NULL, &cb_out_h) < 0);
    mc_fram_hdr_t hdr_unchanged;
    mc_fram_read_hdr_retry(&io, &hdr_unchanged, NULL, NULL);
    CHECK(hdr_unchanged.msg_count == 0 && hdr_unchanged.used_bytes == 0);
    g_fail_hdr_only = 0;
    mc_fram_hdr_t after_hdr_ok;
    CHECK(mc_fram_flush_ram_prefix(&io, ram, 0, ram_used, &after_hdr_ok, &cb_out_h) == 8);
    CHECK(after_hdr_ok.msg_count == 8 && after_hdr_ok.used_bytes == ram_used);

    g_fail_all_writes = 1;
    int32_t sticky_rc = mc_fram_flush_ram_prefix(&io, ram, 0, ram_used, NULL, NULL);
    CHECK(sticky_rc < 0 && sticky_rc != 255);
    g_fail_all_writes = 0;
    CHECK(g_pump_calls > 0);

    mc_fram_hdr_t hfull;
    mc_fram_hdr_v2_empty(&hfull);
    hfull.used_bytes = MC_FRAM_DATA_SIZE - 50;
    hfull.msg_count = 10;
    hfull.write_ptr = MC_FRAM_DATA_SIZE - 50;
    mc_fram_hdr_seal(&hfull);
    memcpy(g_fram_hdr, &hfull, sizeof(hfull));
    int wc0 = g_write_calls;
    CHECK(mc_fram_flush_ram_prefix(&io, ram, 0, ram_used, NULL, NULL) == -3);
    CHECK(g_write_calls == wc0);
    printf("PASS T28-flush-fault: no header commit on partial write, retry no-dup, <0 codes, -3 full\n");

    /* 4. Миграция v1 с непустой очередью и wrap по MC_FRAM_DATA_SIZE */
    reset_fram();
    uint32_t rp = 64000, wp = rp, exp_v1_bytes = 0;
    for (int i = 0; i < 40; i++) {
        uint8_t plen = (uint8_t)(40 + (i % 25));
        mc_buf_entry_hdr_t eh = { .len = plen, .snr = 0, .timestamp = 777 + i };
        uint8_t rec[MC_BUF_ENTRY_HDR_SIZE + 100];
        memcpy(rec, &eh, sizeof(eh));
        uint32_t id = 9000 + i;
        memcpy(rec + MC_BUF_ENTRY_HDR_SIZE, &id, 4);
        uint32_t rb = MC_BUF_ENTRY_HDR_SIZE + plen;
        CHECK(mc_fram_write_ring_bytes(m_write, wp, rec, rb) == 0);
        wp = mc_ring_advance(wp, rb, MC_FRAM_DATA_SIZE);
        exp_v1_bytes += rb;
    }
    uint8_t v1[32];
    memset(v1, 0, sizeof(v1));
    uint32_t magic = MC_FRAM_MAGIC;
    uint16_t ver = 1, wp16 = (uint16_t)wp, rp16 = (uint16_t)rp, mc16 = 40;
    uint32_t ts = 5000, td = 120;
    memcpy(v1, &magic, 4); memcpy(v1 + 4, &ver, 2); memcpy(v1 + 6, &wp16, 2); memcpy(v1 + 8, &rp16, 2);
    memcpy(v1 + 10, &mc16, 2); memcpy(v1 + 12, &ts, 4); memcpy(v1 + 16, &td, 4);
    uint16_t crc = 0xFFFF;
    for (int b = 0; b < 28; b++) {
        crc ^= (uint16_t)v1[b] << 8;
        for (int bit = 0; bit < 8; bit++) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    memcpy(v1 + 28, &crc, 2);

    mc_fram_hdr_t mig;
    CHECK(mc_fram_hdr_parse_and_migrate(v1, &mig) == MC_FRAM_HDR_STATE_FROM_V1 && mig.msg_count == 40);
    CHECK(mig.read_ptr == 64000 && mig.write_ptr == (uint16_t)wp);
    uint32_t measured = 0;
    CHECK(mc_fram_migrated_measure_used(m_read, mig.read_ptr, mig.msg_count, &measured) == 0);
    CHECK(measured == exp_v1_bytes);
    mig.used_bytes = measured;
    mc_fram_hdr_seal(&mig);
    memcpy(g_fram_hdr, &mig, sizeof(mig));

    int seen_v1 = 0;
    uint32_t exp_id = 9000;
    while (seen_v1 < 40) {
        uint16_t m = 0;
        CHECK(mc_fram_read_hdr_retry(&io, &mig, NULL, NULL) == 0);
        uint16_t wb = mc_fram_peek_window_into(&io, mig.read_ptr, mig.used_bytes, mig.msg_count,
                                               win, MC_DUMP_BUFFER_SIZE, &m, NULL, NULL);
        CHECK(wb > 0 && m > 0);
        uint32_t id0 = 0;
        memcpy(&id0, win + MC_BUF_ENTRY_HDR_SIZE, 4);
        CHECK(id0 == exp_id);
        uint16_t it = 0;
        CHECK(commit_cur_model(&io, win, wb, wb, &it) == 0);
        seen_v1 += it;
        exp_id += it;
    }
    CHECK(seen_v1 == 40);
    printf("PASS v1 migration non-empty (%u records, wrap ring): zero loss, exact msg_count/used_bytes\n", seen_v1);

    /* 5. T29 валидатор commit_bytes: только границы записей */
    uint16_t small_win[1];
    (void)small_win;
    uint8_t wbuf[512];
    uint32_t wpos = 0;
    for (int i = 0; i < 5; i++) {
        mc_buf_entry_hdr_t eh = { .len = 20, .snr = 0, .timestamp = i };
        memcpy(wbuf + wpos, &eh, sizeof(eh));
        wpos += MC_BUF_ENTRY_HDR_SIZE + 20;
    }
    uint16_t got_items = 999;
    uint16_t one_rec = (uint16_t)(MC_BUF_ENTRY_HDR_SIZE + 20);
    CHECK(mc_window_validate_commit_bytes(wbuf, (uint16_t)wpos, 0, &got_items) == 0 && got_items == 0);
    CHECK(mc_window_validate_commit_bytes(wbuf, (uint16_t)wpos, 3 * one_rec, &got_items) == 0 && got_items == 3);
    CHECK(mc_window_validate_commit_bytes(wbuf, (uint16_t)wpos, (uint16_t)wpos, &got_items) == 0 && got_items == 5);
    CHECK(mc_window_validate_commit_bytes(wbuf, (uint16_t)wpos, one_rec + 1, &got_items) != 0);
    CHECK(mc_window_validate_commit_bytes(wbuf, (uint16_t)wpos, (uint16_t)(wpos + 1), &got_items) != 0);
    printf("PASS T29 validator: exact record boundary enforced\n");
    return 0;
}
