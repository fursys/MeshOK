#include "mc_ring_proto.h"

#include <string.h>

#define NI __attribute__((noinline))

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t write_ptr;
    uint16_t read_ptr;
    uint16_t msg_count;
    uint32_t total_stored;
    uint32_t total_drained;
    uint8_t  _reserved[8];
    uint16_t checksum;
} mc_fram_hdr_v1_t;
_Static_assert(offsetof(mc_fram_hdr_v1_t, version) == 4, "v1 version@4");
_Static_assert(offsetof(mc_fram_hdr_v1_t, write_ptr) == 6, "v1 wp@6");
_Static_assert(offsetof(mc_fram_hdr_v1_t, read_ptr) == 8, "v1 rp@8");
_Static_assert(offsetof(mc_fram_hdr_v1_t, msg_count) == 10, "v1 mc@10");
_Static_assert(offsetof(mc_fram_hdr_v1_t, total_stored) == 12, "v1 ts@12");
_Static_assert(offsetof(mc_fram_hdr_v1_t, total_drained) == 16, "v1 td@16");
_Static_assert(offsetof(mc_fram_hdr_v1_t, checksum) == 28, "v1 crc@28");

/* Nibble-вариант CRC16/CCITT (poly=0x1021, init=0xFFFF): таблица 32 Б, компилятор не синтезирует 512-Б таблицу */
NI uint16_t mc_fram_crc16_nib(const uint8_t *data, uint32_t len)
{
    static const uint16_t t[16] = {
        0x0000, 0x1021, 0x2042, 0x3063, 0x4084, 0x50a5, 0x60c6, 0x70e7,
        0x8108, 0x9129, 0xa14a, 0xb16b, 0xc18c, 0xd1ad, 0xe1ce, 0xf1ef
    };
    uint16_t crc = 0xFFFF;
    for (uint32_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        crc = (uint16_t)((crc << 4) ^ t[((crc >> 12) ^ (b >> 4)) & 0xF]);
        crc = (uint16_t)((crc << 4) ^ t[((crc >> 12) ^ (b & 0xF)) & 0xF]);
    }
    return crc;
}

uint16_t mc_fram_hdr_crc(const mc_fram_hdr_t *h)
{
    return mc_fram_crc16_nib((const uint8_t *)h, MC_FRAM_HDR_SIZE - 2);
}

void mc_fram_hdr_seal(mc_fram_hdr_t *h)
{
    h->checksum = mc_fram_hdr_crc(h);
}

bool mc_fram_hdr_v2_is_valid(const mc_fram_hdr_t *h)
{
    return h->magic == MC_FRAM_MAGIC && h->version == MC_FRAM_HDR_VERSION &&
           h->checksum == mc_fram_hdr_crc(h) &&
           h->write_ptr < MC_FRAM_DATA_SIZE && h->read_ptr < MC_FRAM_DATA_SIZE &&
           h->used_bytes <= MC_FRAM_DATA_SIZE &&
           ((h->msg_count == 0) == (h->used_bytes == 0));
}

void mc_fram_hdr_v2_empty(mc_fram_hdr_t *h)
{
    memset(h, 0, sizeof(*h));
    h->magic = MC_FRAM_MAGIC;
    h->version = MC_FRAM_HDR_VERSION;
    mc_fram_hdr_seal(h);
}

/* Единый низкоуровневый перенос с wrap по контуру FRAM (без отдельного retry слоя) */
static NI int data_rw_once(const mc_fram_io_t *io, int is_write, uint32_t pos, uint8_t *buf, uint32_t n)
{
    uint32_t p = pos % MC_FRAM_DATA_SIZE;
    uint32_t first = (p + n > MC_FRAM_DATA_SIZE) ? (MC_FRAM_DATA_SIZE - p) : n;
    int rc = is_write ? io->write_data(MC_FRAM_DATA_BASE + p, buf, first) : io->read_data(MC_FRAM_DATA_BASE + p, buf, first);
    if (rc != 0) return rc;
    uint32_t second = n - first;
    if (second > 0) {
        rc = is_write ? io->write_data(MC_FRAM_DATA_BASE, buf + first, second)
                      : io->read_data(MC_FRAM_DATA_BASE, buf + first, second);
    }
    return rc;
}

