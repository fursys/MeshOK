/*
 * meshcore_shared.h
 *
 * Shared memory layout between HP-core and LP-core for MeshCore LoRa protocol.
 * This structure lives in LP RAM and is accessible from both cores.
 *
 * LP-core: receives LoRa packets via SX1262, filters by hash, stores in ring buffer.
 * HP-core: drains ring buffer to SD card, sends TX packets via shared commands.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#if defined(__has_include)
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- MeshCore protocol constants (from MeshCore library) ---- */
#define MC_MAX_PACKET_PAYLOAD   184
#define MC_MAX_PATH_SIZE         64
#define MC_MAX_TRANS_UNIT       255
#define MC_PATH_HASH_SIZE         1

/* MeshCore v1.11+ path encoding: path_len byte contains both hash count and size
 *   bits [5:0] = hash count (0-63 hops)
 *   bits [7:6] = hash size code (0=1 byte, 1=2 bytes, 2=3 bytes, 3=reserved)
 *   hash_size = (path_len >> 6) + 1
 *   hash_count = path_len & 0x3F
 *   path_byte_len = hash_count * hash_size
 */
#define MC_PATH_HASH_SIZE_ENCODED  1   /* Default: 1-byte hashes (v1.0 compatible) */
#define MC_MAX_PATH_HOPS          63   /* Max hops with 1-byte hashes */

/* Packet header bit fields */
#define MC_PH_ROUTE_MASK        0x03
#define MC_PH_TYPE_SHIFT           2
#define MC_PH_TYPE_MASK         0x0F
#define MC_PH_VER_SHIFT           6
#define MC_PH_VER_MASK          0x03
#define MC_PAYLOAD_VER_1        0x00

/* Payload types */
#define MC_TYPE_REQ             0x00
#define MC_TYPE_RESPONSE        0x01
#define MC_TYPE_TXT_MSG         0x02
#define MC_TYPE_ACK             0x03
#define MC_TYPE_ADVERT          0x04
#define MC_TYPE_GRP_TXT         0x05
#define MC_TYPE_GRP_DATA        0x06
#define MC_TYPE_ANON_REQ        0x07
#define MC_TYPE_PATH            0x08
#define MC_TYPE_TRACE           0x09
#define MC_TYPE_MULTIPART       0x0A
#define MC_TYPE_CONTROL         0x0B
#define MC_TYPE_RAW_CUSTOM      0x0F

/* Route types */
#define MC_ROUTE_TRANSPORT_FLOOD    0x00
#define MC_ROUTE_FLOOD              0x01
#define MC_ROUTE_DIRECT             0x02
#define MC_ROUTE_TRANSPORT_DIRECT   0x03

/* ---- LP ↔ HP signalling ---- */

/* Wakeup reasons (LP → HP) */
#define WAKEUP_REASON_NONE          0x00
#define WAKEUP_REASON_BUFFER_FULL   0x01
#define WAKEUP_REASON_SLEEP_BUTTON  0x02
#define WAKEUP_REASON_NEW_CONTACT   0x03

/* Contact Types */
#define MC_CONTACT_CHAT       1
#define MC_CONTACT_REPEATER   2
#define MC_CONTACT_ROOM       3
#define MC_CONTACT_SENSOR     4

/* Auto-add modes (Filter settings) */
#define MC_AUTO_ADD_NONE       0   /* do not auto-add new contacts */
#define MC_AUTO_ADD_ALL        1   /* add all contacts (default) */
#define MC_AUTO_ADD_REPEATERS  2   /* add only repeaters */
#define MC_AUTO_ADD_CHAT       3   /* add only chat users */

/* Commands (HP → LP) */
#define LP_CMD_NONE             0x00
#define LP_CMD_TX_PACKET        0x01   /* Transmit tx_packet[] via LoRa        */
#define LP_CMD_RECONFIG         0x02   /* Re-read lora_config from shared mem  */
#define LP_CMD_DUMP_REQ         0x03   /* HP requests LP to fill dump buffer   */
#define LP_CMD_DUMP_DONE        0x06   /* HP signals dump session complete     */
#define LP_CMD_RX_PEEK          0x07   /* Non-destructive window peek (FRAM or RAM) */
#define LP_CMD_RX_COMMIT        0x08   /* Commit prefix rx_commit_bytes of last window */
#define LP_CMD_RX_ABORT         0x09   /* Close last window without moving cursors */
#define LP_CMD_MC_TEST          0x0A   /* Только CONFIG_MESHOK_MC_TEST_FAULTS (параметры в tx_packet) */

/* Sources of a homogeneous RX window (internal LP s_pending_peek.source) */
#define RX_SRC_FRAM             1
#define RX_SRC_RAM              2

