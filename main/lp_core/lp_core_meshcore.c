/*
 * lp_core_meshcore.c
 *
 * LP-core firmware for MeshCore LoRa on ESP32-P4.
 *
 * Architecture: interrupt-driven WFI loop.
 *
 *   Interrupt sources:
 *     1. LP_IO  – DIO1 posedge  → SX1262 RxDone / TxDone / CRC error
 *     2. LP_PMU/SW – HP→LP software interrupt → new TX command ready
 *     3. LP_TIMER – one-shot → TX watchdog / button debounce
 *
 *   Main loop:
 *     while(1) { wfi; process flags set by ISRs; }
 *
 * Responsibilities:
 *   - Drive SX1262 via LP SPI, stay in continuous RX
 *   - On DIO1 (RxDone): read packet, filter, store in ring buffer
 *   - On DIO1 (TxDone): mark TX result, return to RX
 *   - On SW interrupt: process HP→LP TX command immediately
 *   - Monitor SLEEP button
 *   - Wake HP-core when buffer is near-full or button pressed
 *
 * GPIO mapping is configured in pins_config.h via sx1262_regs.h.
 */

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "sdkconfig.h"

#include "hal/rtc_io_ll.h"
#include "ulp_lp_core_utils.h"
#include "ulp_lp_core_gpio.h"
#include "ulp_lp_core_spi.h"
#include "ulp_lp_core_print.h"
#include "ulp_lp_core_interrupts.h"  /* ulp_lp_core_intr_enable(), LP_CORE_ISR_ATTR */
#include "ulp_lp_core_lp_timer_shared.h" /* ulp_lp_core_lp_timer_set_wakeup_time() */
#include "hal/clk_tree_ll.h"             /* clk_ll_rtc_slow_load_cal()           */
#include "riscv/rvruntime-frames.h"      /* RvExcFrame for panic handler */

#include "sx1262_regs.h"
#include "lp_core_sx1262.h"
#include "lp_core_fram.h"
#include "lp_core_acl.h"
#include "../meshcore_shared.h"
#include "../mc_ring_proto.h"
#if !CONFIG_MESHOK_LP_PRINTF_ENABLE
#undef lp_core_printf
#define lp_core_printf(...) ((void)0)
#endif
#include "axp202_driver.h"
#include "lp_crypto.h"
#include "ds3231m_driver.h"
#include "lp_uart_debug.h"
#include <time.h>

/* Event-driven model:
 * - LP-core sleeps in WFI until a real event arrives.
 * - DIO1 IRQ wakes LP-core for RX/TX completion.
 * - HP-core uses PMU/SW interrupt for immediate commands.
 * - LP timer is kept only for TX watchdog and button debounce. */
#define LP_TIMER_IDLE_US   ((uint64_t)CONFIG_MESHOK_LP_IDLE_POLL_MS * 1000ULL)
#define LP_TIMER_TX_US     ((uint64_t)CONFIG_MESHOK_LP_TX_POLL_MS * 1000ULL)

/* LP SPI timeout: finite value to prevent LP-core from hanging forever
 * if the SPI bus locks up.  The LP-core runs at ~20 MHz, each loop
 * iteration is ~4 instructions, so 500000 ≈ 100 ms — ample for any
 * SX1262 SPI transaction (max ~1 ms for 60-byte chunk at 1 MHz). */
#define LP_SPI_TIMEOUT  500000

/* ===================================================================
 * Shared state – this global lives in LP RAM, visible to HP-core
 * via the generated extern  ulp_meshcore_shared
 * =================================================================== */
meshcore_shared_t meshcore_shared;
static bool lp_SQW_pulse = false;
static uint64_t last_sync_ts = 0;

/* LP-core–private state (also in LP RAM BSS) */
static uint32_t s_debounce_cnt;      /* SLEEP button debounce counter     */

/* ---- Interrupt Event Queue (Dual Priority) ---- */
typedef enum {
    LP_EVENT_NONE = 0,
    LP_EVENT_RADIO_DIO1,
    LP_EVENT_POWER_IRQ,
    LP_EVENT_SW_CMD,
    LP_EVENT_TIMER,
    LP_EVENT_BUTTON
} lp_event_type_t;

typedef struct {
    lp_event_type_t type;
    uint32_t data;
} lp_event_t;

typedef enum {
    LP_PRIO_NORMAL = 0,
    LP_PRIO_HIGH   = 1
} lp_event_prio_t;

#define LP_EVENT_QUEUE_SIZE_HIGH   8
#define LP_EVENT_QUEUE_SIZE_NORMAL 16

static struct {
    lp_event_t high_events[LP_EVENT_QUEUE_SIZE_HIGH];
    volatile uint8_t high_head;
    volatile uint8_t high_tail;

    lp_event_t norm_events[LP_EVENT_QUEUE_SIZE_NORMAL];
    volatile uint8_t norm_head;
    volatile uint8_t norm_tail;
} s_event_queues;

static bool lp_queue_push(lp_event_prio_t prio, lp_event_type_t type, uint32_t data)
{
    if (prio == LP_PRIO_HIGH) {
        uint8_t next_tail = (s_event_queues.high_tail + 1) % LP_EVENT_QUEUE_SIZE_HIGH;
        if (next_tail == s_event_queues.high_head) return false;
        s_event_queues.high_events[s_event_queues.high_tail].type = type;
        s_event_queues.high_events[s_event_queues.high_tail].data = data;
        s_event_queues.high_tail = next_tail;
    } else {
        uint8_t next_tail = (s_event_queues.norm_tail + 1) % LP_EVENT_QUEUE_SIZE_NORMAL;
        if (next_tail == s_event_queues.norm_head) return false;
        s_event_queues.norm_events[s_event_queues.norm_tail].type = type;
        s_event_queues.norm_events[s_event_queues.norm_tail].data = data;
        s_event_queues.norm_tail = next_tail;
    }
    return true;
}

static bool lp_queue_pop_high(lp_event_t *event)
{
    if (s_event_queues.high_head == s_event_queues.high_tail) return false;
    *event = s_event_queues.high_events[s_event_queues.high_head];
    s_event_queues.high_head = (s_event_queues.high_head + 1) % LP_EVENT_QUEUE_SIZE_HIGH;
    return true;
}

static bool lp_queue_pop_normal(lp_event_t *event)
{
    if (s_event_queues.norm_head == s_event_queues.norm_tail) return false;
    *event = s_event_queues.norm_events[s_event_queues.norm_head];
    s_event_queues.norm_head = (s_event_queues.norm_head + 1) % LP_EVENT_QUEUE_SIZE_NORMAL;
    return true;
}

static bool lp_queues_is_empty(void)
{
    return (s_event_queues.high_head == s_event_queues.high_tail) &&
           (s_event_queues.norm_head == s_event_queues.norm_tail);
}

volatile uint32_t s_flag_tx_active;         /* TX in progress            */
volatile uint32_t s_lora_req;               /* LoRa SPI priority request */

/* Error codes for restartable transactions */
/* Компактная побитово точная замена libgcc __udivdi3 (32-битные операции, без _clz таблицы 256 Б и кода 778 Б).
 * Освобождает LP RAM под стек без изменения результатов 64-битного деления в радио/таймере. */
__attribute__((noinline))
unsigned long long __udivdi3(unsigned long long n, unsigned long long d)
{
    if (d == 0) return ~0ULL;
    uint32_t nlo = (uint32_t)n, nhi = (uint32_t)(n >> 32);
    uint32_t dlo = (uint32_t)d, dhi = (uint32_t)(d >> 32);
    uint32_t rlo = 0, rhi = 0, qlo = 0, qhi = 0;
    for (int i = 0; i < 64; i++) {
        uint32_t ntop = nhi >> 31;
        nhi = (nhi << 1) | (nlo >> 31);
        nlo <<= 1;
        uint32_t rold = rlo;
        rlo = (rlo << 1) | ntop;
        rhi = (rhi << 1) | (rold >> 31);
        qhi = (qhi << 1) | (qlo >> 31);
        qlo <<= 1;
        if ((rhi > dhi) || (rhi == dhi && rlo >= dlo)) {
            uint32_t rprev = rlo;
            rlo -= dlo;
            rhi = rhi - dhi - (rprev < dlo ? 1u : 0u);
            qlo |= 1u;
        }
    }
    return ((unsigned long long)qhi << 32) | qlo;
}

#define ERR_LP_OK            0
#define ERR_LP_ABORTED      -2

static void process_sx1262_irq(void);

static void axp202_refresh_metrics(void)
{
    uint16_t battery_mv = 0;
    uint16_t charge_ma = 0;
    uint16_t discharge_ma = 0;
    axp202_psu_t psu = AXP202_PSU_BAT;

    if (axp202_read_battery_voltage(&battery_mv) == 0) {
        meshcore_shared.axp202_battery_mv = battery_mv;
    }
    if (axp202_read_charge_current(&charge_ma) == 0) {
        meshcore_shared.axp202_charge_ma = charge_ma;
    }
    if (axp202_read_discharge_current(&discharge_ma) == 0) {
        meshcore_shared.axp202_discharge_ma = discharge_ma;
    }
    if (axp202_get_power_source(&psu) == 0) {
        meshcore_shared.axp202_power_source = (uint8_t)psu;
    }
    meshcore_shared.axp202_charging = (psu != AXP202_PSU_BAT) ? 1 : (charge_ma > 0 ? 1 : 0);
}

static void axp202_refresh_register_cache(void)
{
    axp202_refresh_metrics();
    meshcore_shared.axp202_seq++;
}

/* ===================================================================
 *  Packet filtering  (no decryption needed!)
 *
 *  Raw wire format: [header:1] [transport_codes:0/4] [path_len_enc:1] [path:N] [payload…]
 *
 *  MeshCore v1.11+ path encoding:
 *    path_len_enc bits [5:0] = hash count (0-63 hops)
 *    path_len_enc bits [7:6] = hash size code (0=1 byte, 1=2 bytes, 2=3 bytes)
 *    path_bytes = hash_count * hash_size
 *
 *  For unicast types (TXT_MSG, REQ, RESPONSE, PATH, ANON_REQ):
 *      payload[0] = dest_hash  → match against identity_hash
 *  For group types (GRP_TXT, GRP_DATA):
 *      payload[0] = channel_hash  → match against channel_hashes[]
 *  For ADVERT, ACK, CONTROL, TRACE:
 *      always accept (useful for contact discovery & protocol)
 * =================================================================== */