/* Единый bounded retry для данных FRAM и одиночного байта len */
static NI int data_rw_retry(const mc_fram_io_t *io, int is_write, uint32_t pos,
                            uint8_t *buf, uint32_t n, int *lrc)
{
    uint8_t tries = io->max_retries ? io->max_retries : 1;
    int rc = -1;
    for (uint8_t t = 0; t < tries; t++) {
        if (t && io->pump) io->pump();
        rc = data_rw_once(io, is_write, pos, buf, n);
        if (rc == 0) return 0;
        if (lrc) *lrc = rc;
    }
    return rc;
}

/* Единый retry-цикл чтения/записи сырого заголовка 32 Б */
static NI int hdr_io_retry(const mc_fram_io_t *io, int is_write, mc_fram_hdr_t *h)
{
    uint8_t tries = io->max_retries ? io->max_retries : 1;
    int rc = -1;
    for (uint8_t t = 0; t < tries; t++) {
        if (t && io->pump) io->pump();
        if (is_write) rc = io->write_hdr_sealed(h);
        else rc = io->read_hdr(h);
        if (rc == 0) return 0;
    }
    return rc;
}

void mc_ring_ram_read_bytes(const uint8_t *ring, uint32_t ring_size,
                            uint32_t pos, uint8_t *out, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++) out[i] = ring[(pos + i) % ring_size];
}

int mc_fram_write_ring_bytes(mc_fram_data_write_fn write_fn,
                             uint32_t pos, const uint8_t *buf, uint32_t len)
{
    mc_fram_io_t io = {0};
    io.write_data = write_fn; io.max_retries = 1;
    return data_rw_once(&io, 1, pos, (uint8_t *)buf, len);
}

int mc_fram_read_ring_bytes(mc_fram_data_read_fn read_fn,
                            uint32_t pos, uint8_t *buf, uint32_t len)
{
    mc_fram_io_t io = {0};
    io.read_data = read_fn; io.max_retries = 1;
    return data_rw_once(&io, 0, pos, buf, len);
}

mc_fram_hdr_state_t mc_fram_hdr_parse_and_migrate(const uint8_t raw[MC_FRAM_HDR_SIZE],
                                                  mc_fram_hdr_t *out_hdr)
{
    const mc_fram_hdr_t *p2 = (const mc_fram_hdr_t *)(const void *)raw;
    if (p2->magic == MC_FRAM_MAGIC && p2->version == MC_FRAM_HDR_VERSION) {
        if (mc_fram_hdr_v2_is_valid(p2)) {
            memcpy(out_hdr, raw, sizeof(*out_hdr));
            return MC_FRAM_HDR_STATE_V2_OK;
        }
        memcpy(out_hdr, raw, MC_FRAM_HDR_SIZE);
        return MC_FRAM_HDR_STATE_CORRUPT;
    }

    if (p2->magic == MC_FRAM_MAGIC) {
        mc_fram_hdr_v1_t v1;
        memcpy(&v1, raw, 30);
        if (v1.version != MC_FRAM_HDR_VERSION_V1 || v1.checksum != mc_fram_crc16_nib(raw, 28)) {
            memcpy(out_hdr, raw, MC_FRAM_HDR_SIZE);
            return MC_FRAM_HDR_STATE_CORRUPT;
        }
        mc_fram_hdr_v2_empty(out_hdr);
        out_hdr->write_ptr = v1.write_ptr;
        out_hdr->read_ptr = (v1.msg_count > 0) ? v1.read_ptr : v1.write_ptr;
        out_hdr->msg_count = v1.msg_count;
        out_hdr->total_stored = v1.total_stored;
        out_hdr->total_drained = v1.total_drained;
        uint32_t wp = v1.write_ptr, rp = v1.read_ptr;
        out_hdr->used_bytes = (v1.msg_count == 0) ? 0
                              : ((wp >= rp) ? (wp - rp) : (MC_FRAM_DATA_SIZE - rp + wp));
        mc_fram_hdr_seal(out_hdr);
        return MC_FRAM_HDR_STATE_FROM_V1;
    }

    if (p2->magic == 0 || p2->magic == 0xFFFFFFFFu) {
        mc_fram_hdr_v2_empty(out_hdr);
        return MC_FRAM_HDR_STATE_FRESH;
    }
    memcpy(out_hdr, raw, MC_FRAM_HDR_SIZE);
    return MC_FRAM_HDR_STATE_CORRUPT;
}

