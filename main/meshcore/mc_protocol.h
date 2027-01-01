#pragma once

/*
 * Этап 5 шаг 5.2: чистый протокольный модуль MeshCore (без ESP-IDF/FreeRTOS/LVGL/stdio).
 * Вся криптография подаётся таблицей mc_crypto_ops_t:
 *   - на плате — mbedtls + components/ed25519 (mc_crypto_mbedtls.c или адаптер сервиса);
 *   - на хосте — OpenSSL EVP/HMAC/SHA + components/ed25519 в тестах.
 * Сборка пакетов сохраняет wire-формат текущей прошивки (закреплён golden-векторами).
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "meshcore_shared.h" /* MC_TYPE_*, MC_ROUTE_*, mc_path_* inline helpers (чистые) */

#ifdef __cplusplus
extern "C" {
#endif

#define MC_PROTO_MAX_TEXT_LEN        160   /* MAX_TEXT_LEN референса = 10*16; публичный DTO имеет 161 байт с NUL */
#define MC_PROTO_GRP_PLAIN_MAX       176   /* макс. inner data_len GRP_TXT, при котором cipher(<=176)+chan_hash(1)+MAC(2) <= 184 */
#define MC_PROTO_CIPHER_MAC_SIZE       2
#define MC_PROTO_BLOCK_SIZE           16
#define MC_PROTO_MAX_KEY_CANDS        12
#define MC_PROTO_MAX_CH_CANDS          4
#define MC_PROTO_ACK_HASH_SIZE         4
#define MC_PROTO_MAX_ACKS_PER_PKT      4

/* Политика повторов неподтверждённого DM (план 5.4 + референс faq.md 5.3 + 2-битный attempt&3):
 * 3 повтора после начальной попытки (attempt = 0,1,2,3 — всего максимум 4 передачи), последний повтор flood. */
#define MC_PROTO_DM_MAX_RETRIES       3u
#define MC_PROTO_DM_MAX_ATTEMPTS      (MC_PROTO_DM_MAX_RETRIES + 1u)

/* Таймауты ожидания ACK по референсу MyMesh::calcFlood/DirectTimeoutMillisFor. */
#define MC_PROTO_SEND_TIMEOUT_BASE_MS         500u
#define MC_PROTO_FLOOD_TIMEOUT_AIR_FACTOR     16u
#define MC_PROTO_DIRECT_TIMEOUT_PERHOP_NUM    6u
#define MC_PROTO_DIRECT_TIMEOUT_PERHOP_EXTRA  250u

typedef enum {
    MC_PROTO_OK              = 0,
    MC_PROTO_SKIP            = 1, /* не наша/неподдерживаемая/дубль — обработанный пропуск (P8) */
    MC_PROTO_ERR_ARG         = -1,
    MC_PROTO_ERR_LEN         = -2,
    MC_PROTO_ERR_HEADER      = -3,
    MC_PROTO_ERR_PATH        = -4,
    MC_PROTO_ERR_PAYLOAD_BIG = -5,
    MC_PROTO_ERR_MAC         = -6, /* MAC/ключ не подошли — внешний пакет (SKIP на уровне ядра) */
    MC_PROTO_ERR_TYPE        = -7, /* не plain text — SKIP */
    MC_PROTO_ERR_TOO_LONG    = -8, /* превышен честный wire-лимит текста — отклоняем без молчаливого усечения */
    MC_PROTO_ERR_CRYPTO      = -9
} mc_proto_rc_t;

typedef struct {
    void (*sha256)(const uint8_t *data, size_t len, uint8_t out32[32]);
    void (*hmac_sha256)(const uint8_t *key, uint16_t key_len, const uint8_t *data, size_t data_len, uint8_t out32[32]);
    /* Один 16-байтный блок AES-128-ECB (0 = успех, иное — ошибка) */
    int (*aes_enc_block)(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16]);
    int (*aes_dec_block)(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16]);
    void (*ecdh)(uint8_t out32[32], const uint8_t pub32[32], const uint8_t prv64[64]);
    void (*sign_ed25519)(uint8_t sig64[64], const uint8_t *msg, size_t msg_len, const uint8_t pub32[32], const uint8_t prv64[64]);
} mc_crypto_ops_t;