static bool filter_packet(const uint8_t *raw, uint8_t len)
{
    if (len < 3) return false;   /* too short */

    uint8_t header = raw[0];
    if (mc_get_payload_ver(header) > MC_PAYLOAD_VER_1) return false;

    uint8_t ptype  = mc_get_payload_type(header);
    bool    has_tc = mc_has_transport_codes(header);

    /* Calculate payload start offset */
    uint8_t idx = 1;                        /* skip header            */
    if (has_tc) idx += 4;                   /* skip transport codes   */
    if (idx >= len) return false;

    /* MeshCore v1.11+: path_len is encoded, not direct byte count */
    uint8_t path_len_enc = raw[idx++];      /* encoded path_len       */
    if (!mc_path_is_valid(path_len_enc)) return false;  /* invalid encoding */

    uint8_t path_bytes = mc_path_get_byte_len(path_len_enc);
    idx += path_bytes;                      /* skip path bytes        */
    if (idx >= len) return false;
    if ((uint16_t)(len - idx) > MC_MAX_PACKET_PAYLOAD) return false;

    uint8_t first_payload_byte = raw[idx];

    switch (ptype) {
    /* Unicast: compare dest_hash (payload[0]) with our identity */
    case MC_TYPE_TXT_MSG:
    case MC_TYPE_REQ:
    case MC_TYPE_RESPONSE:
    case MC_TYPE_PATH:
    case MC_TYPE_ANON_REQ: {
        if (first_payload_byte != meshcore_shared.identity_hash) return false;

        /* If auto-add is restricted, only allow messages from known or pending contacts */
        uint8_t aam = meshcore_shared.config_auto_add_mode;
        if (aam != MC_AUTO_ADD_ALL) {
            bool sender_ok = false;
            /* Try possible src_hash positions (payload[1..3]) */
            for (uint8_t hs = 1; hs <= 3; hs++) {
                if (idx + hs >= len) break;
                uint8_t src_prefix = raw[idx + hs];
                if (lp_acl_exists(src_prefix) || lp_acl_is_pending_ecdh(src_prefix)) {
                    sender_ok = true;
                    break;
                }
            }
            if (!sender_ok) return false;
        }
        return true;
    }

    /* Group: compare channel_hash (payload[0]) with subscribed channels */
    case MC_TYPE_GRP_TXT:
    case MC_TYPE_GRP_DATA: {
        uint8_t n_ch = meshcore_shared.num_channels;
        if (n_ch > MC_MAX_CHANNELS) n_ch = MC_MAX_CHANNELS;
        for (uint8_t i = 0; i < n_ch; i++) {
            if (first_payload_byte == meshcore_shared.channel_hashes[i])
                return true;
        }
        return false;
    }

    /* Always accept these (useful even without decryption) */
    case MC_TYPE_ADVERT: {
        /*
         * ADVERT payload (MeshCore wire format):
         *   [pub_key:32][timestamp:4][signature:64][app_data...]
         * app_data[0] = flags: bits[3:0] = type (1=chat 2=repeater 3=room 4=sensor)
         */
        #define LP_ADVERT_APPDATA_OFF  100
        if (len - idx >= LP_ADVERT_APPDATA_OFF + 1) {
            /* Drop our own advertisement before anything else: storing it
             * would cost RAM/FRAM space and wake HP-core for nothing, and
             * the 1-byte identity_hash is far too collision-prone (1/256)
             * to filter on. Requires the full 32-byte key from HP-core. */
            if (meshcore_shared.self_pub_key_valid &&
                memcmp(&raw[idx], meshcore_shared.self_pub_key,
                       MC_PUB_KEY_SIZE) == 0) {
                return false;
            }

            uint8_t flags = raw[idx + LP_ADVERT_APPDATA_OFF];
            uint8_t contact_type = flags & 0x0F;

            /* Reject ADVERT with unknown/invalid contact type.
             * Valid values: 1 (chat), 2 (repeater), 3 (room), 4 (sensor). */
            if (contact_type == 0 || contact_type > MC_CONTACT_SENSOR) {
                return false;
            }

            /* Bypass auto-add filter for already-known senders: HP-core
             * must receive their ADVERTs to refresh `last_seen` and other
             * contact fields regardless of the current auto-add mode.
             * This is a fast LP-RAM lookup (lp_acl_index[]), no FRAM I/O. */
            bool known_sender = lp_acl_exists(first_payload_byte);

            /* Auto-add filter: applies only to NEW (unknown) senders.
             * Accept only the contact type selected by the "Auto-add
             * contacts from advert" setting (meshcore_shared
             * .config_auto_add_mode).  HP-core relies on this filter and
             * does not re-check the auto-add mode. */
            bool should_accept = known_sender;
            if (!should_accept) {
                uint8_t aam = meshcore_shared.config_auto_add_mode;
                switch (aam) {
                case MC_AUTO_ADD_ALL:
                    should_accept = true;
                    break;
                case MC_AUTO_ADD_CHAT:
                    should_accept = (contact_type == MC_CONTACT_CHAT);
                    break;
                case MC_AUTO_ADD_REPEATERS:
                    should_accept = (contact_type == MC_CONTACT_REPEATER);
                    break;
                case MC_AUTO_ADD_NONE:
                default:
                    should_accept = false;
                    break;
                }
            }

            if (should_accept) {
                /* Only NEW Chat contacts go to the pending-ECDH list:
                 * HP-core will compute the shared secret at early wakeup
                 * (WAKEUP_REASON_NEW_CONTACT) — before the full drain cycle.
                 * Existing contacts already have a secret in ACL. */
                if (!known_sender && contact_type == MC_CONTACT_CHAT) {
                    /* first_payload_byte == raw[idx] == pub_key[0];
                     * the full pub_key lives at raw[idx..idx+31]. */
                    lp_acl_add_pending_ecdh(first_payload_byte, &raw[idx]);
                }
                return true;
            }
        }
        return false; /* Dropped by filter or malformed */
    }
    case MC_TYPE_ACK:
    case MC_TYPE_CONTROL:
    case MC_TYPE_TRACE:
    case MC_TYPE_MULTIPART:
        return true;

    default:
        return false;
    }
}

/* ===================================================================
 *  FRAM Message Buffer — overflow storage when RAM ring buffer is full
 * =================================================================== */

typedef struct {
    uint8_t valid;
    uint8_t source;          /* RX_SRC_FRAM or RX_SRC_RAM */
    uint16_t peek_bytes;     /* размер открытого окна в dump_buffer */
    uint16_t peek_msgs;      /* число записей в открытом окне */
    uint16_t start_msg_count;/* снимок msg_count FRAM на момент PEEK (для идемпотентного коммита) */
    uint32_t start_pos;      /* начальный read_ptr (FRAM) или buf_tail (RAM) */
    uint32_t start_used_bytes; /* снимок used_bytes FRAM на момент PEEK */
} mc_pending_peek_t;

static mc_pending_peek_t s_pending_peek;
static bool s_flush_in_progress = false;
#if CONFIG_MESHOK_MC_TEST_FAULTS
static uint8_t s_test_lora_sticky;
#endif

static uint32_t s_cached_fram_avail = MC_FRAM_DATA_SIZE;

static void sync_fram_mirrors(const mc_fram_hdr_t *h)
{
    meshcore_shared.fram_msg_count = h->msg_count;
    meshcore_shared.fram_msg_total_stored = h->total_stored;
    meshcore_shared.fram_pending_drain = (h->msg_count > 0) ? 1 : 0;
    s_cached_fram_avail = mc_fram_avail_bytes(h->used_bytes);
}

static inline void lp_request_wakeup_reason(uint8_t reason)
{
    if (reason == WAKEUP_REASON_SLEEP_BUTTON ||
        meshcore_shared.wakeup_reason != WAKEUP_REASON_SLEEP_BUTTON) {
        meshcore_shared.wakeup_reason = reason;
    }
}

static inline void lp_note_ring_full_drop(void)
{
    uint16_t d = meshcore_shared.ring_full_drops;
    if (d != UINT16_MAX) meshcore_shared.ring_full_drops = (uint16_t)(d + 1u);
}

/* Cooperative pump LoRa high-priority событий между bounded retry FRAM:
 * снимает s_lora_req, обслуживает накопившиеся DIO1 IRQ (без рекурсии) и возвращает управление. */
static void lp_ring_lora_pump(void)
{
#if CONFIG_MESHOK_MC_TEST_FAULTS
    s_lora_req = s_test_lora_sticky ? 1u : 0u;
#else
    /* Не вызываем process_sx1262_irq из глубокого стека FRAM (цепочка IRQ->ACK->HMAC >2 КБ стека):
     * DIO1 остаётся в high-очереди и обрабатывается главным циклом LP на верхнем уровне стека
     * сразу после завершения текущей команды. */
    s_lora_req = 0;
#endif
}

static int lp_io_read_hdr_cb(mc_fram_hdr_t *out)
{
    return fram_read(MC_FRAM_MSG_BASE, (uint8_t *)out, MC_FRAM_HDR_SIZE);
}

static int lp_io_write_hdr_cb(const mc_fram_hdr_t *hdr)
{
    mc_fram_hdr_t w = *hdr;
    mc_fram_hdr_seal(&w);
    return fram_write(MC_FRAM_MSG_BASE, (const uint8_t *)&w, MC_FRAM_HDR_SIZE);
}

static const mc_fram_io_t s_lp_fram_io = {
    .read_data = fram_read,
    .write_data = fram_write,
    .read_hdr = lp_io_read_hdr_cb,
    .write_hdr_sealed = lp_io_write_hdr_cb,
    .pump = lp_ring_lora_pump,
    .max_retries = CONFIG_MESHOK_LP_FRAM_RETRY_MAX,
};

/* Читает заголовок как валидный v2; при v1 мигрирует (с точным пересчётом used_bytes), при FRESH/CORRUPT
 * инициализирует новый v2 с явной диагностикой (никакого молчаливого обнуления msg_count). */
static __attribute__((noinline)) int lp_load_or_migrate_hdr(const mc_fram_io_t *io, mc_fram_hdr_t *out_hdr)
{
    mc_fram_hdr_t hdr;
    mc_fram_hdr_state_t st = MC_FRAM_HDR_STATE_FRESH;
    int lrc = 0;
    if (mc_fram_read_hdr_retry(io, &hdr, &st, &lrc) != 0) {
        return (lrc == -2) ? -2 : -1;
    }

    if (st == MC_FRAM_HDR_STATE_V2_OK) {
        *out_hdr = hdr;
        return 0;
    }

    if (st == MC_FRAM_HDR_STATE_CORRUPT) {
        memcpy(meshcore_shared.dump_buffer, (const uint8_t *)&hdr, MC_FRAM_HDR_SIZE);
        lp_core_printf("LP: FRAM hdr CORRUPT reset to clean v2 (explicit)\n");
        mc_fram_hdr_v2_empty(&hdr);
        meshcore_shared.rx_diag_flags |= MC_RX_DIAG_FRAM_HDR_CORRUPT;
    } else if (st == MC_FRAM_HDR_STATE_FROM_V1) {
        uint32_t measured = 0;
        int mrc = -1;
        for (uint8_t t = 0; t < CONFIG_MESHOK_LP_FRAM_RETRY_MAX && mrc != 0; t++) {
            if (t) lp_ring_lora_pump();
            mrc = mc_fram_migrated_measure_used(fram_read, hdr.read_ptr, hdr.msg_count, &measured);
        }
        if (mrc == 0 && measured > 0) hdr.used_bytes = measured;
        else meshcore_shared.rx_diag_flags |= MC_RX_DIAG_CORRUPT_RESYNC;
        mc_fram_hdr_seal(&hdr);
    } else {
        mc_fram_hdr_v2_empty(&hdr);
    }

    if (mc_fram_write_hdr_commit(io, &hdr) != 0) return -1;
    *out_hdr = hdr;
    sync_fram_mirrors(&hdr);
    return 0;
}