/* Diagnostic flags reported to HP in meshcore_shared.rx_diag_flags */
#define MC_RX_DIAG_FRAM_HDR_CORRUPT     (1u << 0) /* Invalid FRAM header detected & safely reinitialized (raw hex logged) */
#define MC_RX_DIAG_COMMIT_REJECT        (1u << 1) /* rx_commit_bytes not on window record boundary -> rejected */
#define MC_RX_DIAG_COMMIT_POS_MISMATCH  (1u << 2) /* start_pos mismatch on commit -> rejected */
#define MC_RX_DIAG_PEEK_RETRY_LORA      (1u << 3) /* PEEK got 0 items due to s_lora_req -> retry after short pause */
#define MC_RX_DIAG_CORRUPT_RESYNC       (1u << 4) /* Corrupt/incomplete buffer entry skipped with resync (count in HP) */
#define MC_RX_DIAG_COMMIT_IO_FAIL       (1u << 5) /* FRAM header commit write failed; cursor not moved, retry commit */
#define LP_CMD_ACL_WRITE        0x04   /* Write contact data to FRAM slot      */
#define LP_CMD_ACL_DELETE       0x05   /* Mark FRAM slot as inactive           */

/* AXP202 mailbox (HP → LP) */
#define AXP202_CMD_NONE             0x00
#define AXP202_CMD_REFRESH_ALL      0x01
#define AXP202_CMD_READ_REG         0x02
#define AXP202_CMD_WRITE_REG        0x03
#define AXP202_CMD_GET_BAT_VOLTAGE  0x04

/* AXP202 result codes */
#define AXP202_RESULT_PENDING       0x00
#define AXP202_RESULT_OK            0x01
#define AXP202_RESULT_FAIL          0x02
#define AXP202_RESULT_NOT_READY     0x03
#define AXP202_RESULT_INVALID       0x04
#define AXP202_RESULT_BUSY          0x05

/* DS3231M RTC mailbox (HP → LP) */
#define RTC_CMD_NONE                0x00
#define RTC_CMD_READ_TIME           0x01
#define RTC_CMD_WRITE_TIME          0x02

/* DS3231M RTC result codes */
#define RTC_RESULT_PENDING          0x00
#define RTC_RESULT_OK               0x01
#define RTC_RESULT_FAIL             0x02
#define RTC_RESULT_NOT_READY        0x03
#define RTC_RESULT_INVALID          0x04
#define RTC_RESULT_BUSY             0x05

/* TX result codes */
#define TX_RESULT_PENDING       0x00
#define TX_RESULT_SUCCESS       0x01
#define TX_RESULT_FAIL          0x02

/* ACL write result codes */
#define LP_ACL_RESULT_PENDING    0x00
#define LP_ACL_RESULT_OK         0x01
#define LP_ACL_RESULT_ABORTED    0x02
#define LP_ACL_RESULT_FAIL       0x03

/* Dump buffer states (HP ↔ LP ping-pong sync) */
#define DUMP_STATE_IDLE         0x00  /* Buffer free, LP can fill              */
#define DUMP_STATE_READY        0x01  /* LP filled buffer, HP can read         */
#define DUMP_STATE_CONSUMED     0x02  /* HP finished reading, LP can fill next */

/* ---- Sizing ---- */
#define MC_MSG_BUFFER_SIZE      2048  /* 2 KB ring buffer for raw packets (cache) */
#define MC_DUMP_BUFFER_SIZE     2048  /* Dump buffer for FRAM→SD (~7 msgs/batch) */
#define MC_MAX_CHANNELS             40
#define MC_LP_MAX_CONTACTS         32  /* max contacts for LP-core ACK lookup */
#define MC_LP_DEDUP_SIZE           64  /* dedup ring buffer entries on LP-core */
#define MC_PUB_KEY_SIZE            32  /* Curve25519 public key size          */
#define MC_SHARED_SECRET_SIZE      32  /* ECDH shared secret size             */
#define MC_LP_DEDUP_HASH_SIZE       8  /* SHA256 truncated dedup hash         */

/* ACL System Sizing */
#define MC_ACL_MAX_CONTACTS     512
#define MC_ACL_RECORD_SIZE      65  /* 32 pub_key + 32 enc_secret + 1 flags      */
#define MC_ACL_FRAM_BASE        0x001000  /* Starting address for ACL in FRAM */
#define MC_ACL_CACHE_SIZE       3         /* MRU cache size in SRAM */