typedef struct {
    uint8_t header;
    uint8_t ver;             /* 0 или 1 */
    uint8_t ptype;
    uint8_t route;
    bool has_tc;
    uint16_t tc1, tc2;       /* LE16 из transport codes при has_tc, иначе 0 */
    uint8_t path_len_enc;    /* байт path encoding (hash size в битах 7:6, count 5:0) */
    uint8_t path_hash_size;  /* 1..3 */
    uint8_t path_bytes_len;  /* count * hash_size */
    uint16_t payload_off;    /* смещение начала payload в raw */
    uint16_t payload_len;    /* len - payload_off (<= MC_MAX_PACKET_PAYLOAD = 184) */
    const uint8_t *path;     /* указатель на байты пути внутри raw */
    const uint8_t *payload;  /* указатель на payload внутри raw */
} mc_proto_hdr_t;

int mc_proto_parse_header(const uint8_t *raw, uint16_t len, mc_proto_hdr_t *out);
uint16_t mc_proto_transport_code(const mc_crypto_ops_t *ops, const uint8_t key16[16],
                                 uint8_t ptype, const uint8_t *payload, uint16_t payload_len);

/* Region Scope ключ = SHA256("#" + bare_name)[0..16] с правилами normalize текущего кода.
 * Возвращает 1 если ключ задан (нормализованное имя), 0 для "*" / пустого (unscoped), -1 при недопустимом имени. */
int mc_proto_scope_key_from_name(const mc_crypto_ops_t *ops, const char *name, uint8_t out_key16[16]);
bool mc_proto_scope_key_active(const uint8_t key16[16]);
/* Эффективный scope канала: ch_scope "" (default), "*" (unscoped), "#name" — точно как в текущем коде. */
bool mc_proto_resolve_channel_scope(const mc_crypto_ops_t *ops, const char *ch_scope, const uint8_t default_scope_key[16], uint8_t out_key16[16]);

/* ---- Результаты расшифровки входящих сообщений ---- */
typedef struct {
    uint8_t sender_pub_key[32];
    uint8_t sender_prefix6[6];
    uint32_t timestamp;
    uint8_t attempt;          /* dec[4] & 3 */
    uint16_t text_len;        /* длина text без NUL */
    char text[MC_PROTO_MAX_TEXT_LEN + 1];
    uint8_t path_len_enc;
} mc_proto_dm_msg_t;

typedef struct {
    uint8_t channel_slot;
    uint32_t timestamp;
    uint16_t text_len;
    /* Полный расшифрованный plaintext-текст включая внутренний префикс "<Sender>: ",
     * как сохранял текущий ingest в хранилище (для побайтовой совместимости истории и UI). */
    char text[MC_PROTO_MAX_TEXT_LEN + 1];
    uint8_t path_len_enc;
} mc_proto_grp_msg_t;

/* Callback подбора кандидата ключа для DM: вернуть 1 если выдан кандидат с индексом cand_idx
 * (по src_hash и hash_size), 0 если больше кандидатов нет. */
typedef int (*mc_proto_key_cand_cb)(void *ud, const uint8_t *src_hash, uint8_t hash_size,
                                   uint32_t cand_idx, uint8_t out_secret32[32], uint8_t out_pub32[32]);
/* Callback кандидата канала по channel_hash (до 4 кандидатов): out_psk_secret32 (32 B, как в mc_channel_t.psk), out_slot. */
typedef int (*mc_proto_ch_cand_cb)(void *ud, uint8_t channel_hash, uint32_t cand_idx,
                                   uint8_t out_psk32[32], uint8_t *out_slot);

int mc_proto_decrypt_txt(const mc_crypto_ops_t *ops, const mc_proto_hdr_t *hdr,
                         mc_proto_key_cand_cb key_cb, void *cb_ud, mc_proto_dm_msg_t *out);
/* Расшифровка PATH_RETURN (MC_TYPE_PATH) и извлечение внутреннего ACK (extra_type == PAYLOAD_TYPE_ACK).
 * Формат inner data референса createPathReturn: [path_len_enc][path bytes][extra_type][extra...].
 * ACK хеш = первые 4 байта extra. Возвращает MC_PROTO_OK или отрицательный код / MC_PROTO_ERR_TYPE. */
int mc_proto_decrypt_path_ack(const mc_crypto_ops_t *ops, const mc_proto_hdr_t *hdr,
                              mc_proto_key_cand_cb key_cb, void *cb_ud, uint8_t out_ack4[4]);

int mc_proto_decrypt_grp(const mc_crypto_ops_t *ops, const mc_proto_hdr_t *hdr,
                         mc_proto_ch_cand_cb ch_cb, void *cb_ud, mc_proto_grp_msg_t *out);