static void fram_init_msg_buffer(void)
{
    const mc_fram_io_t *io = &s_lp_fram_io;
    mc_fram_hdr_t hdr;
    int rc = lp_load_or_migrate_hdr(io, &hdr);
    meshcore_shared.fram_msg_initialized = (rc == 0) ? 1 : 0;
    if (rc == 0) {
        lp_core_printf("LP: FRAM v2 msg buffer ready count=%u\n", (unsigned)hdr.msg_count);
    }
}


/* Сброс снимка RAM [tail..head] во FRAM. Возвращает int32_t: >=0 число сброшенных сообщений,
 * <0 ошибка (-2 s_lora_req исчерпание, -3 нет места, -1 сбой). RAM очищается только до снимка
 * после верифицированного коммита заголовка FRAM (ложный Post-write flush OK исключён). */
static int32_t flush_ram_to_fram(void)
{
    if (s_flush_in_progress) return 0;
    /* Защита открытого RAM-окна от сброса: peek/commit/abort в окне HP. */
    if (s_pending_peek.valid && s_pending_peek.source == RX_SRC_RAM) return 0;

    uint16_t tail = meshcore_shared.buf_tail;
    uint16_t head = meshcore_shared.buf_head;
    if (tail == head) return 0;

    s_flush_in_progress = true;
#if CONFIG_MESHOK_MC_TEST_FAULTS
    if (s_test_lora_sticky) s_lora_req = 1;
#endif
    const mc_fram_io_t *io = &s_lp_fram_io;
    mc_fram_hdr_t committed_hdr;
    uint16_t committed_bytes = 0;
    int32_t cnt = mc_fram_flush_ram_prefix(io, meshcore_shared.buffer, tail, head,
                                           &committed_hdr, &committed_bytes);
    s_flush_in_progress = false;

    if (cnt > 0) {
        /* Двигаем только хвост до позиции после сброшенного префикса (пакеты, принятые во время pump, остаются) */
        uint16_t new_tail = (uint16_t)((tail + committed_bytes) % MC_MSG_BUFFER_SIZE);
        meshcore_shared.buf_tail = new_tail;
        sync_fram_mirrors(&committed_hdr);
        lp_core_printf("LP: FRAM flush %u msgs (%u bytes) fram_count=%u\n",
                       (unsigned)cnt, (unsigned)committed_bytes, (unsigned)committed_hdr.msg_count);
    } else {
        lp_core_printf("LP: FRAM flush rc=%d (RAM kept, no clear)\n", (int)cnt);
    }
    return cnt;
}

static __attribute__((noinline)) void rx_peek_window(void)
{
    if (s_pending_peek.valid) {
        meshcore_shared.dump_state = DUMP_STATE_READY;
        return;
    }

    const mc_fram_io_t *io = &s_lp_fram_io;
    mc_fram_hdr_t hdr;
    uint16_t wbytes = 0, wmsgs = 0, start_mc = 0;
    uint32_t start_pos = 0, start_used = 0;
    uint8_t source = 0;

    if (!meshcore_shared.fram_msg_initialized) fram_init_msg_buffer();
    if (meshcore_shared.fram_msg_initialized && mc_fram_read_hdr_retry(io, &hdr, NULL, NULL) == 0 &&
        hdr.msg_count > 0 && hdr.used_bytes > 0) {
        bool transient = false, corrupt = false;
        wbytes = mc_fram_peek_window_into(io, hdr.read_ptr, hdr.used_bytes, hdr.msg_count,
                                          meshcore_shared.dump_buffer, MC_DUMP_BUFFER_SIZE,
                                          &wmsgs, &transient, &corrupt);
        if (wbytes > 0) {
            source = RX_SRC_FRAM;
            start_pos = hdr.read_ptr; start_used = hdr.used_bytes; start_mc = hdr.msg_count;
        } else {
            if (transient) meshcore_shared.rx_diag_flags |= MC_RX_DIAG_PEEK_RETRY_LORA;
            else if (corrupt) meshcore_shared.rx_diag_flags |= MC_RX_DIAG_FRAM_HDR_CORRUPT;
        }
    } else {
        uint16_t tail = meshcore_shared.buf_tail, head = meshcore_shared.buf_head;
        if (tail != head) {
            bool corrupt = false;
            wbytes = mc_ram_peek_window(meshcore_shared.buffer, tail, head,
                                        meshcore_shared.dump_buffer, MC_DUMP_BUFFER_SIZE, &wmsgs, &corrupt);
            if (wbytes > 0) {
                source = RX_SRC_RAM;
                start_pos = tail; start_used = mc_ring_ram_used(head, tail); start_mc = wmsgs;
            } else if (corrupt) {
                meshcore_shared.buf_tail = (uint16_t)((tail + MC_BUF_ENTRY_HDR_SIZE) % MC_MSG_BUFFER_SIZE);
                meshcore_shared.rx_diag_flags |= MC_RX_DIAG_CORRUPT_RESYNC;
            }
        }
    }

    if (wbytes > 0 && source != 0) {
        s_pending_peek.valid = 1;
        s_pending_peek.source = source;
        s_pending_peek.peek_bytes = wbytes;
        s_pending_peek.peek_msgs = wmsgs;
        s_pending_peek.start_pos = start_pos;
        s_pending_peek.start_used_bytes = start_used;
        s_pending_peek.start_msg_count = start_mc;
        meshcore_shared.dump_data_len = wbytes;
        meshcore_shared.dump_msg_count = wmsgs;
    } else {
        meshcore_shared.dump_data_len = 0;
        meshcore_shared.dump_msg_count = 0;
    }
    meshcore_shared.dump_state = DUMP_STATE_READY;
}

/* Коммит окна RX_COMMIT (6.3.5): двигает ровно один курсор после проверки границы. */
static __attribute__((noinline)) void rx_commit_window(void)
{
    if (!s_pending_peek.valid) {
        /* Идемпотентный повтор после потерянного ответа: повторного сдвига указателей НЕТ */
        meshcore_shared.dump_state = DUMP_STATE_IDLE;
        return;
    }

    uint16_t cb = meshcore_shared.rx_commit_bytes;
    uint16_t committed_items = 0;
    if (cb > s_pending_peek.peek_bytes ||
        mc_window_validate_commit_bytes(meshcore_shared.dump_buffer,
                                        meshcore_shared.dump_data_len, cb, &committed_items) != 0 ||
        committed_items > s_pending_peek.peek_msgs ||
        (cb == s_pending_peek.peek_bytes && committed_items != s_pending_peek.peek_msgs)) {
        meshcore_shared.rx_diag_flags |= MC_RX_DIAG_COMMIT_REJECT;
        return; /* окно остаётся открытым; HP может повторить корректно или сделать RX_ABORT */
    }

    if (s_pending_peek.source == RX_SRC_FRAM) {
        const mc_fram_io_t *io = &s_lp_fram_io;
        mc_fram_hdr_t cur;
        mc_fram_hdr_state_t st = MC_FRAM_HDR_STATE_FRESH;
        if (mc_fram_read_hdr_retry(io, &cur, &st, NULL) != 0 || st != MC_FRAM_HDR_STATE_V2_OK) {
            meshcore_shared.rx_diag_flags |= MC_RX_DIAG_COMMIT_IO_FAIL;
            return;
        }

        if (cur.read_ptr != s_pending_peek.start_pos) {
            meshcore_shared.rx_diag_flags |= MC_RX_DIAG_COMMIT_POS_MISMATCH;
            return;
        }
        if (cur.used_bytes < cb || cur.msg_count < committed_items) {
            meshcore_shared.rx_diag_flags |= MC_RX_DIAG_COMMIT_IO_FAIL;
            return;
        }

        /* Вычитаем из актуального cur: пока окно было открыто, flush мог дописать хвост FRAM */
        cur.read_ptr = mc_ring_advance(cur.read_ptr, cb, MC_FRAM_DATA_SIZE);
        cur.used_bytes -= cb;
        cur.msg_count = (uint16_t)(cur.msg_count - committed_items);
        cur.total_drained += committed_items;
        if (mc_fram_write_hdr_commit(io, &cur) != 0) {
            meshcore_shared.rx_diag_flags |= MC_RX_DIAG_COMMIT_IO_FAIL;
            return;
        }
        sync_fram_mirrors(&cur);
        s_pending_peek.valid = 0;
        meshcore_shared.dump_state = DUMP_STATE_IDLE;
    } else {
        /* RAM источник */
        if (meshcore_shared.buf_tail != (uint16_t)s_pending_peek.start_pos) {
            meshcore_shared.rx_diag_flags |= MC_RX_DIAG_COMMIT_POS_MISMATCH;
            return;
        }
        meshcore_shared.buf_tail = (uint16_t)mc_ring_advance(s_pending_peek.start_pos, cb, MC_MSG_BUFFER_SIZE);
        s_pending_peek.valid = 0;
        meshcore_shared.dump_state = DUMP_STATE_IDLE;
    }
}

/* Maximum possible buffer entry size: header(10) + max raw packet(255).
 * Used for the post-write fullness check — guarantees the next packet will
 * always fit regardless of its actual size. A few bytes of wasted space
 * at the end of the buffer are an acceptable trade-off. */
#define STORE_MAX_ENTRY  (MC_BUF_ENTRY_HDR_SIZE + MC_MAX_TRANS_UNIT)

/* ===================================================================
 *  Store a packet in the shared ring buffer
 * =================================================================== */