/* FRAM Message Buffer Sizing */
#define MC_FRAM_MSG_BASE        0x009200  /* Starting address for FRAM message storage */
#define MC_FRAM_HDR_SIZE        32        /* FRAM header size */
#define MC_FRAM_DATA_BASE       (MC_FRAM_MSG_BASE + MC_FRAM_HDR_SIZE)  /* 0x009220 */
#define MC_FRAM_DATA_SIZE       (0x040000 - MC_FRAM_DATA_BASE)         /* 224,736 bytes */

/* Этап 7: версия IPC/layout и мягкий порог раннего BUFFER_FULL wake по свободному FRAM. */
#define MC_IPC_VERSION          2u
#define LP_WAKE_FREE_FRAM_BYTES (4u * MC_MSG_BUFFER_SIZE)              /* 8192 байт свободного FRAM */
#define MC_FRAM_MAGIC           0x4D434652
#define MC_FRAM_HDR_VERSION_V1  1
#define MC_FRAM_HDR_VERSION     2
/* MC_FRAM_WAKE_THRESHOLD removed — HP-core is now woken only when
 * both RAM and FRAM buffers are full, not on a FRAM count threshold. */

/* ---- Structures ---- */

/*
 * Pre-computed contact secret for LP-core ACK generation.
 * HP-core populates this table before going to sleep.
 * LP-core uses it to HMAC-verify + AES-decrypt incoming TXT_MSG
 * and compute ACK CRC without needing Curve25519.
 */
typedef struct __attribute__((packed)) {
    uint8_t  hash;                              /* pub_key[0] for fast lookup  */
    uint8_t  secret[MC_SHARED_SECRET_SIZE];     /* ECDH shared secret (32 B)   */
    uint8_t  pub_key[MC_PUB_KEY_SIZE];          /* sender's full public key    */
} lp_contact_secret_t;  /* 65 bytes per contact */

/* LoRa radio configuration (MeshCore default: 906.875 MHz, SF11, BW250, CR4/7) */
typedef struct __attribute__((packed)) {
    uint32_t frequency_hz;          /* e.g. 906875000                   */
    uint8_t  spreading_factor;      /* 7-12 (default 11)                */
    uint8_t  bandwidth;             /* 0=125, 1=250, 2=500 kHz          */
    uint8_t  coding_rate;           /* 1=4/5, 2=4/6, 3=4/7, 4=4/8      */
    uint16_t preamble_length;       /* symbols (default 16)             */
    uint8_t  sync_word;             /* LoRa sync word (default 0x12)    */
    int8_t   tx_power;              /* dBm (default 22)                 */
} mc_lora_config_t;

/* Buffer entry header — prepended to each raw packet in the ring buffer */
typedef struct __attribute__((packed)) {
    uint8_t len;                    /* Raw packet length (1–255)        */
    int8_t  snr;                    /* SNR × 4                          */
    uint64_t timestamp;             /*Local device time*/
} mc_buf_entry_hdr_t;

#define MC_BUF_ENTRY_HDR_SIZE  (sizeof(mc_buf_entry_hdr_t))  /* 10 bytes: len(1) + snr(1) + timestamp(8) */

/*
 * FRAM message buffer header — lives at MC_FRAM_MSG_BASE in FRAM.
 * Tracks the FRAM ring buffer state for overflow messages.
 */
typedef struct {
    uint32_t magic;         /* 0x4D434652 "MCFR" */
    uint32_t write_ptr;     /* 0..MC_FRAM_DATA_SIZE-1, смещение от MC_FRAM_DATA_BASE */
    uint32_t read_ptr;      /* 0..MC_FRAM_DATA_SIZE-1, смещение от MC_FRAM_DATA_BASE */
    uint32_t used_bytes;    /* занято байт в кольце: 0 .. MC_FRAM_DATA_SIZE */
    uint32_t total_stored;  /* счётчик записанных сообщений с последнего старта/сброса */
    uint32_t total_drained; /* счётчик вычитанных сообщений */
    uint16_t version;       /* MC_FRAM_HDR_VERSION (= 2) */
    uint16_t msg_count;     /* число записей в очереди FRAM */
    uint16_t _reserved;     /* 0 */
    uint16_t checksum;      /* CRC16 первых 30 байт структуры */
} mc_fram_hdr_t;

/*
 * Main shared memory structure.
 * Declared as a global in the LP-core source; HP-core accesses via
 *   extern "C" uint8_t ulp_meshcore_shared[];
 *   meshcore_shared_t *shared =
 *       reinterpret_cast<meshcore_shared_t *>(&ulp_meshcore_shared);
 * The unsized byte-array declaration is required because the symbol is a
 * linker-provided address (start of the LP shared region), not a real
 * C/C++ object — a uint32_t declaration triggers -Warray-bounds on
 * field accesses through the cast pointer.
 */
