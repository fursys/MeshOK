#include "mc_protocol.h"

#include <stdio.h>
#include <string.h>

#define MC_SCOPE_NAME_LEN_LOCAL 31u

static size_t bounded_strlen(const char *s, size_t max_n)
{
    if (!s) return 0;
    size_t n = 0;
    while (n < max_n && s[n] != '\0') n++;
    return n;
}

static size_t utf8_safe_prefix(const char *s, size_t len, size_t max_bytes)
{
    if (!s) return 0;
    if (len > max_bytes) len = max_bytes;
    size_t i = 0;
    while (i < len) {
        uint8_t c = (uint8_t)s[i];
        if (c == 0) break;
        size_t cl = 1;
        if ((c & 0x80u) == 0) cl = 1;
        else if ((c & 0xE0u) == 0xC0u) cl = 2;
        else if ((c & 0xF0u) == 0xE0u) cl = 3;
        else if ((c & 0xF8u) == 0xF0u) cl = 4;
        else break;
        if (i + cl > len) break;
        bool ok = true;
        for (size_t k = 1; k < cl; k++) {
            if (((uint8_t)s[i + k] & 0xC0u) != 0x80u) { ok = false; break; }
        }
        if (!ok) break;
        i += cl;
    }
    return i;
}

static bool ops_valid(const mc_crypto_ops_t *ops)
{
    return ops && ops->sha256 && ops->hmac_sha256 && ops->aes_enc_block && ops->aes_dec_block;
}

/* ---- Заголовок пакета ---- */

int mc_proto_parse_header(const uint8_t *raw, uint16_t len, mc_proto_hdr_t *out)
{
    if (!raw || !out) return MC_PROTO_ERR_ARG;
    memset(out, 0, sizeof(*out));
    if (len < 3) return MC_PROTO_ERR_LEN;

    uint8_t header = raw[0];
    uint8_t ver = mc_get_payload_ver(header);
    if (ver > MC_PAYLOAD_VER_1) return MC_PROTO_ERR_HEADER;

    uint8_t ptype = mc_get_payload_type(header);
    uint8_t route = mc_get_route_type(header);
    bool has_tc = mc_has_transport_codes(header);

    uint32_t idx = 1;
    uint16_t tc1 = 0, tc2 = 0;
    if (has_tc) {
        if (idx + 4u >= len) return MC_PROTO_ERR_LEN; /* нужны 4 Б TC и минимум path_len+payload */
        tc1 = (uint16_t)raw[idx] | ((uint16_t)raw[idx + 1] << 8);
        tc2 = (uint16_t)raw[idx + 2] | ((uint16_t)raw[idx + 3] << 8);
        idx += 4u;
    }
    if (idx >= len) return MC_PROTO_ERR_LEN;

    uint8_t path_len_enc = raw[idx++];
    if (!mc_path_is_valid(path_len_enc)) return MC_PROTO_ERR_PATH; /* код 0b11 отвергается здесь */
    uint8_t path_bytes_len = mc_path_get_byte_len(path_len_enc);
    uint32_t path_start = idx;
    idx += path_bytes_len;
    if (idx >= len) return MC_PROTO_ERR_LEN; /* >=1 байта payload обязателен (как текущий парсер) */
    if ((uint32_t)(len - idx) > MC_MAX_PACKET_PAYLOAD) return MC_PROTO_ERR_PAYLOAD_BIG;

    out->header = header;
    out->ver = ver;
    out->ptype = ptype;
    out->route = route;
    out->has_tc = has_tc;
    out->tc1 = tc1;
    out->tc2 = tc2;
    out->path_len_enc = path_len_enc;
    out->path_hash_size = mc_path_get_hash_size(path_len_enc);
    out->path_bytes_len = path_bytes_len;
    out->payload_off = (uint16_t)idx;
    out->payload_len = (uint16_t)(len - idx);
    out->path = raw + path_start;
    out->payload = raw + idx;
    return MC_PROTO_OK;
}

uint16_t mc_proto_transport_code(const mc_crypto_ops_t *ops, const uint8_t key16[16],
                                 uint8_t ptype, const uint8_t *payload, uint16_t payload_len)
{
    if (!ops_valid(ops) || !key16 || (payload_len > 0 && !payload)) return 0;
    uint8_t msg[1 + MC_MAX_PACKET_PAYLOAD];
    if (payload_len > MC_MAX_PACKET_PAYLOAD) payload_len = MC_MAX_PACKET_PAYLOAD;
    msg[0] = ptype;
    if (payload_len > 0) memcpy(msg + 1, payload, payload_len);
    uint8_t hmac_full[32];
    ops->hmac_sha256(key16, 16, msg, (size_t)(1u + payload_len), hmac_full);
    uint16_t code = (uint16_t)hmac_full[0] | ((uint16_t)hmac_full[1] << 8);
    if (code == 0) code++;
    else if (code == 0xFFFF) code--;
    return code;
}