static void store_packet(const uint8_t *raw, uint8_t len, int8_t snr)
{
    uint16_t needed = (uint16_t)(MC_BUF_ENTRY_HDR_SIZE + len);

    /* Pre-check: enough room for THIS packet. If not, retry flush into FRAM first.
     * При транзиентном -2 (s_lora_req) делаем одну повторную попытку до решения о дропе. */
    if (mc_buf_free(&meshcore_shared) < needed) {
        int32_t flushed = meshcore_shared.fram_msg_initialized ? flush_ram_to_fram() : -3;
        if (flushed == -2) flushed = flush_ram_to_fram();
        if (mc_buf_free(&meshcore_shared) < needed) {
            /* Физический дроп: пакет не вмещён ни в RAM, ни сброшен во FRAM. */
            lp_note_ring_full_drop();
            if (!meshcore_shared.hp_core_active) {
                lp_request_wakeup_reason(WAKEUP_REASON_BUFFER_FULL);
                lp_core_printf("LP: DROP ring_full=%u (RAM full, flush failed)\n",
                               (unsigned)meshcore_shared.ring_full_drops);
                ulp_lp_core_wakeup_main_processor();
            }
            return;
        }
    }

    /* Write header + raw packet to RAM (пакет надёжно сохранён до любого wake) */
    mc_buf_entry_hdr_t hdr = { .len = len, .snr = snr, .timestamp = meshcore_shared.lp_timestamp };
    mc_buf_write(&meshcore_shared, (const uint8_t *)&hdr, MC_BUF_ENTRY_HDR_SIZE);
    mc_buf_write(&meshcore_shared, raw, len);
    meshcore_shared.filtered_count++;

    /* Штатный post-write flush при почти заполненной RAM (< одной макс. записи). */
    if (mc_buf_free(&meshcore_shared) < STORE_MAX_ENTRY && meshcore_shared.fram_msg_initialized) {
        int32_t flushed = flush_ram_to_fram();
        if (flushed > 0) {
            lp_core_printf("LP: Post-write flush OK (%u msgs to FRAM)\n", (unsigned)flushed);
        }
    }

    /* Мягкий порог раннего пробуждения HP по двухуровневому буферу (этап 7 шаг 3):
     * будим заранее по свободному FRAM < LP_WAKE_FREE_FRAM_BYTES или тесной RAM;
     * пакет уже в RAM или FRAM и не теряется, гистерезис — правило P3 на HP. */
    if (!meshcore_shared.hp_core_active) {
        uint16_t ram_free = mc_buf_free(&meshcore_shared);
        if (s_cached_fram_avail < LP_WAKE_FREE_FRAM_BYTES || ram_free < STORE_MAX_ENTRY) {
            lp_request_wakeup_reason(WAKEUP_REASON_BUFFER_FULL);
            lp_core_printf("LP: Wake HP soft threshold (fram_avail=%lu ram_free=%u)\n",
                           (unsigned long)s_cached_fram_avail, (unsigned)ram_free);
            ulp_lp_core_wakeup_main_processor();
        }
    }
}

/* ===================================================================
 *  LP-core deduplication
 *
 *  Hash = SHA256(payload_type_byte || payload)[0..7]
 *  Circular buffer of MC_LP_DEDUP_SIZE × 8 bytes.
 *  Returns true if packet was already seen (duplicate).
 * =================================================================== */

static __attribute__((noinline)) bool lp_seen_packet(const uint8_t *raw, uint8_t len)
{
    if (len < 3) return false;

    uint8_t header = raw[0];
    uint8_t ptype = mc_get_payload_type(header);
    bool has_tc = mc_has_transport_codes(header);

    /* Calculate payload offset */
    uint8_t idx = 1;
    if (has_tc) idx += 4;
    if (idx >= len) return false;
    
    /* MeshCore v1.11+: path_len is encoded */
    uint8_t path_len_enc = raw[idx++];
    if (!mc_path_is_valid(path_len_enc)) return false;
    
    uint8_t path_bytes = mc_path_get_byte_len(path_len_enc);
    idx += path_bytes;
    if (idx >= len) return false;

    const uint8_t *payload = &raw[idx];
    uint8_t plen = len - idx;

    /* Compute SHA256(ptype || payload) */
    uint8_t sha_out[32];
    lp_sha256_ctx_t sha_ctx;
    lp_sha256_init(&sha_ctx);
    lp_sha256_update(&sha_ctx, &ptype, 1);
    lp_sha256_update(&sha_ctx, payload, plen);
    lp_sha256_final(&sha_ctx, sha_out);

    /* Check against existing entries */
    for (uint8_t i = 0; i < MC_LP_DEDUP_SIZE; i++) {
        if (memcmp(meshcore_shared.lp_dedup_table[i], sha_out,
                   MC_LP_DEDUP_HASH_SIZE) == 0) {
            return true;  /* duplicate */
        }
    }

    /* Not seen — add to table */
    memcpy(meshcore_shared.lp_dedup_table[meshcore_shared.lp_dedup_idx],
           sha_out, MC_LP_DEDUP_HASH_SIZE);
    meshcore_shared.lp_dedup_idx =
        (meshcore_shared.lp_dedup_idx + 1) % MC_LP_DEDUP_SIZE;

    return false;
}

/* ===================================================================
 *  LP-core ACK generation for incoming TXT_MSG
 *
 *  When HP-core is sleeping, LP-core must send ACK itself.
 *  Uses pre-computed ECDH shared secrets (populated by HP before sleep).
 *
 *  TXT_MSG wire payload: [dest_hash:N][src_hash:N][HMAC:2][AES ciphertext...]
 *  Decrypted inner: [timestamp:4][attempt:1][text...]
 *
 *  ACK CRC = SHA256(decrypted_data[0..4+strlen(text)] || sender_pub_key)[0..3]
 *
 *  This function:
 *   1. Parses src_hash prefix from raw packet
 *   2. Looks up pre-computed secret by src_hash
 *   3. Verifies HMAC-SHA256 over ciphertext
 *   4. AES-128-ECB decrypts
 *   5. Computes ACK CRC
 *   6. Builds ACK packet and queues for TX
 *
 *  If HP-core is active, skip ACK (HP will handle it).
 *  If no matching contact, skip ACK (can't decrypt).
 * =================================================================== */

/* HMAC-SHA256 verify + AES-128-ECB decrypt.
 * src layout: [HMAC:2][ciphertext]
 * secret: 32-byte ECDH shared secret.
 * Returns decrypted length (>0) on success, 0 on failure.
 */
static int lp_mac_then_decrypt(const uint8_t secret[32],
                               uint8_t *dest, const uint8_t *src, int src_len)
{
    if (src_len <= 2) return 0;     /* HMAC(2) + at least 16 bytes ciphertext */

    const uint8_t *ciphertext = src + 2;
    int cipher_len = src_len - 2;
    if (cipher_len <= 0 || (cipher_len % 16) != 0) return 0;

    /* Verify HMAC-SHA256 over ciphertext, compare first 2 bytes */
    uint8_t hmac_out[32];
    lp_hmac_sha256(secret, ciphertext, (size_t)cipher_len, hmac_out);

    if (hmac_out[0] != src[0] || hmac_out[1] != src[1])
        return 0;  /* HMAC mismatch */

    /* AES-128-ECB decrypt (key = first 16 bytes of secret) */
    return lp_aes128_ecb_decrypt(secret, dest, ciphertext, cipher_len);
}

static uint8_t lp_scope_key_is_set(const uint8_t key[16])
{
    uint8_t acc = 0;
    for (int i = 0; i < 16; i++) acc |= key[i];
    return (uint8_t)(acc != 0);
}

/* MeshCore TransportKey::calcTransportCode():
 * HMAC-SHA256(key16, ptype || payload), first 2 bytes LE; 0x0000/0xFFFF avoided. */
static __attribute__((noinline, noclone)) uint16_t lp_calc_transport_code(const uint8_t key[16], uint8_t ptype,
                                                                           const uint8_t *payload, uint8_t payload_len)
{
    uint8_t pad[64];
    uint8_t hmac[32];
    lp_sha256_ctx_t ctx;

    memset(pad, 0x36, sizeof(pad));
    for (int i = 0; i < 16; i++) pad[i] ^= key[i];

    lp_sha256_init(&ctx);
    lp_sha256_update(&ctx, pad, 64);
    lp_sha256_update(&ctx, &ptype, 1);
    lp_sha256_update(&ctx, payload, payload_len);
    lp_sha256_final(&ctx, hmac);

    memset(pad, 0x5c, sizeof(pad));
    for (int i = 0; i < 16; i++) pad[i] ^= key[i];

    lp_sha256_init(&ctx);
    lp_sha256_update(&ctx, pad, 64);
    lp_sha256_update(&ctx, hmac, 32);
    lp_sha256_final(&ctx, hmac);

    uint16_t code = (uint16_t)hmac[0] | ((uint16_t)hmac[1] << 8);
    if (code == 0) code++;
    else if (code == 0xFFFF) code--;
    return code;
}

/* Internal TX buffer for LP-initiated ACK (separate from HP's tx_packet) */
static uint8_t s_lp_ack_buf[1 + 4 + 1 + MC_MAX_PATH_SIZE + 4];  /* header + tc + path_len + path + CRC */
static uint8_t s_lp_ack_len;
static bool    s_lp_ack_pending;
static bool    s_lp_ack_in_progress;      /* set when LP ACK is being transmitted */

static void reset_lora_runtime_state(void)
{
    s_event_queues.high_head = 0;
    s_event_queues.high_tail = 0;
    s_event_queues.norm_head = 0;
    s_event_queues.norm_tail = 0;

    s_flag_tx_active = 0;
    s_lora_req = 0;

    s_lp_ack_pending = false;
    s_lp_ack_in_progress = false;
    s_lp_ack_len = 0;
    s_pending_peek.valid = 0;
    memset(s_lp_ack_buf, 0, sizeof(s_lp_ack_buf));
}

static __attribute__((noinline)) uint32_t lp_ack_crc_sha256(const uint8_t *data, uint32_t dlen, const uint8_t pub[32])
{
    lp_sha256_ctx_t ctx;
    uint8_t out[32];
    lp_sha256_init(&ctx);
    lp_sha256_update(&ctx, data, dlen);
    lp_sha256_update(&ctx, pub, 32);
    lp_sha256_final(&ctx, out);
    uint32_t crc;
    memcpy(&crc, out, 4);
    return crc;
}