typedef struct __attribute__((aligned(4))) {
    /* ===== Configuration (HP writes, LP reads) ===== */

    uint8_t          identity_hash;
    uint8_t          self_pub_key[MC_PUB_KEY_SIZE];          /* 32 bytes */
    uint8_t          self_pub_key_valid;
    uint8_t          channel_hashes[MC_MAX_CHANNELS];
    uint8_t          num_channels;
    uint8_t          config_default_hash_size;               /* 1, 2, or 3 (from Settings) */
    uint8_t          config_auto_add_mode;                   /* MC_AUTO_ADD_* */
    uint8_t          hp_core_active;
    mc_lora_config_t lora_config;                            /* 11 bytes (packed) */
    uint8_t          config_scope_key[16];                   /* flood scope TransportKey (all 0 = unscoped) */

    /* ===== Status (LP writes, HP reads) ===== */

    volatile uint8_t  lp_initialized;       /* 1 = SX1262 init done */
    volatile uint8_t  wakeup_reason;        /* WAKEUP_REASON_* */
    volatile uint16_t rx_packet_count;      /* total RX packets (FTDI status code 2, UI, logs) */
    volatile uint16_t filtered_count;       /* packets that passed filter (also LP-internal store check) */
    volatile uint8_t  sx1262_error;         /* last SX1262 error code (reconfig rollback check) */
    volatile uint8_t  sleep_button_pending; /* 1 = button pressed while HP active */

    /* ===== TX command (HP → LP) ===== */

    volatile uint8_t  command;              /* LP_CMD_* */
    volatile uint8_t  tx_len;
    volatile uint8_t  tx_result;            /* TX_RESULT_* */
    volatile uint8_t  lp_acl_result;        /* LP_ACL_RESULT_* */
    uint8_t           tx_packet[MC_MAX_TRANS_UNIT];

    /* ===== Radio filter feature flag ===== */

    volatile uint8_t  promisc_mode;         /* 1 = accept ALL packets, skip filter */

    /* ===== ACL System (FRAM-based) ===== */

    volatile uint8_t  lp_acl_initialized;   /* 1 = Index built and ready */
    volatile uint16_t lp_acl_index[256];    /* Prefix-to-Slot mapping */
    volatile uint16_t lp_acl_cmd_slot;      /* Target slot for commands */
    uint8_t           lp_acl_cmd_data[65];  /* 65B record: 32 pub + 32 enc_secret + 1 flags */

    /* ===== LP-core deduplication table (accessed only by LP) ===== */

    uint8_t  lp_dedup_table[MC_LP_DEDUP_SIZE][MC_LP_DEDUP_HASH_SIZE]; /* 64×8 = 512 bytes */
    uint8_t  lp_dedup_idx;                   /* circular write index */

    /* ===== AXP202 power management mailbox ===== */

    volatile uint8_t  axp202_ready;
    volatile uint8_t  axp202_command;
    volatile uint8_t  axp202_result;
    volatile uint8_t  axp202_reg;
    volatile uint8_t  axp202_value;
    volatile uint8_t  axp202_error;
    volatile uint8_t  axp202_seq;
    volatile uint8_t  axp202_power_source;
    volatile uint8_t  axp202_charging;
    volatile uint16_t axp202_battery_mv;
    volatile uint16_t axp202_charge_ma;
    volatile uint16_t axp202_discharge_ma;

    /* ===== DS3231M RTC mailbox ===== */

    volatile uint8_t  rtc_ready;
    volatile uint8_t  rtc_command;
    volatile uint8_t  rtc_result;
    volatile uint8_t  rtc_error;
    volatile uint16_t rtc_year;
    volatile uint8_t  rtc_month;
    volatile uint8_t  rtc_day;
    volatile uint8_t  rtc_hour;
    volatile uint8_t  rtc_minute;
    volatile uint8_t  rtc_second;
    volatile uint64_t lp_timestamp;         /* current UNIX timestamp (UTC), updated by 1Hz SQW */

    /* ===== FRAM Message Buffer Metadata ===== */

    volatile uint8_t  fram_msg_initialized;   /* 1 = FRAM msg header valid (used by LP) */
    volatile uint16_t fram_msg_count;         /* Messages in FRAM (mirror) */
    volatile uint32_t fram_msg_total_stored;  /* Lifetime writes to FRAM (P3 quiet-window check) */
    volatile uint8_t  fram_pending_drain;     /* 1 = FRAM has msgs, HP should drain */
    volatile uint8_t  dump_state;             /* DUMP_STATE_* for ping-pong sync */
    volatile uint16_t dump_msg_count;         /* Messages in current dump block */
    volatile uint16_t dump_data_len;          /* Bytes used in dump_buffer */

    /* Pending ECDH Mirror (LP → HP): LP fills on new Chat ADVERT, HP reads pub_key[32]
     * on early wakeup/headless ECDH (prefix = pub_key[0]). Compacted by HP. */
#define MC_ACL_PENDING_ECDH_SIZE  16
    volatile uint8_t  pending_ecdh_count;
    struct mc_pending_ecdh_entry {
        uint8_t  pub_key[32];
    } pending_ecdh[MC_ACL_PENDING_ECDH_SIZE];

    /* ===== Ring buffer ===== */

    volatile uint16_t buf_head;             /* write position (LP advances) */
    volatile uint16_t buf_tail;             /* read position (HP advances) */
    uint8_t           buffer[MC_MSG_BUFFER_SIZE];

    /* ===== Dump buffer (LP writes from FRAM/RAM, HP reads for SD) ===== */

    uint8_t           dump_buffer[MC_DUMP_BUFFER_SIZE];

    /* ===== RX window / session IPC ===== */

    volatile uint16_t rx_commit_bytes;      /* HP writes before LP_CMD_RX_COMMIT */
    volatile uint16_t rx_diag_flags;        /* LP → HP: MC_RX_DIAG_* flags (protocol result, not debug) */
    volatile uint32_t lp_session_nonce;     /* HP writes; detects LP RAM loss */
    volatile uint8_t  lp_tx_step;           /* TX progress: 0=idle, 1-6=sx_start_tx (gateway/TX watchdog) */
    volatile uint32_t lp_loop_count;        /* WFI iterations (LP recovery loops_moved check) */
    volatile uint32_t lp_crash_cause;       /* mcause on LP panic (0=no crash) */
    volatile uint32_t lp_crash_pc;          /* mepc on LP panic */

    volatile uint16_t ring_full_drops;      /* LP physical ring drops (saturating) */
    volatile uint16_t ipc_version;          /* MC_IPC_VERSION, written by HP */

    /* ===== Diagnostic-only fields (CONFIG_MESHOK_LP_SHARED_DIAG) ===== */
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
    volatile uint16_t rx_crc_errors;
    volatile uint16_t rx_dropped;
    volatile uint32_t max_drain_count;
    volatile uint16_t lp_last_irq;
    volatile uint8_t  lp_main_state;
    volatile uint8_t  lp_fram_ok;
    volatile uint8_t  lp_fram_id[4];
    volatile uint16_t lp_ack_sent;
    volatile uint16_t lp_ack_fail;
    volatile uint8_t  axp202_irq_status[5];
    volatile uint8_t  axp202_irq_count;
    /* HP-owned sleep/headless/LP-watchdog telemetry; read by FTDI UART debug code 4. */
    volatile uint32_t s6_diag[12];
#endif
#if defined(CONFIG_MESHOK_LP_STACK_PAINT) && CONFIG_MESHOK_LP_STACK_PAINT
    volatile uint32_t lp_bor_count;         /* stack-paint bss_end mailbox for HP selftest */
#endif
} meshcore_shared_t;