/* ---- Scope / регионы ---- */

bool mc_proto_scope_key_active(const uint8_t key16[16])
{
    if (!key16) return false;
    uint8_t acc = 0;
    for (int i = 0; i < 16; i++) acc |= key16[i];
    return acc != 0;
}

static bool is_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int normalize_scope_bare(const char *input, char *bare_out, size_t bare_size)
{
    if (!input || !bare_out) return -1;
    while (is_ws(*input)) input++;
    if (*input == '#') input++;

    char tmp[MC_SCOPE_NAME_LEN_LOCAL + 16];
    snprintf(tmp, sizeof(tmp), "%s", input);
    size_t len = strlen(tmp);
    while (len > 0 && is_ws(tmp[len - 1])) tmp[--len] = '\0';
    if (len == 0) return 0;
    if (strcmp(tmp, "*") == 0) return 0;
    if (len >= bare_size || len >= MC_SCOPE_NAME_LEN_LOCAL - 1) return -2;

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)tmp[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '$';
        if (!ok) return -2;
    }
    memcpy(bare_out, tmp, len + 1);
    return 1;
}

int mc_proto_scope_key_from_name(const mc_crypto_ops_t *ops, const char *name, uint8_t out_key16[16])
{
    if (!ops_valid(ops) || !out_key16) return -1;
    char bare[MC_SCOPE_NAME_LEN_LOCAL];
    int r = normalize_scope_bare(name, bare, sizeof(bare));
    if (r != 1) {
        memset(out_key16, 0, 16);
        return (r == 0) ? 0 : -1;
    }
    char hashtag[MC_SCOPE_NAME_LEN_LOCAL + 1];
    int n = snprintf(hashtag, sizeof(hashtag), "#%s", bare);
    if (n <= 0 || n >= (int)sizeof(hashtag)) return -1;
    uint8_t sha[32];
    ops->sha256((const uint8_t *)hashtag, (size_t)n, sha);
    memcpy(out_key16, sha, 16);
    return mc_proto_scope_key_active(out_key16) ? 1 : 0;
}

bool mc_proto_resolve_channel_scope(const mc_crypto_ops_t *ops, const char *ch_scope,
                                    const uint8_t default_scope_key[16], uint8_t out_key16[16])
{
    if (out_key16) memset(out_key16, 0, 16);
    if (ch_scope && ch_scope[0] == '*') return false;
    if (ch_scope && ch_scope[0] == '#') {
        uint8_t k[16];
        if (mc_proto_scope_key_from_name(ops, ch_scope, k) == 1) {
            if (out_key16) memcpy(out_key16, k, 16);
            return true;
        }
        return false;
    }
    if (mc_proto_scope_key_active(default_scope_key)) {
        if (out_key16) memcpy(out_key16, default_scope_key, 16);
        return true;
    }
    return false;
}

/* ---- Криптографические примитивы формата ---- */

static int aes_encrypt_zero_pad(const mc_crypto_ops_t *ops, const uint8_t key16[16],
                                const uint8_t *src, uint32_t src_len, uint8_t *dest)
{
    uint32_t written = 0;
    while (src_len >= 16u) {
        if (ops->aes_enc_block(key16, src, dest + written) != 0) return -1;
        src += 16; src_len -= 16u; written += 16u;
    }
    if (src_len > 0) {
        uint8_t tmp[16];
        memset(tmp, 0, sizeof(tmp));
        memcpy(tmp, src, src_len);
        if (ops->aes_enc_block(key16, tmp, dest + written) != 0) return -1;
        written += 16u;
    }
    return (int)written;
}

static int encrypt_then_mac(const mc_crypto_ops_t *ops, const uint8_t secret32[32],
                            uint8_t *dest, const uint8_t *src, uint32_t src_len)
{
    int enc_len = aes_encrypt_zero_pad(ops, secret32, src, src_len, dest + MC_PROTO_CIPHER_MAC_SIZE);
    if (enc_len < 0) return -1;
    uint8_t hmac_full[32];
    ops->hmac_sha256(secret32, 32, dest + MC_PROTO_CIPHER_MAC_SIZE, (size_t)enc_len, hmac_full);
    memcpy(dest, hmac_full, MC_PROTO_CIPHER_MAC_SIZE);
    return MC_PROTO_CIPHER_MAC_SIZE + enc_len;
}