void lp_handle_txt_msg_ack(uint8_t *raw, uint8_t raw_len)
{
    /* Need initialized ACL */
    if (!meshcore_shared.lp_acl_initialized)
        return;

    /* Parse header */
    uint8_t header = raw[0];
    uint8_t route = mc_get_route_type(header);
    bool has_tc = mc_has_transport_codes(header);

    /* Calculate payload offset */
    uint8_t idx = 1;
    if (has_tc) idx += 4;
    if (idx >= raw_len) return;
    
    /* MeshCore v1.11+: path_len is encoded */
    uint8_t path_len_enc = raw[idx++];
    if (!mc_path_is_valid(path_len_enc)) return;
    
    uint8_t path_bytes = mc_path_get_byte_len(path_len_enc);
    uint8_t path_start = idx;  /* position of path bytes */
    idx += path_bytes;
    uint8_t preferred_hash_size = mc_path_get_hash_size(path_len_enc);
    if (preferred_hash_size < 1 || preferred_hash_size > 3) preferred_hash_size = 1;

    uint8_t default_hs = meshcore_shared.config_default_hash_size;
    if (default_hs < 1 || default_hs > 3) default_hs = 1;

    uint8_t hs_try[3];
    int hs_try_count = 0;
    
    /* 1. Try default size from system settings first (optimistic optimization) */
    hs_try[hs_try_count++] = default_hs;
    
    /* 2. Try size requested by packet next (if different) */
    if (preferred_hash_size != default_hs) {
        hs_try[hs_try_count++] = preferred_hash_size;
    }
    
    /* 3. Try remaining size (if any) */
    for (uint8_t hs = 1; hs <= 3; hs++) {
        bool already = false;
        for (int j = 0; j < hs_try_count; j++) {
            if (hs_try[j] == hs) {
                already = true;
                break;
            }
        }
        if (!already) hs_try[hs_try_count++] = hs;
    }

    /* Look up sender in FRAM-based ACL */
    int dec_len = 0;
    uint8_t *dec_data = NULL;
    uint8_t secret[32];
    uint8_t matched_pub[32];
    bool found = false;
    bool acl_found = false;

    /* Расшифровываем на месте в область шифртекста входного буфера (заголовок и путь раньше не трогаем). */
    for (int hsi = 0; hsi < hs_try_count && !found; hsi++) {
        uint8_t hash_size = hs_try[hsi];
        if (idx + (2 * hash_size) + 2 + 16 > raw_len) {
            continue;
        }

        uint8_t src_hash_prefix = raw[idx + hash_size];
        uint8_t *enc_data = &raw[idx + (2 * hash_size)];
        int enc_len = raw_len - idx - (2 * hash_size);

        bool got_secret = lp_acl_get_secret(src_hash_prefix, NULL, matched_pub, secret);
        if (got_secret) {
            acl_found = true;
            dec_len = lp_mac_then_decrypt(secret, enc_data + 2, enc_data, enc_len);
            if (dec_len > 0) {
                dec_data = enc_data + 2;
                if (dec_len > 5) found = true;
                break;  /* HMAC сошёлся — другой размер хеша для этого пакета уже не подходит */
            }
        }
    }

    if (!found || dec_len <= 5) {
        /* If secret not found, check if sender is pending.
         * If so, store for automatic ACK once HP writes the key. */
        if (!acl_found) {
            uint8_t hash_size = preferred_hash_size;
            if (idx + hash_size <= raw_len) {
                uint8_t src_hash_prefix = raw[idx + hash_size];
                if (lp_acl_is_pending_ecdh(src_hash_prefix)) {
                    lp_acl_add_pending_ack(raw, raw_len, src_hash_prefix);
                    if (!meshcore_shared.hp_core_active) {
                        lp_request_wakeup_reason(WAKEUP_REASON_NEW_CONTACT);
                        lp_core_printf("LP: Waking HP core (reason: NEW_CONTACT, 0x%02X)\n", (int)WAKEUP_REASON_NEW_CONTACT);
                        ulp_lp_core_wakeup_main_processor();
                    }
                }
            }
        }

#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        meshcore_shared.lp_ack_fail++;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
        return;  /* can't decrypt — skip ACK */
    }

    /* Parse decrypted: [timestamp:4][attempt:1][text...] */
    uint8_t txt_flags = dec_data[4] >> 2;  /* upper bits = type; 0=plain text */
    if (txt_flags != 0) {
        return;  /* only ACK plain text messages */
    }

    /* Find text length (strip AES zero-padding) */
    const char *tp = (const char *)&dec_data[5];
    int text_len = dec_len - 5;
    while (text_len > 0 && tp[text_len - 1] == '\0') text_len--;
    if (text_len < 0) text_len = 0;

    /* Compute ACK CRC: SHA256(dec_data[0..4+text_len] || sender_pub_key)[0..3] */
    int ack_data_len = 5 + text_len;
    if (ack_data_len > 240) ack_data_len = 240;  /* safety limit */

    uint32_t ack_crc = lp_ack_crc_sha256(dec_data, (uint32_t)ack_data_len, matched_pub);

    /* Build ACK packet */
    uint8_t ack_route = (route == MC_ROUTE_DIRECT || route == MC_ROUTE_TRANSPORT_DIRECT)
                        ? MC_ROUTE_DIRECT : MC_ROUTE_FLOOD;
    uint8_t ack_payload[4];
    memcpy(ack_payload, &ack_crc, 4);

    int ai = 0;
    if (ack_route == MC_ROUTE_FLOOD && lp_scope_key_is_set(meshcore_shared.config_scope_key)) {
        ack_route = MC_ROUTE_TRANSPORT_FLOOD;
        s_lp_ack_buf[ai++] = (uint8_t)((MC_TYPE_ACK << MC_PH_TYPE_SHIFT) | ack_route);
        uint16_t code = lp_calc_transport_code(meshcore_shared.config_scope_key,
                                               MC_TYPE_ACK, ack_payload, (uint8_t)sizeof(ack_payload));
        s_lp_ack_buf[ai++] = (uint8_t)(code & 0xFF);
        s_lp_ack_buf[ai++] = (uint8_t)(code >> 8);
        s_lp_ack_buf[ai++] = 0;
        s_lp_ack_buf[ai++] = 0;
        s_lp_ack_buf[ai++] = mc_path_encode(preferred_hash_size, 0);
    } else {
        s_lp_ack_buf[ai++] = (uint8_t)((MC_TYPE_ACK << MC_PH_TYPE_SHIFT) | ack_route);

        /* MeshCore v1.11+: preserve original path encoding */
        if (ack_route == MC_ROUTE_DIRECT && path_bytes > 0 && path_bytes <= MC_MAX_PATH_SIZE) {
            s_lp_ack_buf[ai++] = path_len_enc;  /* Preserve encoding from original packet */
            memcpy(&s_lp_ack_buf[ai], &raw[path_start], path_bytes);
            ai += path_bytes;
        } else {
            s_lp_ack_buf[ai++] = mc_path_empty();  /* path_len = 0 for flood */
        }
    }
    memcpy(&s_lp_ack_buf[ai], ack_payload, 4);
    ai += 4;

    s_lp_ack_len = (uint8_t)ai;
    s_lp_ack_pending = true;
}

/* Try to send pending LP-generated ACK.
 * Must be called when radio is idle (not already transmitting). */
static void lp_send_pending_ack(void)
{
    if (!s_lp_ack_pending) {
        return;
    }
    if (s_flag_tx_active) {
        return;
    }
    /* Don't conflict with HP-core TX commands */
    if (meshcore_shared.command == LP_CMD_TX_PACKET) {
        return;
    }

    s_lp_ack_in_progress = true;
    sx_start_tx(s_lp_ack_buf, s_lp_ack_len, 5000);
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    meshcore_shared.lp_ack_sent++;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
    s_lp_ack_pending = false;
}

/* ===================================================================
 *  Handle HP → LP commands
 * =================================================================== */

#if CONFIG_MESHOK_LP_MC_TEST_CMD
static mc_fram_hdr_t s_test_hdr;
/* Компактные тестовые микрокоманды: цикл заливки выполняет HP, LP вызывает только штатные функции. */
static void lp_mc_test_command(void)
{
    uint8_t sub = meshcore_shared.tx_packet[0];
    mc_fram_hdr_t *hp = &s_test_hdr;

    if (sub == 0x10) {
        /* Одна запись через штатный store_packet: tx_packet[1]=len, tx_packet[8..]=raw */
        uint8_t plen = meshcore_shared.tx_packet[1];
        if (plen > 200) plen = 200;
        if (!meshcore_shared.fram_msg_initialized) fram_init_msg_buffer();
        uint32_t f0 = meshcore_shared.filtered_count;
        store_packet(&meshcore_shared.tx_packet[8], plen, -8);
        meshcore_shared.rx_commit_bytes = (meshcore_shared.filtered_count != f0) ? 1u : 0u;
    } else if (sub == 0x11) {
        /* Прямой вызов штатного flush_ram_to_fram; int32_t результат в rx_commit_bytes/памяти tx */
        int32_t frc = flush_ram_to_fram();
        memcpy(meshcore_shared.tx_packet, &frc, 4);
    } else if (sub == 0x12) {
        s_test_lora_sticky = meshcore_shared.tx_packet[1] ? 1 : 0;
        s_lora_req = s_test_lora_sticky ? 1u : 0u;
        meshcore_shared.rx_commit_bytes = 0;
    } else if (sub == 0x13) {
        int rc = mc_fram_read_hdr_retry(&s_lp_fram_io, hp, NULL, NULL);
        if (rc == 0) memcpy(meshcore_shared.tx_packet, hp, MC_FRAM_HDR_SIZE);
        meshcore_shared.rx_commit_bytes = (rc == 0) ? 0u : 0xFFFFu;
    } else if (sub == 0x14) {
        /* Запись сырого 32-Б заголовка из tx_packet[8..39] (для подготовки валидного v1 перед миграцией) */
        int rc = fram_write(MC_FRAM_MSG_BASE, &meshcore_shared.tx_packet[8], 32);
        if (rc == 0) {
            meshcore_shared.fram_msg_initialized = 0;
            s_pending_peek.valid = 0;
            meshcore_shared.dump_state = DUMP_STATE_IDLE;
        }
        meshcore_shared.rx_commit_bytes = (rc == 0) ? 0u : 0xFFFFu;
    } else if (sub == 0x15) {
        /* Полная очистка очереди сообщений FRAM и RAM для старта изолированного прогона */
        mc_fram_hdr_v2_empty(hp);
        int rc = s_lp_fram_io.write_hdr_sealed(hp);
        if (rc == 0) {
            sync_fram_mirrors(hp);
            meshcore_shared.fram_msg_initialized = 1;
            meshcore_shared.buf_tail = meshcore_shared.buf_head;
            s_pending_peek.valid = 0;
            meshcore_shared.dump_state = DUMP_STATE_IDLE;
        }
        meshcore_shared.rx_commit_bytes = (rc == 0) ? 0u : 0xFFFFu;
    } else {
        meshcore_shared.rx_commit_bytes = 0xFFFEu;
    }
}
#endif /* CONFIG_MESHOK_LP_MC_TEST_CMD */