/* ---- ADVERT ---- */
typedef struct {
    uint8_t pub_key[32];
    uint32_t timestamp;
    uint8_t signature[64];
    uint8_t flags;          /* app_data[0] */
    uint8_t type_code;      /* flags & 0x0F */
    char name[32];          /* имя из ADV_NAME_MASK или "" */
    uint8_t name_len;
    const uint8_t *app_data; /* указатель на app_data внутри raw */
    uint16_t app_data_len;
} mc_proto_advert_t;

int mc_proto_parse_advert(const mc_proto_hdr_t *hdr, mc_proto_advert_t *out);

/* ---- Сборка пакетов (wire-формат текущей прошивки) ---- */
int mc_proto_build_advert(const mc_crypto_ops_t *ops, uint8_t *out, uint16_t max_out, uint16_t *out_len,
                          const uint8_t pub_key32[32], const uint8_t prv64[64], const char *name,
                          uint32_t timestamp, uint8_t path_hash_size, const uint8_t scope_key16[16]);

/* Возвращает максимальное число байт пользовательского текста в GRP_TXT для имени отправителя. */
int mc_proto_grp_max_user_text(const char *sender_name);
int mc_proto_build_grp(const mc_crypto_ops_t *ops, uint8_t *out, uint16_t max_out, uint16_t *out_len,
                       uint8_t chan_hash, const uint8_t psk32[32], const char *sender_name, const char *text,
                       uint32_t timestamp, uint8_t path_hash_size, const uint8_t scope_key16[16],
                       bool truncate_text_to_limit);

/* Сборка TXT_MSG для попытки attempt (0..MC_PROTO_DM_MAX_RETRIES). Возвращает также expected_ack4
 * = SHA256(plaintext[0..5+text_len] || sender_pub32)[0..4] (формула BaseChatMesh::composeMsgPacket). */
int mc_proto_build_txt(const mc_crypto_ops_t *ops, uint8_t *out, uint16_t max_out, uint16_t *out_len,
                       const uint8_t dest_pub32[32], const uint8_t src_pub32[32], const uint8_t shared_secret32[32],
                       const char *text, uint32_t timestamp, uint8_t attempt,
                       const uint8_t scope_key16[16], uint8_t expected_ack4[4]);

void mc_proto_expected_ack_hash(const mc_crypto_ops_t *ops, const uint8_t *plain, uint16_t plain_data_len,
                                const uint8_t recipient_self_pub32[32], uint8_t out_ack4[4]);

/* ---- ACK и MULTIPART ---- */
int mc_proto_build_ack(const mc_crypto_ops_t *ops, uint8_t *out, uint16_t max_out, uint16_t *out_len,
                       const uint8_t ack_hash4[4], uint8_t route, const uint8_t scope_key16[16], uint8_t path_hash_size);
int mc_proto_build_multi_ack(uint8_t *out, uint16_t max_out, uint16_t *out_len,
                             const uint8_t ack_hash4[4], uint8_t remaining, uint8_t route,
                             const uint8_t scope_key16[16], const mc_crypto_ops_t *ops, uint8_t path_hash_size);

/* Извлекает 4-байтные ACK-хеши из прямого ACK (payload>=4) или MULTIPART-ACK
 * (референс createMultiAck: payload[0] = (remaining<<4)|PAYLOAD_TYPE_ACK, далее байты ACK).
 * Возвращает число извлечённых хешей (0..max_out) или <0 при ошибке длины. */
int mc_proto_extract_ack_hashes(const uint8_t *payload, uint16_t payload_len, uint8_t ptype,
                                uint8_t out_hashes[][4], int max_out);

/* ---- Эфирное время и таймауты ACK (референс MyMesh) ---- */
uint32_t mc_proto_est_airtime_ms(uint8_t sf, uint8_t bw_idx, uint8_t coding_rate, uint16_t preamble_symbols, uint16_t payload_len);
uint32_t mc_proto_flood_timeout_ms(uint32_t airtime_ms);
uint32_t mc_proto_direct_timeout_ms(uint32_t airtime_ms, uint8_t path_hash_count);
/* Вычисляет timeout ожидания ACK по route пакета: FLOOD/TRANSPORT_FLOOD -> flood формула, иначе direct. */
uint32_t mc_proto_timeout_for_route(uint8_t route, uint32_t airtime_ms, uint8_t path_hash_count);

#ifdef __cplusplus
}
#endif