static int mac_then_decrypt(const mc_crypto_ops_t *ops, const uint8_t secret32[32],
                            uint8_t *dest, const uint8_t *src, int src_len)
{
    if (!src || src_len <= MC_PROTO_CIPHER_MAC_SIZE) return 0;
    const uint8_t *cipher = src + MC_PROTO_CIPHER_MAC_SIZE;
    int cipher_len = src_len - MC_PROTO_CIPHER_MAC_SIZE;
    if (cipher_len <= 0 || (cipher_len % 16) != 0) return 0;

    uint8_t hmac_full[32];
    ops->hmac_sha256(secret32, 32, cipher, (size_t)cipher_len, hmac_full);
    uint8_t diff = 0;
    for (int i = 0; i < MC_PROTO_CIPHER_MAC_SIZE; i++) diff |= (uint8_t)(hmac_full[i] ^ src[i]);
    if (diff != 0) return 0;

    for (int off = 0; off < cipher_len; off += 16) {
        if (ops->aes_dec_block(secret32, cipher + off, dest + off) != 0) return 0;
    }
    return cipher_len;
}

/* ---- Расшифровка DM и GRP ---- */

int mc_proto_decrypt_txt(const mc_crypto_ops_t *ops, const mc_proto_hdr_t *hdr,
                         mc_proto_key_cand_cb key_cb, void *cb_ud, mc_proto_dm_msg_t *out)
{
    if (!ops_valid(ops) || !hdr || !key_cb || !out) return MC_PROTO_ERR_ARG;
    memset(out, 0, sizeof(*out));
    const uint8_t *pl = hdr->payload;
    int plen = (int)hdr->payload_len;
    uint8_t path_len_enc = hdr->path_len_enc;

    uint8_t preferred_hash_size = hdr->path_hash_size;
    if (preferred_hash_size < 1 || preferred_hash_size > 3) preferred_hash_size = 1;
    uint8_t hs_try[3] = { preferred_hash_size, 0, 0 };
    int hs_cnt = 1;
    for (uint8_t hs = 1; hs <= 3; hs++) {
        if (hs != preferred_hash_size) hs_try[hs_cnt++] = hs;
    }

    uint8_t dec[256];
    for (int hsi = 0; hsi < hs_cnt; hsi++) {
        uint8_t hash_size = hs_try[hsi];
        int poff = 0;
        if (poff >= plen) continue;
        if (2 * (int)hash_size + MC_PROTO_CIPHER_MAC_SIZE + 16 > plen) continue;

        const uint8_t *src_hash = &pl[hash_size];
        const uint8_t *enc_data = &pl[2 * hash_size];
        int enc_len = plen - (2 * hash_size);

        for (uint32_t ci = 0; ci < MC_PROTO_MAX_KEY_CANDS; ci++) {
            uint8_t secret[32], cand_pub[32];
            memset(secret, 0, sizeof(secret));
            memset(cand_pub, 0, sizeof(cand_pub));
            int have = key_cb(cb_ud, src_hash, hash_size, ci, secret, cand_pub);
            if (!have) break;
            int dl = mac_then_decrypt(ops, secret, dec, enc_data, enc_len);
            if (dl > 5) {
                uint8_t txt_flags = dec[4] >> 2;
                if (txt_flags != 0) return MC_PROTO_ERR_TYPE;

                uint32_t ts = 0;
                memcpy(&ts, dec, 4);
                const char *tp = (const char *)&dec[5];
                int text_len = dl - 5;
                while (text_len > 0 && tp[text_len - 1] == '\0') text_len--;
                if (text_len < 0) text_len = 0;
                size_t safe = utf8_safe_prefix(tp, (size_t)text_len, MC_PROTO_MAX_TEXT_LEN);
                memcpy(out->text, tp, safe);
                out->text[safe] = '\0';
                out->text_len = (uint16_t)safe;
                out->timestamp = ts;
                out->attempt = dec[4] & 3u;
                out->path_len_enc = path_len_enc;
                memcpy(out->sender_pub_key, cand_pub, 32);
                memcpy(out->sender_prefix6, cand_pub, 6);
                return MC_PROTO_OK;
            }
        }
    }
    return MC_PROTO_ERR_MAC;
}