static int handle_command(void)
{
    if (meshcore_shared.axp202_command != AXP202_CMD_NONE) {
        uint8_t axp_cmd = meshcore_shared.axp202_command;
        uint8_t reg = meshcore_shared.axp202_reg;
        uint8_t value = meshcore_shared.axp202_value;

        meshcore_shared.axp202_result = AXP202_RESULT_PENDING;

        if (!meshcore_shared.axp202_ready) {
            meshcore_shared.axp202_result = AXP202_RESULT_NOT_READY;
        } else {
            int status = 0;

            switch (axp_cmd) {
            case AXP202_CMD_REFRESH_ALL:
                axp202_refresh_register_cache();
                meshcore_shared.axp202_result = AXP202_RESULT_OK;
                break;

            case AXP202_CMD_READ_REG:
                status = axp202_read_register(reg, &value);
                if (status == 0) {
                    meshcore_shared.axp202_value = value;
                    axp202_refresh_metrics();
                    meshcore_shared.axp202_result = AXP202_RESULT_OK;
                } else {
                    meshcore_shared.axp202_error = (uint8_t)(status & 0xFF);
                    meshcore_shared.axp202_result = AXP202_RESULT_FAIL;
                }
                break;

            case AXP202_CMD_WRITE_REG:
                status = axp202_write_register(reg, value);
                if (status == 0) {
                    axp202_refresh_metrics();
                    meshcore_shared.axp202_result = AXP202_RESULT_OK;
                } else {
                    meshcore_shared.axp202_error = (uint8_t)(status & 0xFF);
                    meshcore_shared.axp202_result = AXP202_RESULT_FAIL;
                }
                break;
            
            case AXP202_CMD_GET_BAT_VOLTAGE:
                {
                    uint16_t voltage = 0;
                    bool charging = false;
                    axp202_psu_t psu = AXP202_PSU_BAT;

                    status = axp202_read_battery_voltage(&voltage);
                    if (status == 0) {
                        meshcore_shared.axp202_battery_mv = voltage;

                        /* Mark charging if PSU is present (VBUS/ACIN) or measured
                         * charge current is positive — this makes HP show the
                         * charging icon immediately after USB is connected. */
                        if (axp202_get_power_source(&psu) == 0) {
                            meshcore_shared.axp202_power_source = (uint8_t)psu;
                        }
                        {
                            uint16_t _chg_ma = 0;
                            if (axp202_read_charge_current(&_chg_ma) == 0) {
                                meshcore_shared.axp202_charge_ma = _chg_ma;
                            }
                            meshcore_shared.axp202_charging = (psu != AXP202_PSU_BAT) ? 1 : ((_chg_ma > 0) ? 1 : 0);
                        }
                        {
                            uint16_t _dis_ma = 0;
                            if (axp202_read_discharge_current(&_dis_ma) == 0) {
                                meshcore_shared.axp202_discharge_ma = _dis_ma;
                            }
                        }

                        meshcore_shared.axp202_result = AXP202_RESULT_OK;
                    } else {
                        meshcore_shared.axp202_error = (uint8_t)(status & 0xFF);
                        meshcore_shared.axp202_result = AXP202_RESULT_FAIL;
                    }
                }
                break;

            default:
                meshcore_shared.axp202_result = AXP202_RESULT_INVALID;
                break;
            }
        }

        meshcore_shared.axp202_command = AXP202_CMD_NONE;
    }

    /* Handle DS3231M RTC mailbox */
    if (meshcore_shared.rtc_command != RTC_CMD_NONE) {
        uint8_t rtc_cmd = meshcore_shared.rtc_command;

        if (!meshcore_shared.rtc_ready) {
            meshcore_shared.rtc_result = RTC_RESULT_NOT_READY;
        } else {
            switch (rtc_cmd) {
            case RTC_CMD_READ_TIME:
            {
                struct tm tmv;
                if (ds3231m_read_time(&tmv) == 0) {
                    meshcore_shared.rtc_year = (uint16_t)(tmv.tm_year + 1900);
                    meshcore_shared.rtc_month = (uint8_t)(tmv.tm_mon + 1);
                    meshcore_shared.rtc_day = (uint8_t)tmv.tm_mday;
                    meshcore_shared.rtc_hour = (uint8_t)tmv.tm_hour;
                    meshcore_shared.rtc_minute = (uint8_t)tmv.tm_min;
                    meshcore_shared.rtc_second = (uint8_t)tmv.tm_sec;
                    meshcore_shared.rtc_result = RTC_RESULT_OK;
                } else {
                    meshcore_shared.rtc_error = 1;
                    meshcore_shared.rtc_result = RTC_RESULT_FAIL;
                }
                break;
            }
            case RTC_CMD_WRITE_TIME:
            {
                struct tm tmv;
                memset(&tmv, 0, sizeof(tmv));
                tmv.tm_year = (int)meshcore_shared.rtc_year - 1900;
                tmv.tm_mon = (int)meshcore_shared.rtc_month - 1;
                tmv.tm_mday = (int)meshcore_shared.rtc_day;
                tmv.tm_hour = (int)meshcore_shared.rtc_hour;
                tmv.tm_min = (int)meshcore_shared.rtc_minute;
                tmv.tm_sec = (int)meshcore_shared.rtc_second;
                int rtc_status = ds3231m_write_time(&tmv);
                if (rtc_status == 0) {
                    meshcore_shared.rtc_result = RTC_RESULT_OK;
                } else {
                    meshcore_shared.rtc_error = (uint8_t)(rtc_status & 0xFF);
                    meshcore_shared.rtc_result = RTC_RESULT_FAIL;
                }
                break;
            }
            default:
                meshcore_shared.rtc_result = RTC_RESULT_INVALID;
                break;
            }
        }

        meshcore_shared.rtc_command = RTC_CMD_NONE;
    }

    uint8_t cmd = meshcore_shared.command;
    if (cmd == LP_CMD_NONE)
        return ERR_LP_OK;

    int status = ERR_LP_OK;

    switch (cmd) {
    case LP_CMD_TX_PACKET:
        lp_core_printf("TX CMD len %d\n", meshcore_shared.tx_len);
        /* Start non-blocking TX — completion via DIO1 (TxDone) or timer fallback */
        sx_start_tx(meshcore_shared.tx_packet, meshcore_shared.tx_len, 5000);
        break;

    case LP_CMD_RECONFIG:
        sx_init(&meshcore_shared.lora_config);
        sx_set_rx_continuous();
        reset_lora_runtime_state();
        meshcore_shared.lp_initialized = 1;
        break;

    case LP_CMD_DUMP_REQ:
        /* Legacy-код сохранён, но старый деструктивный dump_fill_buffer удалён:
         * команда маршрутизируется на неразрушающий peek (курсор сдвигает только RX_COMMIT). */
        rx_peek_window();
        status = ERR_LP_OK;
        break;

    case LP_CMD_RX_PEEK:
        rx_peek_window();
        status = ERR_LP_OK;
        break;

    case LP_CMD_RX_COMMIT:
        rx_commit_window();
        status = ERR_LP_OK;
        break;

    case LP_CMD_RX_ABORT:
        s_pending_peek.valid = 0;
        meshcore_shared.dump_state = DUMP_STATE_IDLE;
        status = ERR_LP_OK;
        break;

    case LP_CMD_DUMP_DONE:
        break;

#if CONFIG_MESHOK_LP_MC_TEST_CMD
    case LP_CMD_MC_TEST:
        lp_mc_test_command();
        status = ERR_LP_OK;
        break;
#endif

    case LP_CMD_ACL_WRITE:
        {
            meshcore_shared.lp_acl_result = LP_ACL_RESULT_PENDING;
            s_lora_req = 0; /* Reset request before attempt */
            uint16_t slot = meshcore_shared.lp_acl_cmd_slot;

            /* Duplicate guard: if this pub_key[0] is already in the ACL
             * index, the secret has been written before. Skip the FRAM
             * write and report OK. This is triggered when HP computes
             * ECDH twice for the same contact (e.g. early-wakeup +
             * later drain that sees the same ADVERT again). */
            uint8_t new_prefix = meshcore_shared.lp_acl_cmd_data[0];
            if (lp_acl_exists(new_prefix)) {
                meshcore_shared.lp_acl_result = LP_ACL_RESULT_OK;
                break;
            }

            if (slot < MC_ACL_MAX_CONTACTS) {
                uint32_t addr = MC_ACL_FRAM_BASE + (slot * MC_ACL_RECORD_SIZE);
                status = fram_write(addr, meshcore_shared.lp_acl_cmd_data, 65);
                if (status == ERR_LP_OK) {
                    /* Verify write: read back and compare */
                    uint8_t verify_buf[65];
                    uint8_t verify_ok = 1;
                    if (fram_read(addr, verify_buf, 65) == 0) {
                        if (memcmp(verify_buf, meshcore_shared.lp_acl_cmd_data, 65) != 0) {
                            verify_ok = 0;
                        }
                    } else {
                        verify_ok = 0;
                    }
                    /* Store verify result: 1=ok, 0=fail. Cumulative — once 0, stays 0 */
                    if (!verify_ok) {
                        /* Verification failed - logging happens in HP-core if enabled */
                    }

                    lp_acl_update_slot(slot);
                    /* Check if any pending ACKs can now be sent */
                    lp_acl_trigger_pending_acks(new_prefix);
                    meshcore_shared.lp_acl_result = LP_ACL_RESULT_OK;
                } else if (status == ERR_LP_ABORTED) {
                    meshcore_shared.lp_acl_result = LP_ACL_RESULT_ABORTED;
                }
            } else {
                meshcore_shared.lp_acl_result = LP_ACL_RESULT_FAIL;
            }
        }
        break;

    case LP_CMD_ACL_DELETE:
        {
            s_lora_req = 0;
            uint16_t slot = meshcore_shared.lp_acl_cmd_slot;
            if (slot < MC_ACL_MAX_CONTACTS) {
                uint32_t addr = MC_ACL_FRAM_BASE + (slot * MC_ACL_RECORD_SIZE);
                uint8_t flags = 0; /* is_active = 0 */
                status = fram_write(addr + 64, &flags, 1);
                if (status == ERR_LP_OK) {
                    lp_acl_update_slot(slot);
                }
            }
        }
        break;

    default:
        break;
    }

    if (status == ERR_LP_OK) {
        meshcore_shared.command = LP_CMD_NONE;
    } else if (status == ERR_LP_ABORTED) {
        meshcore_shared.command = LP_CMD_NONE;
    }
    return status;
}

/* ===================================================================
 *  Process SX1262 interrupt — called when DIO1 fires (RxDone/TxDone/CRC/Timeout)
 * =================================================================== */