/* Индексы s6_diag */
#define S6D_HP_BOOTS            0u
#define S6D_USER_UI_STARTS      1u
#define S6D_HEADLESS_STARTS     2u
#define S6D_HEADLESS_SLEEP_RET  3u
#define S6D_BACKLIGHT_CALLS     4u
#define S6D_DISPLAY_PWR_CALLS   5u
#define S6D_LP_RECOVERIES       6u
#define S6D_LAST_HEADLESS_FLAGS 7u
#define S6D_WD_SNAP_CMD         8u
#define S6D_WD_SNAP_STATE_STEP  9u
#define S6D_WD_SNAP_CRASH       10u
#define S6D_P4_FAIL_TOTAL       11u

/* BEGIN SHARED LAYOUT STATIC ASSERTS (auto-generated from offsetof; keep in sync with doc/SHARED_MEMORY.md) */
#ifdef __cplusplus
#define MC_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define MC_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, identity_hash) == 0, "layout offsetof identity_hash");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, self_pub_key) == 1, "layout offsetof self_pub_key");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, self_pub_key_valid) == 33, "layout offsetof self_pub_key_valid");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, channel_hashes) == 34, "layout offsetof channel_hashes");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, num_channels) == 74, "layout offsetof num_channels");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, config_default_hash_size) == 75, "layout offsetof config_default_hash_size");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, config_auto_add_mode) == 76, "layout offsetof config_auto_add_mode");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, hp_core_active) == 77, "layout offsetof hp_core_active");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lora_config) == 78, "layout offsetof lora_config");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, config_scope_key) == 89, "layout offsetof config_scope_key");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_initialized) == 105, "layout offsetof lp_initialized");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, wakeup_reason) == 106, "layout offsetof wakeup_reason");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rx_packet_count) == 108, "layout offsetof rx_packet_count");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, filtered_count) == 110, "layout offsetof filtered_count");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, sx1262_error) == 112, "layout offsetof sx1262_error");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, sleep_button_pending) == 113, "layout offsetof sleep_button_pending");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, command) == 114, "layout offsetof command");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, tx_len) == 115, "layout offsetof tx_len");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, tx_result) == 116, "layout offsetof tx_result");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_acl_result) == 117, "layout offsetof lp_acl_result");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, tx_packet) == 118, "layout offsetof tx_packet");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, promisc_mode) == 373, "layout offsetof promisc_mode");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_acl_initialized) == 374, "layout offsetof lp_acl_initialized");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_acl_index) == 376, "layout offsetof lp_acl_index");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_acl_cmd_slot) == 888, "layout offsetof lp_acl_cmd_slot");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_acl_cmd_data) == 890, "layout offsetof lp_acl_cmd_data");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_dedup_table) == 955, "layout offsetof lp_dedup_table");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_dedup_idx) == 1467, "layout offsetof lp_dedup_idx");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_ready) == 1468, "layout offsetof axp202_ready");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_command) == 1469, "layout offsetof axp202_command");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_result) == 1470, "layout offsetof axp202_result");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_reg) == 1471, "layout offsetof axp202_reg");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_value) == 1472, "layout offsetof axp202_value");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_error) == 1473, "layout offsetof axp202_error");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_seq) == 1474, "layout offsetof axp202_seq");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_power_source) == 1475, "layout offsetof axp202_power_source");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_charging) == 1476, "layout offsetof axp202_charging");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_battery_mv) == 1478, "layout offsetof axp202_battery_mv");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_charge_ma) == 1480, "layout offsetof axp202_charge_ma");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_discharge_ma) == 1482, "layout offsetof axp202_discharge_ma");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rtc_ready) == 1484, "layout offsetof rtc_ready");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rtc_command) == 1485, "layout offsetof rtc_command");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rtc_result) == 1486, "layout offsetof rtc_result");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rtc_error) == 1487, "layout offsetof rtc_error");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rtc_year) == 1488, "layout offsetof rtc_year");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rtc_month) == 1490, "layout offsetof rtc_month");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rtc_day) == 1491, "layout offsetof rtc_day");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rtc_hour) == 1492, "layout offsetof rtc_hour");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rtc_minute) == 1493, "layout offsetof rtc_minute");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rtc_second) == 1494, "layout offsetof rtc_second");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_timestamp) == 1496, "layout offsetof lp_timestamp");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, fram_msg_initialized) == 1504, "layout offsetof fram_msg_initialized");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, fram_msg_count) == 1506, "layout offsetof fram_msg_count");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, fram_msg_total_stored) == 1508, "layout offsetof fram_msg_total_stored");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, fram_pending_drain) == 1512, "layout offsetof fram_pending_drain");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, dump_state) == 1513, "layout offsetof dump_state");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, dump_msg_count) == 1514, "layout offsetof dump_msg_count");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, dump_data_len) == 1516, "layout offsetof dump_data_len");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, pending_ecdh_count) == 1518, "layout offsetof pending_ecdh_count");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, pending_ecdh) == 1519, "layout offsetof pending_ecdh");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, buf_head) == 2032, "layout offsetof buf_head");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, buf_tail) == 2034, "layout offsetof buf_tail");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, buffer) == 2036, "layout offsetof buffer");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, dump_buffer) == 4084, "layout offsetof dump_buffer");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rx_commit_bytes) == 6132, "layout offsetof rx_commit_bytes");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rx_diag_flags) == 6134, "layout offsetof rx_diag_flags");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_session_nonce) == 6136, "layout offsetof lp_session_nonce");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_tx_step) == 6140, "layout offsetof lp_tx_step");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_loop_count) == 6144, "layout offsetof lp_loop_count");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_crash_cause) == 6148, "layout offsetof lp_crash_cause");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_crash_pc) == 6152, "layout offsetof lp_crash_pc");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, ring_full_drops) == 6156, "layout offsetof ring_full_drops");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, ipc_version) == 6158, "layout offsetof ipc_version");
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rx_crc_errors) == 6160, "layout offsetof rx_crc_errors");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, rx_dropped) == 6162, "layout offsetof rx_dropped");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, max_drain_count) == 6164, "layout offsetof max_drain_count");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_last_irq) == 6168, "layout offsetof lp_last_irq");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_main_state) == 6170, "layout offsetof lp_main_state");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_fram_ok) == 6171, "layout offsetof lp_fram_ok");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_fram_id) == 6172, "layout offsetof lp_fram_id");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_ack_sent) == 6176, "layout offsetof lp_ack_sent");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_ack_fail) == 6178, "layout offsetof lp_ack_fail");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_irq_status) == 6180, "layout offsetof axp202_irq_status");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, axp202_irq_count) == 6185, "layout offsetof axp202_irq_count");
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, s6_diag) == 6188, "layout offsetof s6_diag");
#endif
#if defined(CONFIG_MESHOK_LP_STACK_PAINT) && CONFIG_MESHOK_LP_STACK_PAINT
#if defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_bor_count) == 6236, "layout offsetof lp_bor_count diag");
#else
MC_STATIC_ASSERT(offsetof(meshcore_shared_t, lp_bor_count) == 6160, "layout offsetof lp_bor_count");
#endif
#endif
#if (defined(CONFIG_MESHOK_LP_SHARED_DIAG) && CONFIG_MESHOK_LP_SHARED_DIAG)
#if (defined(CONFIG_MESHOK_LP_STACK_PAINT) && CONFIG_MESHOK_LP_STACK_PAINT)
MC_STATIC_ASSERT(sizeof(meshcore_shared_t) == 6240, "layout sizeof meshcore_shared_t diag+paint");
#else
MC_STATIC_ASSERT(sizeof(meshcore_shared_t) == 6240, "layout sizeof meshcore_shared_t diag");
#endif
#else
#if (defined(CONFIG_MESHOK_LP_STACK_PAINT) && CONFIG_MESHOK_LP_STACK_PAINT)
MC_STATIC_ASSERT(sizeof(meshcore_shared_t) == 6168, "layout sizeof meshcore_shared_t paint");
#else
MC_STATIC_ASSERT(sizeof(meshcore_shared_t) == 6160, "layout sizeof meshcore_shared_t");
#endif
#endif
MC_STATIC_ASSERT(sizeof(mc_lora_config_t) == 11, "layout sizeof mc_lora_config_t");
MC_STATIC_ASSERT(MC_BUF_ENTRY_HDR_SIZE == 10, "layout MC_BUF_ENTRY_HDR_SIZE");
MC_STATIC_ASSERT(sizeof(((meshcore_shared_t *)0)->pending_ecdh[0]) == 32, "layout sizeof pending_ecdh entry");
MC_STATIC_ASSERT(offsetof(mc_fram_hdr_t, magic) == 0, "v2 magic@0");
MC_STATIC_ASSERT(offsetof(mc_fram_hdr_t, write_ptr) == 4, "v2 write_ptr@4");
MC_STATIC_ASSERT(offsetof(mc_fram_hdr_t, read_ptr) == 8, "v2 read_ptr@8");
MC_STATIC_ASSERT(offsetof(mc_fram_hdr_t, used_bytes) == 12, "v2 used_bytes@12");
MC_STATIC_ASSERT(offsetof(mc_fram_hdr_t, total_stored) == 16, "v2 total_stored@16");
MC_STATIC_ASSERT(offsetof(mc_fram_hdr_t, total_drained) == 20, "v2 total_drained@20");
MC_STATIC_ASSERT(offsetof(mc_fram_hdr_t, version) == 24, "v2 version@24");
MC_STATIC_ASSERT(offsetof(mc_fram_hdr_t, msg_count) == 26, "v2 msg_count@26");
MC_STATIC_ASSERT(offsetof(mc_fram_hdr_t, checksum) == 30, "v2 checksum@30");
MC_STATIC_ASSERT(sizeof(mc_fram_hdr_t) == MC_FRAM_HDR_SIZE, "layout sizeof mc_fram_hdr_t == MC_FRAM_HDR_SIZE");
/* END SHARED LAYOUT STATIC ASSERTS */