int mc_proto_decrypt_grp(const mc_crypto_ops_t *ops, const mc_proto_hdr_t *hdr,
                         mc_proto_ch_cand_cb ch_cb, void *cb_ud, mc_proto_grp_msg_t *out)
{
    if (!ops_valid(ops) || !hdr || !ch_cb || !out) return MC_PROTO_ERR_ARG;
    memset(out, 0, sizeof(*out));
    const uint8_t *pl = hdr->payload;
    int plen = (int)hdr->payload_len;
    if (plen < 1 + MC_PROTO_CIPHER_MAC_SIZE + 16) return MC_PROTO_ERR_LEN;

    uint8_t chan_hash = pl[0];
    const uint8_t *enc_data = &pl[1];
    int enc_len = plen - 1;
    uint8_t dec[256];

    for (uint32_t ci = 0; ci < MC_PROTO_MAX_CH_CANDS; ci++) {
        uint8_t psk[32], slot = 0;
        memset(psk, 0, sizeof(psk));
        int have = ch_cb(cb_ud, chan_hash, ci, psk, &slot);
        if (!have) break;
        int dl = mac_then_decrypt(ops, psk, dec, enc_data, enc_len);
        if (dl <= 5) continue;
        uint8_t txt_type = dec[4];
        if ((txt_type >> 2) != 0) return MC_PROTO_ERR_TYPE;

        const char *text_ptr = (const char *)&dec[5];
        int text_len = dl - 5;
        int actual_len = 0;
        while (actual_len < text_len && text_ptr[actual_len] != '\0') actual_len++;
        if (actual_len <= 0) return MC_PROTO_ERR_TYPE;
        size_t safe = utf8_safe_prefix(text_ptr, (size_t)actual_len, MC_PROTO_MAX_TEXT_LEN);
        memcpy(out->text, text_ptr, safe);
        out->text[safe] = '\0';
        out->text_len = (uint16_t)safe;
        out->channel_slot = slot;
        out->path_len_enc = hdr->path_len_enc;
        uint32_t ts = 0;
        memcpy(&ts, dec, 4);
        out->timestamp = ts;
        return MC_PROTO_OK;
    }
    return MC_PROTO_ERR_MAC;
}

int mc_proto_decrypt_path_ack(const mc_crypto_ops_t *ops, const mc_proto_hdr_t *hdr,
                              mc_proto_key_cand_cb key_cb, void *cb_ud, uint8_t out_ack4[4])
{
    if (!ops_valid(ops) || !hdr || !key_cb || !out_ack4) return MC_PROTO_ERR_ARG;
    if (hdr->ptype != MC_TYPE_PATH) return MC_PROTO_ERR_TYPE;

    const uint8_t *pl = hdr->payload;
    int plen = (int)hdr->payload_len;
    if (plen < 2 + MC_PROTO_CIPHER_MAC_SIZE + 16) return MC_PROTO_ERR_LEN;

    uint8_t preferred_hash_size = hdr->path_hash_size;
    if (preferred_hash_size < 1 || preferred_hash_size > 3) preferred_hash_size = 1;
    uint8_t hs_try[3] = { preferred_hash_size, 0, 0 };
    int hs_cnt = 1;
    for (uint8_t hs = 1; hs <= 3; hs++) {
        if (hs != preferred_hash_size) hs_try[hs_cnt++] = hs;
    }

    uint8_t dec[256];
    for (int hsi = 0; hsi < hs_cnt; hsi++) {
        uint8_t hash_size = hs_try[hsi];
        if (2 * (int)hash_size + MC_PROTO_CIPHER_MAC_SIZE + 16 > plen) continue;

        const uint8_t *src_hash = &pl[hash_size];
        const uint8_t *enc_data = &pl[2 * hash_size];
        int enc_len = plen - (2 * hash_size);

        for (uint32_t ci = 0; ci < MC_PROTO_MAX_KEY_CANDS; ci++) {
            uint8_t secret[32], cand_pub[32];
            memset(secret, 0, sizeof(secret));
            memset(cand_pub, 0, sizeof(cand_pub));
            int have = key_cb(cb_ud, src_hash, hash_size, ci, secret, cand_pub);
            if (!have) break;
            int dl = mac_then_decrypt(ops, secret, dec, enc_data, enc_len);
            memset(secret, 0, sizeof(secret));
            if (dl <= 0) continue;

            uint8_t penc = dec[0];
            if (!mc_path_is_valid(penc)) continue;
            int pb = (int)mc_path_get_byte_len(penc);
            int k = 1 + pb;
            if (k + 1 + MC_PROTO_ACK_HASH_SIZE > dl) continue; /* нужен extra_type + минимум 4 байта ACK */
            uint8_t extra_type = (uint8_t)(dec[k] & 0x0Fu);
            if (extra_type != MC_TYPE_ACK) return MC_PROTO_ERR_TYPE;
            memcpy(out_ack4, &dec[k + 1], MC_PROTO_ACK_HASH_SIZE);
            return MC_PROTO_OK;
        }
    }
    return MC_PROTO_ERR_MAC;
}

/* ---- ADVERT ---- */