static void process_sx1262_irq(void)
{
    uint16_t irq = sx_get_irq_status();
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    meshcore_shared.lp_last_irq  = irq;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */

    if (irq == 0) {
        /* DIO1 fired but no IRQ bits — fallback: check chip mode for TX detection */
        if (s_flag_tx_active) {
            uint8_t mode = sx_get_chip_mode();
            /* TX mode = 0x06; after TX done → STANDBY (0x02/0x03) */
            if (mode != 0x06 && mode != 0x00) {
                s_flag_tx_active = 0;
                meshcore_shared.tx_result = TX_RESULT_SUCCESS;
                meshcore_shared.lp_tx_step = 0;
                sx_clear_irq(SX_IRQ_ALL);
                sx_set_rx_continuous();
            }
        }
        return;
    }

    /* Aggressively clear ALL IRQs immediately to let the chip process next commands */
    sx_clear_irq(SX_IRQ_ALL);

    /* ---- TX_DONE ---- */
    if (irq & SX_IRQ_TX_DONE) {
        lp_core_printf("TX DONE\n");
        if (s_lp_ack_in_progress) {
            s_lp_ack_in_progress = false;
        }
        s_flag_tx_active = 0;
        meshcore_shared.tx_result = TX_RESULT_SUCCESS;
        meshcore_shared.lp_tx_step = 0;
        sx_set_rx_continuous();
        return;
    }

    /* ---- TIMEOUT during TX ---- */
    if ((irq & SX_IRQ_TIMEOUT) && s_flag_tx_active) {
        s_flag_tx_active = 0;
        meshcore_shared.tx_result = TX_RESULT_FAIL;
        meshcore_shared.lp_tx_step = 0;
        sx_set_rx_continuous();
        return;
    }

    /* ---- RX_DONE ---- */
    if (irq & SX_IRQ_RX_DONE) {
        if (irq & SX_IRQ_CRC_ERR) {
    #if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        meshcore_shared.rx_crc_errors++;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
            lp_core_printf("RX CRC ERR\n");
        } else {
            uint8_t pkt_buf[MC_MAX_TRANS_UNIT];
            int8_t  snr = 0;
            uint8_t pkt_len = sx_read_packet(pkt_buf, sizeof(pkt_buf), &snr);
            meshcore_shared.rx_packet_count++;

            if (pkt_len > 0) {
                bool pass = meshcore_shared.promisc_mode
                            ? true
                            : filter_packet(pkt_buf, pkt_len);
                if (pass) {
                    /* Deduplication check */
                    if (lp_seen_packet(pkt_buf, pkt_len)) {
                        /* duplicate */
                    } else {
                        store_packet(pkt_buf, pkt_len, snr);

                        /* If this is a TXT_MSG and HP is asleep, generate ACK */
                        uint8_t ptype = mc_get_payload_type(pkt_buf[0]);
                        if (ptype == MC_TYPE_TXT_MSG) {
                            lp_handle_txt_msg_ack(pkt_buf, pkt_len);
                        }
                    }
                } else {
            #if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        meshcore_shared.rx_dropped++;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
                }
            }
        }
    }

    /* Always ensure we are in RX mode after handling any event, 
     * unless TX is still in progress. */
    if (!s_flag_tx_active) {
        uint8_t mode = sx_get_chip_mode();
        if (mode != 0x05) { /* 0x05 is RX mode */
            sx_set_rx_continuous();
        }
    }
}

/* ===================================================================
 *  Process AXP202 PEK Short Press — called from AXP202 IRQ handler
 * =================================================================== */

static void process_pek_short_press(void)
{
    /* When HP is already asleep, wake it immediately.
     * sleep_button_pending ставим вместе с wakeup_reason: флаг не перезаписывается сервисными
     * причинами LP (BUFFER_FULL/NEW_CONTACT) в окне до установки hp_core_active=1 на HP. */
    if (!meshcore_shared.hp_core_active) {
        meshcore_shared.sleep_button_pending = 1;
        lp_request_wakeup_reason(WAKEUP_REASON_SLEEP_BUTTON);
        lp_core_printf("LP: Waking HP core (reason: PEK_SHORT_PRESS, 0x%02X)\n", (int)WAKEUP_REASON_SLEEP_BUTTON);
        ulp_lp_core_wakeup_main_processor();
        return;
    }

    /* HP is awake: trigger sleep button event for UI.
     * We don't need debounce here because AXP202 already debounces PEK. */
    lp_core_printf("LP: HP core sleep status set\n");
     meshcore_shared.sleep_button_pending = 1;
}

void lp_debug_button_press_mode(uint8_t mode)
{
    /* Эмуляция физической кнопки SLEEP (PEK short press) строго по направлению:
     * mode 0 — только запрос сна при бодрствующем HP; mode 1 — только пробуждение при спящем HP.
     * mode 3 — тестовый сервисный wake с причиной BUFFER_FULL строго при спящем HP (hp_core_active==0). */
    if (mode == 0 && meshcore_shared.hp_core_active) {
        process_pek_short_press();
    } else if (mode == 1 && !meshcore_shared.hp_core_active) {
        process_pek_short_press();
    } else if (mode == 3 && !meshcore_shared.hp_core_active) {
        lp_request_wakeup_reason(WAKEUP_REASON_BUFFER_FULL);
        ulp_lp_core_wakeup_main_processor();
    } else if (mode == 6 && !meshcore_shared.hp_core_active) {
        lp_request_wakeup_reason(WAKEUP_REASON_NEW_CONTACT);
        ulp_lp_core_wakeup_main_processor();
    }
}

#if defined(CONFIG_MESHOK_LP_UART_DBG_TEST_INJ) && CONFIG_MESHOK_LP_UART_DBG_TEST_INJ
/* Стендовая инъекция сырого пакета в штатный store_packet LP по команде с FTDI, только пока HP спит.
 * noinline/noclone + asm-барьер на аргументах: не создавать .constprop-клоны тяжёлых функций (экономия .text LP). */
__attribute__((noinline, noclone))
uint8_t lp_debug_ftdi_store_txpkt(uint8_t len)
{
    if (meshcore_shared.hp_core_active || len == 0 || len > 200u) return 0u;
    uint8_t lvar = len;
    const uint8_t *pdata = &meshcore_shared.tx_packet[8];
    __asm__ volatile("" : "+r"(lvar), "+r"(pdata));
    uint32_t f0 = meshcore_shared.filtered_count;
    store_packet(pdata, lvar, -8);
    return (meshcore_shared.filtered_count != f0) ? 1u : 0u;
}

__attribute__((noinline, noclone))
uint8_t lp_debug_ftdi_flush_fram(void)
{
    if (meshcore_shared.hp_core_active) return 0u;
    int32_t rc = flush_ram_to_fram();
    return (rc >= 0) ? 1u : 0u;
}
#endif /* CONFIG_MESHOK_LP_UART_DBG_TEST_INJ */


/* ===================================================================
 *  LP_IO interrupt handler — DIO1 posedge / SLEEP button negedge
 * =================================================================== */
void LP_CORE_ISR_ATTR ulp_lp_core_lp_io_intr_handler(void)
{
    uint32_t status = rtcio_ll_get_interrupt_status();
    ulp_lp_core_gpio_clear_intr_status();
    
    /* 1Hz SQW pulse from DS3231 on GPIO1 (RTC_GPIO1 / XTAL_32K_N) */
    if (status & (1U << 1)) {
        meshcore_shared.lp_timestamp++;
        lp_SQW_pulse = true;
    }

#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    meshcore_shared.lp_last_irq = (uint16_t)status;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */

    if (status & (1U << SX_PIN_DIO1)) {
        lp_queue_push(LP_PRIO_HIGH, LP_EVENT_RADIO_DIO1, status);
        s_lora_req = 1; /* Request SPI bus for LoRa priority handling */
    }
    if (status & (1U << PIN_POWER_IRQ)) {
        lp_queue_push(LP_PRIO_NORMAL, LP_EVENT_POWER_IRQ, status);
    }
}

/* ===================================================================
 *  Panic handler — saves crash info for HP-core diagnostics
 *  Overrides the weak default in lp_core_interrupt.c
 * =================================================================== */

void ulp_lp_core_panic_handler(RvExcFrame *frame, int exccause)
{
    meshcore_shared.lp_crash_cause = (uint32_t)exccause;
    meshcore_shared.lp_crash_pc    = frame->mepc;
    /* Loop forever — LP-core is dead, HP-core will see the crash info */
    while (1) {}
}

/* ===================================================================
 *  PMU/SW interrupt handlers — HP→LP command notification
 * =================================================================== */

static inline void handle_hp_pmu_interrupt(void)
{
    ulp_lp_core_sw_intr_clear();
    lp_queue_push(LP_PRIO_NORMAL, LP_EVENT_SW_CMD, 0);
}

void LP_CORE_ISR_ATTR ulp_lp_core_lp_pmu_intr_handler(void)
{
    handle_hp_pmu_interrupt();
}

void LP_CORE_ISR_ATTR ulp_lp_core_sw_intr_handler(void)
{
    handle_hp_pmu_interrupt();
}

/* ===================================================================
 *  Main entry point — called ONCE by LP-core ROM on HP_CPU wakeup
 *
 *  After init we enter an event loop:
 *    LP_IO(DIO1) → RX/TX completion
 *    LP_IO(button) → immediate button handling + debounce scheduling
 *    LP_PMU/SW     → immediate HP→LP command handling
 *    LP_TIMER      → TX watchdog / button debounce only
 * =================================================================== */