/* Walker FRAM-записей: читает по 1 байту len (без массивов стека) и суммирует длины */
static NI uint16_t fram_walk(const mc_fram_io_t *io, uint32_t start_pos, uint32_t budget,
                             uint16_t max_count, uint32_t *out_bytes)
{
    uint32_t pos = start_pos % MC_FRAM_DATA_SIZE, sum = 0;
    uint16_t n = 0;
    while (n < max_count && budget >= MC_BUF_ENTRY_HDR_SIZE) {
        uint8_t len = 0;
        if (data_rw_retry(io, 0, pos, &len, 1, NULL) != 0) break;
        if (len == 0) break;
        uint32_t rec = (uint32_t)MC_BUF_ENTRY_HDR_SIZE + len;
        if (rec > budget) break;
        pos = mc_ring_advance(pos, rec, MC_FRAM_DATA_SIZE);
        sum += rec;
        budget -= rec;
        n++;
    }
    if (out_bytes) *out_bytes = sum;
    return n;
}

int mc_fram_migrated_measure_used(mc_fram_data_read_fn read_fn,
                                  uint32_t read_ptr, uint16_t msg_count, uint32_t *out_used)
{
    mc_fram_io_t io = {0};
    io.read_data = read_fn; io.max_retries = 1;
    uint32_t u = 0;
    uint16_t n = fram_walk(&io, read_ptr, MC_FRAM_DATA_SIZE, msg_count, &u);
    if (n != msg_count) return -2;
    if (out_used) *out_used = u;
    return 0;
}

uint16_t mc_fram_recount_valid_records(const mc_fram_io_t *io, uint32_t start_pos,
                                       uint32_t budget_bytes, uint16_t max_count,
                                       uint32_t *out_used_bytes)
{
    return fram_walk(io, start_pos, budget_bytes, max_count, out_used_bytes);
}

int mc_window_validate_commit_bytes(const uint8_t *window, uint16_t data_len,
                                    uint16_t commit_bytes, uint16_t *out_items)
{
    if (!window || commit_bytes > data_len) return -1;
    uint32_t pos = 0;
    uint16_t items = 0;
    while (pos < commit_bytes) {
        if (pos + MC_BUF_ENTRY_HDR_SIZE > commit_bytes) return -2;
        uint8_t len = window[pos];
        if (len == 0) return -3;
        uint32_t rec = (uint32_t)MC_BUF_ENTRY_HDR_SIZE + len;
        pos += rec;
        if (pos > commit_bytes) return -4;
        items++;
    }
    if (out_items) *out_items = items;
    return 0;
}

/* Walker снимка RAM-кольца: копирует в окно (win != NULL) либо только считает байты/число */
static NI uint16_t ram_walk(const uint8_t *ring, uint16_t tail, uint16_t head,
                            uint8_t *win, uint16_t max_win, uint16_t *out_bytes, bool *corrupt)
{
    uint32_t used = mc_ring_ram_used(head, tail), rel = 0;
    uint16_t win_pos = 0, n = 0;
    if (corrupt) *corrupt = false;
    while (rel < used) {
        if (used - rel < MC_BUF_ENTRY_HDR_SIZE) { if (corrupt) *corrupt = true; break; }
        uint8_t len = ring[(tail + rel) % MC_MSG_BUFFER_SIZE];
        if (len == 0) { if (corrupt) *corrupt = true; break; }
        uint32_t rec = (uint32_t)MC_BUF_ENTRY_HDR_SIZE + len;
        if (rel + rec > used) { if (corrupt) *corrupt = true; break; }
        if (win && win_pos + rec > max_win) break;
        if (win) {
            uint32_t p = (tail + rel) % MC_MSG_BUFFER_SIZE;
            if (p + rec <= MC_MSG_BUFFER_SIZE) {
                memcpy(win + win_pos, ring + p, rec);
            } else {
                uint32_t first = MC_MSG_BUFFER_SIZE - p;
                memcpy(win + win_pos, ring + p, first);
                memcpy(win + win_pos + first, ring, rec - first);
            }
        }
        win_pos = (uint16_t)(win_pos + rec);
        rel += rec;
        n++;
    }
    if (out_bytes) *out_bytes = win_pos;
    return n;
}