int mc_proto_parse_advert(const mc_proto_hdr_t *hdr, mc_proto_advert_t *out)
{
    if (!hdr || !out || !hdr->payload) return MC_PROTO_ERR_ARG;
    memset(out, 0, sizeof(*out));
    const uint8_t *pl = hdr->payload;
    const uint32_t base_off = 32u + 4u + 64u; /* 100 */
    if ((uint32_t)hdr->payload_len < base_off + 1u) return MC_PROTO_ERR_LEN;

    memcpy(out->pub_key, pl, 32);
    uint32_t ts = 0;
    memcpy(&ts, pl + 32, 4);
    out->timestamp = ts;
    memcpy(out->signature, pl + 36, 64);

    const uint8_t *app = pl + base_off;
    uint16_t app_len = (uint16_t)(hdr->payload_len - base_off);
    out->app_data = app;
    out->app_data_len = app_len;
    uint8_t flags = app[0];
    out->flags = flags;
    out->type_code = flags & 0x0Fu;

    /* Строгая проверка смещений ai ДО каждой арифметики/чтения (без знакового переполнения) */
    uint32_t ai = 1u;
    if (flags & 0x10u) { if (ai > app_len || (uint32_t)(app_len - ai) < 8u) return MC_PROTO_ERR_LEN; ai += 8u; }
    if (flags & 0x20u) { if (ai > app_len || (uint32_t)(app_len - ai) < 2u) return MC_PROTO_ERR_LEN; ai += 2u; }
    if (flags & 0x40u) { if (ai > app_len || (uint32_t)(app_len - ai) < 2u) return MC_PROTO_ERR_LEN; ai += 2u; }

    out->name[0] = '\0';
    out->name_len = 0;
    if (flags & 0x80u) {
        if (ai > app_len) return MC_PROTO_ERR_LEN;
        uint32_t avail = (uint32_t)(app_len - ai);
        uint32_t nlen = (avail < 31u) ? avail : 31u;
        if (nlen > 0) memcpy(out->name, app + ai, nlen);
        out->name[nlen] = '\0';
        out->name_len = (uint8_t)nlen;
    }
    return MC_PROTO_OK;
}

/* ---- Сборка пакетов ---- */

static void wrap_outer_flood(uint8_t *out, uint16_t *out_idx, const uint8_t *payload, uint16_t plen,
                             uint8_t ptype, uint8_t path_hash_size,
                             const uint8_t scope_key16[16], const mc_crypto_ops_t *ops)
{
    bool scoped = mc_proto_scope_key_active(scope_key16);
    uint16_t i = 0;
    if (scoped) {
        out[i++] = (uint8_t)((ptype << MC_PH_TYPE_SHIFT) | MC_ROUTE_TRANSPORT_FLOOD);
        uint16_t code = mc_proto_transport_code(ops, scope_key16, ptype, payload, plen);
        out[i++] = (uint8_t)(code & 0xFF);
        out[i++] = (uint8_t)(code >> 8);
        out[i++] = 0;
        out[i++] = 0;
    } else {
        out[i++] = (uint8_t)((ptype << MC_PH_TYPE_SHIFT) | MC_ROUTE_FLOOD);
    }
    out[i++] = mc_path_encode(path_hash_size, 0);
    memcpy(&out[i], payload, plen);
    i = (uint16_t)(i + plen);
    *out_idx = i;
}

int mc_proto_build_advert(const mc_crypto_ops_t *ops, uint8_t *out, uint16_t max_out, uint16_t *out_len,
                          const uint8_t pub_key32[32], const uint8_t prv64[64], const char *name,
                          uint32_t timestamp, uint8_t path_hash_size, const uint8_t scope_key16[16])
{
    if (!ops_valid(ops) || !ops->sign_ed25519 || !out || !out_len || !pub_key32 || !prv64) return MC_PROTO_ERR_ARG;
    uint8_t app_data[34];
    int ai = 0;
    app_data[ai++] = 0x01 | 0x80;
    int name_len = (int)bounded_strlen(name, 31u);
    if (name_len > 0) memcpy(&app_data[ai], name, (size_t)name_len);
    ai += name_len;

    uint8_t payload[32 + 4 + 64 + 34];
    int pl = 0;
    memcpy(&payload[pl], pub_key32, 32); pl += 32;
    memcpy(&payload[pl], &timestamp, 4); pl += 4;
    int sig_off = pl; pl += 64;
    memcpy(&payload[pl], app_data, (size_t)ai); pl += ai;

    uint8_t msg[32 + 4 + 34];
    int ml = 0;
    memcpy(&msg[ml], pub_key32, 32); ml += 32;
    memcpy(&msg[ml], &timestamp, 4); ml += 4;
    memcpy(&msg[ml], app_data, (size_t)ai); ml += ai;
    ops->sign_ed25519(&payload[sig_off], msg, (size_t)ml, pub_key32, prv64);

    uint16_t total_len = 0;
    if ((uint16_t)((mc_proto_scope_key_active(scope_key16) ? 6 : 2) + pl) > max_out) return MC_PROTO_ERR_LEN;
    wrap_outer_flood(out, &total_len, payload, (uint16_t)pl, MC_TYPE_ADVERT, path_hash_size, scope_key16, ops);
    if (total_len > max_out) return MC_PROTO_ERR_LEN;
    *out_len = total_len;
    return MC_PROTO_OK;
}