int main(void)
{
#if CONFIG_MESHOK_LP_STACK_PAINT
    /* Этап 0 диагностика high-water стека: закрашиваем свободную область от конца .bss
     * до текущего sp - 64 байт, адрес начала пишем в lp_bor_count для чтения HP напрямую. */
    extern char end[];
    uint32_t saved_mstatus;
    __asm__ volatile("csrrci %0, mstatus, 8" : "=r"(saved_mstatus));
    uintptr_t start_addr = ((uintptr_t)end + 3u) & ~3u;
    uintptr_t sp_now;
    __asm__ volatile("mv %0, sp" : "=r"(sp_now));
    uintptr_t paint_end = (sp_now - 64u) & ~15u;
    volatile uint8_t *pp = (volatile uint8_t *)start_addr;
    while ((uintptr_t)pp < paint_end) { *pp++ = 0xA5; }
    meshcore_shared.lp_bor_count = (uint32_t)start_addr;
    __asm__ volatile("csrw mstatus, %0" :: "r"(saved_mstatus));
#endif

    lp_core_printf("LP Core starting...\n");

    /* ---- GPIO init ---- */
#if SX_PIN_RST >= 0
    ulp_lp_core_gpio_init(SX_PIN_RST);
    ulp_lp_core_gpio_output_enable(SX_PIN_RST);
    ulp_lp_core_gpio_set_level(SX_PIN_RST, 1);
#endif

    ulp_lp_core_gpio_init(PIN_LORA_CS);
    ulp_lp_core_gpio_output_enable(PIN_LORA_CS);
    ulp_lp_core_gpio_set_level(PIN_LORA_CS, 1);

    ulp_lp_core_gpio_init(PIN_FRAM_CS);
    ulp_lp_core_gpio_output_enable(PIN_FRAM_CS);
    ulp_lp_core_gpio_set_level(PIN_FRAM_CS, 1);

    ulp_lp_core_gpio_init(SX_PIN_BUSY);
    ulp_lp_core_gpio_input_enable(SX_PIN_BUSY);

    ulp_lp_core_gpio_init(SX_PIN_DIO1);
    ulp_lp_core_gpio_input_enable(SX_PIN_DIO1);
    ulp_lp_core_gpio_pulldown_enable(SX_PIN_DIO1);
    /* Explicitly clear any leftover wakeup/interrupt config from previous firmware */
    ulp_lp_core_gpio_wakeup_disable(SX_PIN_DIO1);
    ulp_lp_core_gpio_clear_intr_status();

    ulp_lp_core_gpio_init(PIN_POWER_IRQ);
    ulp_lp_core_gpio_input_enable(PIN_POWER_IRQ);
    ulp_lp_core_gpio_pullup_enable(PIN_POWER_IRQ);

    /* ---- Init SX1262 ---- */
    meshcore_shared.axp202_ready = 0;
    meshcore_shared.axp202_command = AXP202_CMD_NONE;
    meshcore_shared.axp202_result = AXP202_RESULT_PENDING;
    meshcore_shared.axp202_error = 0;

    if (axp202_init() == 0) {
        meshcore_shared.axp202_ready = 1;
        /* Existing power policy (unchanged on stage 0): 0x06 = DCDC3 (bit 1, питание P4) + LDO2 (bit 2) */
        axp202_write_register(AXP202_REG_LDO_ENABLE, 0x06);
        /* Set LDO2 and LDO3 voltages (0xFF to register 0x28) */
        axp202_write_register(AXP202_REG_LDO23_VOLTAGE, 0xFF);


        /* Safe Dynamic Power Management:
         * 1. Register 0x30: Enable VHOLD (bit 7), set VHOLD to 4.4V (bits 5:3 = 000), 
         *    and set VBUS current limit to "No Limit" (bits 1:0 = 11).
         *    This allows drawing more than 900mA from powerful chargers while
         *    protecting PC USB ports via voltage drop detection.
         */
        axp202_write_register(0x30, 0x83);

        /* 2. Register 0x33: Set charge current to 1200mA (bits 3:0 = 1001).
         *    0xC9 = Charge Enabled (1), 4.2V (10), 1200mA (1001).
         *    For a large 5000mAh battery, 1.2A provides a reasonable charge time.
         *    VHOLD (Reg 0x30) will dynamically throttle this if a weak USB port is used.
         */
        axp202_write_register(0x33, 0xC9);

        /* Hardware-specific PMIC configuration:
         * 1. Disable Battery Temperature monitoring (TS pin is tied to GND)
         * 2. Enable Power Diagnostics Interrupts
         */
        axp202_write_register(AXP202_REG_IRQ_EN1, 0xAC); // ACIN/VBUS OV, VBUS < VHOLD, VBUS Conn/Rem
        axp202_write_register(AXP202_REG_IRQ_EN2, 0x0C); // Charging/Charge Finished (Bat Temp DISABLED)
        axp202_write_register(AXP202_REG_IRQ_EN3, 0x9F); // Int Temp, DCDC/LDO UV, PEK Short/Long Press
        axp202_write_register(AXP202_REG_IRQ_EN4, 0x03); // Low Power Level 1 & 2
        axp202_write_register(AXP202_REG_IRQ_EN5, 0x00);

        uint8_t val;
        if (axp202_read_register(AXP202_REG_ADC_ENABLE1, &val) == 0) {
            /* Enable BATT_CUR_ADC1 (bit 6) for charge/discharge current measurement,
             * disable TS ADC (bit 0), keep other channels as-is */
            axp202_write_register(AXP202_REG_ADC_ENABLE1, (val | 0x40) & ~0x01);
        }
        if (axp202_read_register(AXP202_REG_ADC_SAMP_RATE, &val) == 0) {
            axp202_write_register(AXP202_REG_ADC_SAMP_RATE, val & ~0x03); // Disable TS Current Source
        }

        /* Clear any pending IRQs to start fresh */
        for (uint8_t i = 0x48; i <= 0x4C; i++) {
            if (axp202_read_register(i, &val) == 0) {
                axp202_write_register(i, val);
            }
        }

        axp202_refresh_register_cache();
    } else {
        meshcore_shared.axp202_ready = 0;
        meshcore_shared.axp202_result = AXP202_RESULT_NOT_READY;
    }

    /* Initialise DS3231M RTC on LP I2C bus */
    meshcore_shared.rtc_ready = 0;
    meshcore_shared.rtc_command = RTC_CMD_NONE;
    meshcore_shared.rtc_result = RTC_RESULT_PENDING;
    meshcore_shared.rtc_error = 0;
    if (ds3231m_init() == 0) {
        meshcore_shared.rtc_ready = 1;
        meshcore_shared.rtc_result = RTC_RESULT_OK;
    } else {
        meshcore_shared.rtc_ready = 0;
        meshcore_shared.rtc_result = RTC_RESULT_NOT_READY;
    }

    /* Initialise MB85RS2MT FRAM on LP SPI Bus 1 */
    if (fram_init() == 0) {
        /* Verify with a small write/read test at address 0x00 */
        uint8_t test_val[4] = {0xDE, 0xAD, 0xBE, 0xEF};
        uint8_t read_val[4] = {0};
        fram_write(0x000000, test_val, 4);
        fram_read(0x000000, read_val, 4);
        if (memcmp(test_val, read_val, 4) == 0) {
            lp_acl_init(false);
            fram_init_msg_buffer();
        } else {
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
            meshcore_shared.lp_fram_ok = 0;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
        }
    }

    sx_init(&meshcore_shared.lora_config);
    sx_set_rx_continuous();
    reset_lora_runtime_state();

    meshcore_shared.lp_initialized = 1;

    /* ---- Init DS3231 ---- */
    if (ds3231m_init() == 0) {
        ds3231m_enable_1hz();
        struct tm tmv;
        if (ds3231m_read_time(&tmv) == 0) {
            /* DS3231 stores UTC time */
            meshcore_shared.lp_timestamp = tm_to_epoch(&tmv);
        }
    }

    /* ---- Event sources ----
     * DIO1 must use LP IO interrupt mode, not LP IO wakeup mode.
     * HP→LP commands arrive as a PMU/SW interrupt. */
    ulp_lp_core_gpio_init(1); // GPIO1 / XTAL_32K_N
    ulp_lp_core_gpio_input_enable(1);
    ulp_lp_core_gpio_pullup_enable(1);
    ulp_lp_core_gpio_intr_enable(1, GPIO_INTR_NEGEDGE);

    ulp_lp_core_gpio_intr_enable(SX_PIN_DIO1, GPIO_INTR_POSEDGE);
    ulp_lp_core_gpio_intr_enable(PIN_POWER_IRQ, GPIO_INTR_NEGEDGE);
    ulp_lp_core_sw_intr_clear();
    ulp_lp_core_sw_intr_enable(true);

    /* ---- Enable interrupts globally ---- */
    lp_uart_debug_init();
    ulp_lp_core_intr_enable();
    /* LP_TIMER is disabled — relying on 1Hz SQW for all periodic tasks */
    ulp_lp_core_lp_timer_intr_enable(false);
    ulp_lp_core_lp_timer_disable();

    uint8_t prev_hp_active = 1;

    /* ---- WFI loop — wakes on DIO1, SQW, or HP→LP command ---- */
    while (1) {
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
        meshcore_shared.lp_main_state = 0;  /* idle / WFI */
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
        
        /* Implementation of safe sleep pattern: disable interrupts globally
         * (mstatus.MIE) without clearing the mie mask to prevent race conditions with wfi. */
        asm volatile("csrci mstatus, 8");
        if (lp_queues_is_empty()) {
            asm volatile("wfi");
        }
        asm volatile("csrsi mstatus, 8");

        meshcore_shared.lp_loop_count++;

        /* Periodic tasks (Diagnostics and Watchdog) - executed on every wakeup.
         * Since we wake up at least every 1s from SQW, we use this as our tick. */
        if (lp_SQW_pulse) {
            lp_SQW_pulse = false;
            /* Periodic RTC sync (every hour = 3600 seconds) */
            if (meshcore_shared.lp_timestamp >= last_sync_ts + 3600 || last_sync_ts == 0) {
                struct tm tmv;
                if (ds3231m_read_time(&tmv) == 0) {
                    /* DS3231 stores UTC time */
                    meshcore_shared.lp_timestamp = tm_to_epoch(&tmv);
                    last_sync_ts = meshcore_shared.lp_timestamp;
                }
                lp_core_printf ("Time sync from RTC DS3231 done. TS=%u\n", (uint32_t)meshcore_shared.lp_timestamp);


            }
            lp_curr_acc_on_sqw_tick();
        }

        lp_event_t event;

        /* 1. High Priority Events (LoRa Radio) */
        while (lp_queue_pop_high(&event)) {
            //lp_core_printf ("Hight priority event. TS=%u Type=%u\n", (uint32_t)meshcore_shared.lp_timestamp, event.type);
            if (event.type == LP_EVENT_RADIO_DIO1) {
                s_lora_req = 0; /* Reset priority flag */
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
                meshcore_shared.lp_main_state = 1;  /* DIO1 handler */
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
                process_sx1262_irq();
                if (!s_flag_tx_active) {
                    lp_send_pending_ack();
                }
            }
        }

        /* 2. Normal Priority Events (One at a time) */
        if (lp_queue_pop_normal(&event)) {
            //lp_core_printf ("Low priority event. TS=%u Type=%u\n", (uint32_t)meshcore_shared.lp_timestamp, event.type);
            switch (event.type) {
                case LP_EVENT_SW_CMD:
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
                    meshcore_shared.lp_main_state = 2;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
                    if (handle_command() != ERR_LP_ABORTED && !s_flag_tx_active) {
                        lp_send_pending_ack();
                    }
                    break;

                case LP_EVENT_POWER_IRQ:
                    /* AXP202 Power Event Diagnostics & PEK Handling */
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
                    meshcore_shared.lp_main_state = 8; /* AXP202 IRQ handler */
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */

                    for (uint8_t i = 0; i < 5; i++) {
                        uint8_t reg_addr = 0x48 + i;
                        uint8_t stat;
                        if (axp202_read_register(reg_addr, &stat) == 0) {
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
                            meshcore_shared.axp202_irq_status[i] = stat;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */

                            /* Check for PEK Short Press in Status Register 3 (0x4A) */
                            if (reg_addr == 0x4A && (stat & 0x02)) {
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
                                meshcore_shared.lp_main_state = 7; /* button handler */
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
                                process_pek_short_press();
                            }

                            /* AXP202: Clear IRQ by writing 1 back to the status register */
                            axp202_write_register(reg_addr, stat);
                        }
                    }
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
                    meshcore_shared.axp202_irq_count++;
#endif /* CONFIG_MESHOK_LP_SHARED_DIAG */
                    break;

                case LP_EVENT_TIMER:
                    /* Handled by 1Hz loop diagnostics */
                    break;

                default:
                    break;
            }
        }

        /* Отладочные команды LP UART (FTDI): выполняются в основном потоке LP после любого пробуждения */
        lp_uart_debug_poll();
    }

    return 0;  /* never reached */
}
