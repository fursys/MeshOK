#pragma once

/*
 * Чистый транзакционный протокол FRAM v2-кольца и RAM-кольца (этап 1, LP1).
 * Реализация компилируется одним компактным файлом mc_ring_proto.c и в LP, и в host-тесты.
 * Зависимости — только stdint/stdbool/stddef, обращения к FRAM через callbacks.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "meshcore_shared.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*mc_fram_data_read_fn)(uint32_t addr, uint8_t *buf, uint32_t len);
typedef int (*mc_fram_data_write_fn)(uint32_t addr, const uint8_t *buf, uint32_t len);
typedef int (*mc_fram_hdr_read_fn)(mc_fram_hdr_t *out);
typedef int (*mc_fram_hdr_sealed_write_fn)(const mc_fram_hdr_t *hdr);
typedef void (*mc_ring_pump_fn)(void);

typedef struct mc_fram_io {
    mc_fram_data_read_fn read_data;
    mc_fram_data_write_fn write_data;
    mc_fram_hdr_read_fn read_hdr;
    mc_fram_hdr_sealed_write_fn write_hdr_sealed;
    mc_ring_pump_fn pump;
    uint8_t max_retries;
} mc_fram_io_t;

typedef enum {
    MC_FRAM_HDR_STATE_V2_OK = 0,
    MC_FRAM_HDR_STATE_FROM_V1,
    MC_FRAM_HDR_STATE_FRESH,
    MC_FRAM_HDR_STATE_CORRUPT,
} mc_fram_hdr_state_t;

typedef struct {
    uint16_t offset;
    uint16_t rec_bytes;
} mc_ring_entry_ref_t;

/* Маленькие арифметические inline-хелперы */
static inline uint16_t mc_ring_ram_used(uint16_t head, uint16_t tail)
{
    return (head >= tail) ? (uint16_t)(head - tail) : (uint16_t)(MC_MSG_BUFFER_SIZE - tail + head);
}

static inline uint32_t mc_fram_avail_bytes(uint32_t used_bytes)
{
    return (used_bytes <= MC_FRAM_DATA_SIZE) ? (MC_FRAM_DATA_SIZE - used_bytes) : 0;
}

static inline uint32_t mc_ring_advance(uint32_t pos, uint32_t bytes, uint32_t ring_size)
{
    if (ring_size == 0) return 0;
    uint32_t s = pos + bytes; /* callers передают bytes < ring_size (чанки <=32/записи <=265 Б при кольцах >=2048 Б) */
    if (s >= ring_size) s -= ring_size;
    return s;
}

/* Функции ядра буфера — единая реализация в mc_ring_proto.c (не размножаются инлайнингом в LP RAM) */
uint16_t mc_fram_crc16_nib(const uint8_t *data, uint32_t len);
uint16_t mc_fram_hdr_crc(const mc_fram_hdr_t *h);
void mc_fram_hdr_seal(mc_fram_hdr_t *h);
bool mc_fram_hdr_v2_is_valid(const mc_fram_hdr_t *h);
void mc_fram_hdr_v2_empty(mc_fram_hdr_t *h);

void mc_ring_ram_read_bytes(const uint8_t *ring, uint32_t ring_size,
                            uint32_t pos, uint8_t *out, uint32_t len);
int mc_fram_write_ring_bytes(mc_fram_data_write_fn write_fn,
                             uint32_t pos, const uint8_t *buf, uint32_t len);
int mc_fram_read_ring_bytes(mc_fram_data_read_fn read_fn,
                            uint32_t pos, uint8_t *buf, uint32_t len);

mc_fram_hdr_state_t mc_fram_hdr_parse_and_migrate(const uint8_t raw[MC_FRAM_HDR_SIZE],
                                                  mc_fram_hdr_t *out_hdr);
int mc_fram_migrated_measure_used(mc_fram_data_read_fn read_fn,
                                  uint32_t read_ptr, uint16_t msg_count, uint32_t *out_used);
uint16_t mc_fram_recount_valid_records(const mc_fram_io_t *io, uint32_t start_pos,
                                       uint32_t budget_bytes, uint16_t max_count,
                                       uint32_t *out_used_bytes);

int mc_window_validate_commit_bytes(const uint8_t *window, uint16_t data_len,
                                    uint16_t commit_bytes, uint16_t *out_items);
uint16_t mc_ram_ring_collect_prefix(const uint8_t *ring,
                                    uint32_t tail, uint32_t head,
                                    mc_ring_entry_ref_t *refs, uint16_t max_refs,
                                    uint16_t *out_bytes, bool *corrupt);

int mc_fram_read_hdr_retry(const mc_fram_io_t *io, mc_fram_hdr_t *parsed_v2,
                           mc_fram_hdr_state_t *state, int *last_rc);
int mc_fram_write_hdr_commit(const mc_fram_io_t *io, mc_fram_hdr_t *hdr);

int32_t mc_fram_flush_ram_prefix(const mc_fram_io_t *io, const uint8_t *ram_ring,
                                 uint16_t tail, uint16_t head,
                                 mc_fram_hdr_t *out_committed_hdr, uint16_t *out_bytes);
uint16_t mc_ram_peek_window(const uint8_t *ring, uint16_t tail, uint16_t head,
                            uint8_t *out_win, uint16_t max_win,
                            uint16_t *out_msgs, bool *out_corrupt);
uint16_t mc_fram_peek_window_into(const mc_fram_io_t *io, uint32_t read_ptr,
                                  uint32_t used_bytes, uint16_t msg_count,
                                  uint8_t *out_win, uint16_t max_win,
                                  uint16_t *out_msgs, bool *out_transient, bool *out_corrupt);

#ifdef __cplusplus
}
#endif