uint16_t mc_ram_ring_collect_prefix(const uint8_t *ring,
                                    uint32_t tail, uint32_t head,
                                    mc_ring_entry_ref_t *refs, uint16_t max_refs,
                                    uint16_t *out_bytes, bool *corrupt)
{
    uint16_t b = 0;
    uint16_t n = ram_walk(ring, (uint16_t)tail, (uint16_t)head, NULL, max_refs, &b, corrupt);
    if (refs) {
        uint32_t rel = 0;
        for (uint16_t i = 0; i < n; i++) {
            uint16_t rec = (uint16_t)(MC_BUF_ENTRY_HDR_SIZE + ring[((uint32_t)tail + rel) % MC_MSG_BUFFER_SIZE]);
            refs[i].offset = (uint16_t)rel;
            refs[i].rec_bytes = rec;
            rel += rec;
        }
    }
    if (out_bytes) *out_bytes = b;
    return n;
}

int mc_fram_read_hdr_retry(const mc_fram_io_t *io, mc_fram_hdr_t *parsed_v2,
                           mc_fram_hdr_state_t *state, int *last_rc)
{
    int rc = hdr_io_retry(io, 0, parsed_v2);
    if (last_rc) *last_rc = rc;
    if (rc != 0) return rc;
    uint8_t tmp[MC_FRAM_HDR_SIZE];
    memcpy(tmp, parsed_v2, sizeof(tmp));
    mc_fram_hdr_state_t st = mc_fram_hdr_parse_and_migrate(tmp, parsed_v2);
    if (state) *state = st;
    return 0;
}

int mc_fram_write_hdr_commit(const mc_fram_io_t *io, mc_fram_hdr_t *hdr)
{
    mc_fram_hdr_seal(hdr);
    return hdr_io_retry(io, 1, hdr);
}

/* Прямая запись записи срезами из RAM-кольца в FRAM с повтором всей записи с локального wp */
static NI int stream_ram_rec_retry(const mc_fram_io_t *io, const uint8_t *ram,
                                   uint32_t ram_off, uint32_t wp, uint32_t rec)
{
    uint8_t tries = io->max_retries ? io->max_retries : 1;
    for (uint8_t t = 0; t < tries; t++) {
        if (t && io->pump) io->pump();
        uint32_t done = 0;
        int rc = 0;
        while (done < rec) {
            uint32_t rpos = (ram_off + done) % MC_MSG_BUFFER_SIZE;
            uint32_t n = rec - done;
            if (n > MC_MSG_BUFFER_SIZE - rpos) n = MC_MSG_BUFFER_SIZE - rpos;
            uint32_t fpos = mc_ring_advance(wp, done, MC_FRAM_DATA_SIZE);
            uint32_t n1 = n;
            if (fpos + n1 > MC_FRAM_DATA_SIZE) n1 = MC_FRAM_DATA_SIZE - fpos;
            rc = io->write_data(MC_FRAM_DATA_BASE + fpos, ram + rpos, n1);
            if (rc == 0 && n > n1) rc = io->write_data(MC_FRAM_DATA_BASE, ram + rpos + n1, n - n1);
            if (rc != 0) break;
            done += n;
        }
        if (rc == 0) return 0;
    }
    return -2;
}