/* ---- Inline helpers ---- */

static inline uint8_t mc_get_payload_type(uint8_t header)
{
    return (header >> MC_PH_TYPE_SHIFT) & MC_PH_TYPE_MASK;
}

static inline uint8_t mc_get_route_type(uint8_t header)
{
    return header & MC_PH_ROUTE_MASK;
}

static inline uint8_t mc_get_payload_ver(uint8_t header)
{
    return (header >> MC_PH_VER_SHIFT) & MC_PH_VER_MASK;
}

static inline bool mc_has_transport_codes(uint8_t header)
{
    uint8_t rt = mc_get_route_type(header);
    return rt == MC_ROUTE_TRANSPORT_FLOOD || rt == MC_ROUTE_TRANSPORT_DIRECT;
}

/* Free space in ring buffer */
static inline uint16_t mc_buf_free(const meshcore_shared_t *s)
{
    if (s->buf_head >= s->buf_tail)
        return MC_MSG_BUFFER_SIZE - (s->buf_head - s->buf_tail) - 1;
    else
        return s->buf_tail - s->buf_head - 1;
}

/* Write bytes to ring buffer (wrap-around safe) */
static inline void mc_buf_write(meshcore_shared_t *s,
                                const uint8_t *data, uint16_t len)
{
    for (uint16_t i = 0; i < len; i++) {
        s->buffer[s->buf_head] = data[i];
        s->buf_head = (s->buf_head + 1) % MC_MSG_BUFFER_SIZE;
    }
}