int mc_proto_grp_max_user_text(const char *sender_name)
{
    size_t nl = bounded_strlen(sender_name, 31u);
    int pfx = (int)nl + 2; /* snprintf "%s: " */
    int ii = 5 + pfx;
    int room = (int)MC_PROTO_GRP_PLAIN_MAX - ii;
    return room > 0 ? room : 0;
}

int mc_proto_build_grp(const mc_crypto_ops_t *ops, uint8_t *out, uint16_t max_out, uint16_t *out_len,
                       uint8_t chan_hash, const uint8_t psk32[32], const char *sender_name, const char *text,
                       uint32_t timestamp, uint8_t path_hash_size, const uint8_t scope_key16[16],
                       bool truncate_text_to_limit)
{
    if (!ops_valid(ops) || !out || !out_len || !psk32 || !text) return MC_PROTO_ERR_ARG;
    uint8_t inner[5 + 200 + 32];
    int ii = 0;
    memcpy(&inner[ii], &timestamp, 4); ii += 4;
    inner[ii++] = 0; /* TXT_TYPE_PLAIN */

    size_t rem = sizeof(inner) - (size_t)ii - 1u;
    int pfx = snprintf((char *)&inner[ii], rem, "%s: ", sender_name ? sender_name : "");
    if (pfx < 0 || (size_t)pfx >= rem) return MC_PROTO_ERR_TOO_LONG;
    ii += pfx;

    size_t raw_tlen = strlen(text);
    size_t safe_tlen = utf8_safe_prefix(text, raw_tlen, 1024u);
    int room = (int)MC_PROTO_GRP_PLAIN_MAX - ii;
    if (room < 0) return MC_PROTO_ERR_TOO_LONG;
    if ((int)safe_tlen > room) {
        if (!truncate_text_to_limit) return MC_PROTO_ERR_TOO_LONG;
        safe_tlen = utf8_safe_prefix(text, (size_t)room, (size_t)room);
    }
    if (safe_tlen > 0) memcpy(&inner[ii], text, safe_tlen);
    ii += (int)safe_tlen;

    uint8_t payload[256];
    int pi = 0;
    payload[pi++] = chan_hash;
    int enc_mac = encrypt_then_mac(ops, psk32, &payload[pi], inner, (uint32_t)ii);
    if (enc_mac < 0) return MC_PROTO_ERR_CRYPTO;
    pi += enc_mac;
    if (pi > MC_MAX_PACKET_PAYLOAD) return MC_PROTO_ERR_PAYLOAD_BIG;

    uint16_t n = 0;
    if ((uint16_t)((mc_proto_scope_key_active(scope_key16) ? 6 : 2) + pi) > max_out) return MC_PROTO_ERR_LEN;
    wrap_outer_flood(out, &n, payload, (uint16_t)pi, MC_TYPE_GRP_TXT, path_hash_size, scope_key16, ops);
    if (n > max_out) return MC_PROTO_ERR_LEN;
    *out_len = n;
    return MC_PROTO_OK;
}

int mc_proto_build_txt(const mc_crypto_ops_t *ops, uint8_t *out, uint16_t max_out, uint16_t *out_len,
                       const uint8_t dest_pub32[32], const uint8_t src_pub32[32], const uint8_t shared_secret32[32],
                       const char *text, uint32_t timestamp, uint8_t attempt,
                       const uint8_t scope_key16[16], uint8_t expected_ack4[4])
{
    if (!ops_valid(ops) || !out || !out_len || !dest_pub32 || !src_pub32 || !shared_secret32 || !text) return MC_PROTO_ERR_ARG;
    if (attempt > MC_PROTO_DM_MAX_RETRIES) return MC_PROTO_ERR_ARG; /* 0..3 вмещаются в attempt&3 без ext байта */
    size_t text_len = strlen(text);
    if (text_len > MC_PROTO_MAX_TEXT_LEN) return MC_PROTO_ERR_TOO_LONG;
    if (text_len > 0 && utf8_safe_prefix(text, text_len, MC_PROTO_MAX_TEXT_LEN) != text_len) return MC_PROTO_ERR_ARG;

    uint8_t inner[5 + MC_PROTO_MAX_TEXT_LEN];
    memcpy(inner, &timestamp, 4);
    inner[4] = (uint8_t)(attempt & 3u);
    if (text_len > 0) memcpy(inner + 5, text, text_len);
    uint32_t data_len = (uint32_t)(5u + text_len);

    if (expected_ack4) {
        uint8_t hbuf[5 + MC_PROTO_MAX_TEXT_LEN + 32];
        memcpy(hbuf, inner, data_len);
        memcpy(hbuf + data_len, src_pub32, 32);
        uint8_t sha[32];
        ops->sha256(hbuf, data_len + 32u, sha);
        memcpy(expected_ack4, sha, MC_PROTO_ACK_HASH_SIZE);
    }

    uint8_t payload[256];
    int pi = 0;
    payload[pi++] = dest_pub32[0]; /* dest_hash 1 байт — как текущий builder (MC_TXT_MSG_HASH_SIZE=1) */
    payload[pi++] = src_pub32[0];  /* src_hash 1 байт */
    int enc_mac = encrypt_then_mac(ops, shared_secret32, &payload[pi], inner, data_len);
    if (enc_mac < 0) return MC_PROTO_ERR_CRYPTO;
    pi += enc_mac;
    if (pi > MC_MAX_PACKET_PAYLOAD) return MC_PROTO_ERR_PAYLOAD_BIG;

    uint16_t n = 0;
    if ((uint16_t)((mc_proto_scope_key_active(scope_key16) ? 6 : 2) + pi) > max_out) return MC_PROTO_ERR_LEN;
    /* Текущий builder для TXT_MSG кодирует path_len с hash_size = MC_TXT_MSG_HASH_SIZE (1) */
    wrap_outer_flood(out, &n, payload, (uint16_t)pi, MC_TYPE_TXT_MSG, 1, scope_key16, ops);
    if (n > max_out) return MC_PROTO_ERR_LEN;
    *out_len = n;
    return MC_PROTO_OK;
}