int32_t mc_fram_flush_ram_prefix(const mc_fram_io_t *io, const uint8_t *ram_ring,
                                 uint16_t tail, uint16_t head,
                                 mc_fram_hdr_t *out_committed_hdr, uint16_t *out_bytes)
{
    uint16_t valid_bytes = 0;
    uint16_t count = ram_walk(ram_ring, tail, head, NULL, 0, &valid_bytes, NULL);
    if (count == 0) return 0;

    mc_fram_hdr_t hdr;
    mc_fram_hdr_state_t st = MC_FRAM_HDR_STATE_FRESH;
    int lrc = 0;
    if (mc_fram_read_hdr_retry(io, &hdr, &st, &lrc) != 0 || st != MC_FRAM_HDR_STATE_V2_OK) {
        return -1;
    }
    if ((uint32_t)valid_bytes > mc_fram_avail_bytes(hdr.used_bytes) ||
        (uint32_t)hdr.msg_count + count > 0xFFFFu) {
        return -3;
    }

    uint32_t wp = hdr.write_ptr, rel = 0;
    for (uint16_t i = 0; i < count; i++) {
        uint32_t rec = (uint32_t)MC_BUF_ENTRY_HDR_SIZE + ram_ring[(tail + rel) % MC_MSG_BUFFER_SIZE];
        if (stream_ram_rec_retry(io, ram_ring, tail + rel, wp, rec) != 0) return -2;
        wp = mc_ring_advance(wp, rec, MC_FRAM_DATA_SIZE);
        rel += rec;
    }

    hdr.write_ptr = wp;
    hdr.used_bytes += valid_bytes;
    hdr.msg_count = (uint16_t)(hdr.msg_count + count);
    hdr.total_stored += count;
    if (mc_fram_write_hdr_commit(io, &hdr) != 0) return -1;
    if (out_committed_hdr) memcpy(out_committed_hdr, &hdr, sizeof(hdr));
    if (out_bytes) *out_bytes = valid_bytes;
    return count;
}

uint16_t mc_ram_peek_window(const uint8_t *ring, uint16_t tail, uint16_t head,
                            uint8_t *out_win, uint16_t max_win,
                            uint16_t *out_msgs, bool *out_corrupt)
{
    uint16_t bytes = 0;
    uint16_t n = ram_walk(ring, tail, head, out_win, max_win, &bytes, out_corrupt);
    if (out_msgs) *out_msgs = n;
    return bytes;
}

uint16_t mc_fram_peek_window_into(const mc_fram_io_t *io, uint32_t read_ptr,
                                  uint32_t used_bytes, uint16_t msg_count,
                                  uint8_t *out_win, uint16_t max_win,
                                  uint16_t *out_msgs, bool *out_transient, bool *out_corrupt)
{
    uint32_t pos = read_ptr % MC_FRAM_DATA_SIZE;
    uint32_t rem = (used_bytes > MC_FRAM_DATA_SIZE) ? MC_FRAM_DATA_SIZE : used_bytes;
    uint16_t win_pos = 0, n = 0;
    if (out_transient) *out_transient = false;
    if (out_corrupt) *out_corrupt = false;

    while (n < msg_count && rem >= MC_BUF_ENTRY_HDR_SIZE) {
        if ((uint32_t)(max_win - win_pos) < MC_BUF_ENTRY_HDR_SIZE) break;
        uint8_t len = 0;
        if (data_rw_retry(io, 0, pos, &len, 1, NULL) != 0) {
            if (out_transient) *out_transient = true;
            break;
        }
        if (len == 0) { if (out_corrupt) *out_corrupt = true; break; }
        uint32_t rec = (uint32_t)MC_BUF_ENTRY_HDR_SIZE + len;
        if (rec > rem) { if (out_corrupt) *out_corrupt = true; break; }
        if (win_pos + rec > max_win) break;

        if (data_rw_retry(io, 0, pos, out_win + win_pos, rec, NULL) != 0) {
            if (out_transient) *out_transient = true;
            break;
        }
        win_pos = (uint16_t)(win_pos + rec);
        pos = mc_ring_advance(pos, rec, MC_FRAM_DATA_SIZE);
        rem -= rec;
        n++;
    }
    if (out_msgs) *out_msgs = n;
    return win_pos;
}