/* Read bytes from ring buffer, advancing tail */
static inline void mc_buf_read(meshcore_shared_t *s,
                               uint8_t *data, uint16_t len)
{
    for (uint16_t i = 0; i < len; i++) {
        data[i] = s->buffer[s->buf_tail];
        s->buf_tail = (s->buf_tail + 1) % MC_MSG_BUFFER_SIZE;
    }
}

/* Peek bytes from ring buffer at offset, no tail advance */
static inline void mc_buf_peek(const meshcore_shared_t *s,
                               uint8_t *data, uint16_t offset, uint16_t len)
{
    uint16_t pos = (s->buf_tail + offset) % MC_MSG_BUFFER_SIZE;
    for (uint16_t i = 0; i < len; i++) {
        data[i] = s->buffer[pos];
        pos = (pos + 1) % MC_MSG_BUFFER_SIZE;
    }
}

/* ---- MeshCore v1.11+ path encoding helpers ---- */

/**
 * \brief Get hash size in bytes from encoded path_len
 * \param path_len Encoded path length byte from wire format
 * \returns Hash size: 1, 2, 3 or 4 bytes (4 = size code 0b11, reserved/invalid)
 */
static inline uint8_t mc_path_get_hash_size(uint8_t path_len)
{
    return ((path_len >> 6) & 0x03) + 1;
}