void mc_proto_expected_ack_hash(const mc_crypto_ops_t *ops, const uint8_t *plain, uint16_t plain_data_len,
                                const uint8_t recipient_self_pub32[32], uint8_t out_ack4[4])
{
    if (!ops_valid(ops) || !plain || !recipient_self_pub32 || !out_ack4) return;
    uint8_t hbuf[5 + MC_PROTO_MAX_TEXT_LEN + 32];
    uint16_t n = (plain_data_len <= 5u + MC_PROTO_MAX_TEXT_LEN) ? plain_data_len : (5u + MC_PROTO_MAX_TEXT_LEN);
    memcpy(hbuf, plain, n);
    memcpy(hbuf + n, recipient_self_pub32, 32);
    uint8_t sha[32];
    ops->sha256(hbuf, (size_t)(n + 32u), sha);
    memcpy(out_ack4, sha, MC_PROTO_ACK_HASH_SIZE);
}

/* ---- ACK / MULTIPART ---- */

int mc_proto_build_ack(const mc_crypto_ops_t *ops, uint8_t *out, uint16_t max_out, uint16_t *out_len,
                       const uint8_t ack_hash4[4], uint8_t route, const uint8_t scope_key16[16], uint8_t path_hash_size)
{
    if (!ops_valid(ops) || !out || !out_len || !ack_hash4) return MC_PROTO_ERR_ARG;
    if (max_out < 10) return MC_PROTO_ERR_LEN;
    uint8_t i = 0;
    uint8_t r = route;
    if (r == MC_ROUTE_FLOOD && mc_proto_scope_key_active(scope_key16)) r = MC_ROUTE_TRANSPORT_FLOOD;
    out[i++] = (uint8_t)((MC_TYPE_ACK << MC_PH_TYPE_SHIFT) | r);
    uint8_t pay[4];
    memcpy(pay, ack_hash4, 4);
    if (r == MC_ROUTE_TRANSPORT_FLOOD || r == MC_ROUTE_TRANSPORT_DIRECT) {
        uint16_t code = mc_proto_transport_code(ops, scope_key16, MC_TYPE_ACK, pay, 4);
        out[i++] = (uint8_t)(code & 0xFF);
        out[i++] = (uint8_t)(code >> 8);
        out[i++] = 0;
        out[i++] = 0;
    }
    out[i++] = (r == MC_ROUTE_DIRECT) ? mc_path_encode(path_hash_size, 0) : mc_path_encode(1, 0);
    memcpy(&out[i], pay, 4);
    i = (uint8_t)(i + 4u);
    *out_len = i;
    return MC_PROTO_OK;
}

int mc_proto_build_multi_ack(uint8_t *out, uint16_t max_out, uint16_t *out_len,
                             const uint8_t ack_hash4[4], uint8_t remaining, uint8_t route,
                             const uint8_t scope_key16[16], const mc_crypto_ops_t *ops, uint8_t path_hash_size)
{
    if (!ops || !out || !out_len || !ack_hash4) return MC_PROTO_ERR_ARG;
    if (max_out < 12) return MC_PROTO_ERR_LEN;
    uint8_t pay[5];
    pay[0] = (uint8_t)((remaining << 4) | MC_TYPE_ACK);
    memcpy(&pay[1], ack_hash4, 4);
    uint8_t r = route;
    if (r == MC_ROUTE_FLOOD && mc_proto_scope_key_active(scope_key16)) r = MC_ROUTE_TRANSPORT_FLOOD;
    uint8_t i = 0;
    out[i++] = (uint8_t)((MC_TYPE_MULTIPART << MC_PH_TYPE_SHIFT) | r);
    if (r == MC_ROUTE_TRANSPORT_FLOOD || r == MC_ROUTE_TRANSPORT_DIRECT) {
        uint16_t code = mc_proto_transport_code(ops, scope_key16, MC_TYPE_MULTIPART, pay, 5);
        out[i++] = (uint8_t)(code & 0xFF);
        out[i++] = (uint8_t)(code >> 8);
        out[i++] = 0;
        out[i++] = 0;
    }
    out[i++] = mc_path_encode(path_hash_size, 0);
    memcpy(&out[i], pay, 5);
    i = (uint8_t)(i + 5u);
    *out_len = i;
    return MC_PROTO_OK;
}

int mc_proto_extract_ack_hashes(const uint8_t *payload, uint16_t payload_len, uint8_t ptype,
                                uint8_t out_hashes[][4], int max_out)
{
    if (!payload || !out_hashes || max_out <= 0) return MC_PROTO_ERR_ARG;
    if (ptype == MC_TYPE_ACK) {
        if (payload_len < MC_PROTO_ACK_HASH_SIZE) return 0;
        memcpy(out_hashes[0], payload, MC_PROTO_ACK_HASH_SIZE);
        return 1;
    }
    if (ptype == MC_TYPE_MULTIPART) {
        if (payload_len < 1u + MC_PROTO_ACK_HASH_SIZE) return 0;
        uint8_t sub_type = payload[0] & 0x0Fu;
        if (sub_type != MC_TYPE_ACK) return 0;
        memcpy(out_hashes[0], payload + 1, MC_PROTO_ACK_HASH_SIZE);
        return 1;
    }
    return 0;
}

/* ---- Эфирное время и таймауты (integer math, без libm) ---- */

uint32_t mc_proto_est_airtime_ms(uint8_t sf, uint8_t bw_idx, uint8_t coding_rate, uint16_t preamble_symbols, uint16_t payload_len)
{
    static const uint32_t bw_hz_table[10] = {
        7812u, 10400u, 15600u, 20800u, 31250u, 41700u, 62500u, 125000u, 250000u, 500000u
    };
    if (sf < 5 || sf > 12) sf = 11;
    uint32_t bw_hz = (bw_idx < 10u) ? bw_hz_table[bw_idx] : 250000u;
    uint8_t ldro = 0;
    /* Правило LDRO из LP sx_init: sf>=11 и bw_idx<=7, либо sf==12 и bw_idx<=8 */
    if ((sf >= 11u && bw_idx <= 7u) || (sf == 12u && bw_idx <= 8u)) ldro = 1u;

    uint32_t tsym_us = (1000000ULL << sf) / bw_hz;
    if (tsym_us == 0) tsym_us = 1;
    uint64_t preamble_us = ((uint64_t)(4u * preamble_symbols + 17u) * tsym_us) / 4u; /* (preamb + 4.25)*tsym */

    int32_t num = 8 * (int32_t)payload_len - 4 * (int32_t)sf + 28 + 16;
    if (num < 0) num = 0;
    uint32_t denom = 4u * (uint32_t)((sf - 2u * ldro > 1u) ? (sf - 2u * ldro) : 1u);
    uint32_t cr_denom = (coding_rate >= 1u && coding_rate <= 4u) ? (4u + coding_rate) : 5u;
    uint64_t n_payload_symb = 8u + ((uint64_t)(uint32_t)num + denom - 1u) / denom * cr_denom;
    uint64_t total_us = preamble_us + n_payload_symb * tsym_us;
    uint32_t ms = (uint32_t)((total_us + 999u) / 1000u);
    return ms > 0 ? ms : 1u;
}

uint32_t mc_proto_flood_timeout_ms(uint32_t airtime_ms)
{
    return MC_PROTO_SEND_TIMEOUT_BASE_MS + MC_PROTO_FLOOD_TIMEOUT_AIR_FACTOR * airtime_ms;
}

uint32_t mc_proto_direct_timeout_ms(uint32_t airtime_ms, uint8_t path_hash_count)
{
    uint32_t mult = (uint32_t)path_hash_count + 1u;
    return MC_PROTO_SEND_TIMEOUT_BASE_MS + (MC_PROTO_DIRECT_TIMEOUT_PERHOP_NUM * airtime_ms + MC_PROTO_DIRECT_TIMEOUT_PERHOP_EXTRA) * mult;
}

uint32_t mc_proto_timeout_for_route(uint8_t route, uint32_t airtime_ms, uint8_t path_hash_count)
{
    if (route == MC_ROUTE_FLOOD || route == MC_ROUTE_TRANSPORT_FLOOD) return mc_proto_flood_timeout_ms(airtime_ms);
    return mc_proto_direct_timeout_ms(airtime_ms, path_hash_count);
}