/**
 * \brief Get hash count (number of hops) from encoded path_len
 * \param path_len Encoded path length byte from wire format
 * \returns Number of hops: 0-63
 */
static inline uint8_t mc_path_get_hash_count(uint8_t path_len)
{
    return path_len & 0x3F;
}

/**
 * \brief Get total path byte length from encoded path_len
 * \param path_len Encoded path length byte from wire format
 * \returns Total bytes: hash_count * hash_size
 */
static inline uint8_t mc_path_get_byte_len(uint8_t path_len)
{
    uint8_t sz = mc_path_get_hash_size(path_len);
    if (sz > 3) return 0;  /* size code 0b11 is reserved */
    return (uint8_t)(mc_path_get_hash_count(path_len) * sz);
}

/**
 * \brief Encode hash size and count into path_len byte
 * \param hash_size Hash size in bytes (1, 2, or 3)
 * \param hash_count Number of hops (0-63)
 * \returns Encoded path_len byte for wire format
 */
static inline uint8_t mc_path_encode(uint8_t hash_size, uint8_t hash_count)
{
    if (hash_size < 1) hash_size = 1;
    if (hash_size > 3) hash_size = 3;
    return ((hash_size - 1) << 6) | (hash_count & 0x3F);
}

/**
 * \brief Validate encoded path_len byte
 * \param path_len Encoded path length byte from wire format
 * \returns true if valid, false if reserved or exceeds MAX_PATH_SIZE
 */
static inline bool mc_path_is_valid(uint8_t path_len)
{
    uint8_t hash_size = mc_path_get_hash_size(path_len);
    uint8_t hash_count = mc_path_get_hash_count(path_len);

    if (hash_size > 3) return false;  /* code 0b11 (4 bytes) is reserved */
    if ((uint16_t)hash_count * hash_size > MC_MAX_PATH_SIZE) return false;

    return true;
}

/**
 * \brief Create empty path (path_len = 0, hash_size = 1)
 * \returns Encoded path_len byte for empty path
 */
static inline uint8_t mc_path_empty(void)
{
    return mc_path_encode(1, 0);
}

/*
 * Simple CRC16 for FRAM header validation (CCITT-16: poly=0x1021, init=0xFFFF)
 */
static inline uint16_t fram_hdr_crc16(const uint8_t *data, uint32_t len)
{
    uint16_t crc = 0xFFFF;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int j = 0; j < 8; j++) {
            if (crc & 0x8000)
                crc = (crc << 1) ^ 0x1021;
            else
                crc <<= 1;
        }
    }
    return crc;
}

#ifdef __cplusplus
}
#endif
