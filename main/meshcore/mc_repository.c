#include "mc_repository.h"

#include <string.h>

#include "mc_crypto_esp.h"
#include "mc_lp_gateway.h"

static size_t utf8_char_len_mc(uint8_t lead)
{
    if ((lead & 0x80u) == 0x00u) return 1;
    if ((lead & 0xE0u) == 0xC0u) return 2;
    if ((lead & 0xF0u) == 0xE0u) return 3;
    if ((lead & 0xF8u) == 0xF0u) return 4;
    return 0;
}

static size_t utf8_valid_prefix(const char *s, size_t n)
{
    size_t used = 0;
    while (used < n && s[used] != '\0') {
        uint8_t lead = (uint8_t)s[used];
        size_t clen = utf8_char_len_mc(lead);
        if (clen == 0 || used + clen > n) break;
        if (clen > 1 && lead < 0xC2u) break; /* overlong 2-byte */
        bool ok = true;
        for (size_t i = 1; i < clen; i++) {
            if (((uint8_t)s[used + i] & 0xC0u) != 0x80u) { ok = false; break; }
        }
        if (!ok) break;
        used += clen;
    }
    return used;
}

bool mc_repo_find_contact(const uint8_t pub32[32], mc_contact_t *out)
{
    if (!pub32) return false;
    return meshcore_storage_find_contact_by_key(pub32, out, NULL);
}

bool mc_repo_find_channel(uint8_t slot, mc_channel_t *out)
{
    return meshcore_storage_find_channel_by_slot(slot, out, NULL);
}

int mc_repo_max_user_text_for_chat(const mc_chat_key_t *chat)
{
    if (!chat) return -1;
    int cap = MC_STORE_MAX_MSG_TEXT - 1; /* 160 — лимит text[] в mc_store_msg_rec_t без обрезки */
    if (chat->kind == MC_CHAT_DM) {
        int m = MC_PROTO_MAX_TEXT_LEN;
        return m < cap ? m : cap;
    }
    if (chat->kind == MC_CHAT_CHANNEL) {
        mc_channel_t ch;
        if (!mc_repo_find_channel(chat->u.channel_slot, &ch)) return -1;
        mc_identity_t id;
        memset(&id, 0, sizeof(id));
        if (!meshcore_storage_snapshot_identity(&id)) return -1;
        int room = mc_proto_grp_max_user_text(id.name);
        memset(&id, 0, sizeof(id));
        return room < cap ? room : cap;
    }
    return -1;
}

bool mc_repo_validate_text_for_chat(const mc_chat_key_t *chat, const char *text, int *out_max_limit)
{
    int limit = mc_repo_max_user_text_for_chat(chat);
    if (out_max_limit) *out_max_limit = limit;
    if (limit <= 0 || !text) return false;
    size_t len = strlen(text);
    if (len == 0 || (int)len > limit) return false;
    if (utf8_valid_prefix(text, len) != len) return false;
    return true;
}

bool mc_repo_dm_shared_secret(const uint8_t peer_pub32[32], uint8_t out_secret32[32])
{
    if (!peer_pub32 || !out_secret32) return false;
    meshcore_storage_shared_secret(out_secret32, peer_pub32);
    uint8_t acc = 0;
    for (int i = 0; i < 32; i++) acc |= out_secret32[i];
    return acc != 0;
}

int mc_repo_build_dm_pkt(const mc_chat_key_t *chat_key, const char *text, uint32_t ts, uint8_t attempt,
                         const uint8_t dm_shared32[32], uint8_t expected_ack4[4],
                         uint8_t *out, uint16_t max_out, uint16_t *out_len)
{
    if (!chat_key || chat_key->kind != MC_CHAT_DM) return MC_PROTO_ERR_ARG;
    uint8_t sec[32];
    const uint8_t *use_sec = dm_shared32;
    if (!use_sec) {
        if (!mc_repo_dm_shared_secret(chat_key->u.contact.pub_key, sec)) return MC_PROTO_ERR_CRYPTO;
        use_sec = sec;
    }

    mc_identity_t id;
    memset(&id, 0, sizeof(id));
    if (!meshcore_storage_snapshot_identity(&id)) {
        memset(sec, 0, sizeof(sec));
        return MC_PROTO_ERR_ARG;
    }
    uint8_t scope_key[16] = {0};
    meshcore_storage_get_flood_scope_key(scope_key);

    int rc = mc_proto_build_txt(mc_crypto_esp_ops(), out, max_out, out_len,
                                chat_key->u.contact.pub_key, id.pub_key, use_sec, text, ts, attempt,
                                scope_key, expected_ack4);
    memset(&id, 0, sizeof(id));
    memset(sec, 0, sizeof(sec));
    return rc;
}

int mc_repo_build_grp_pkt(uint8_t channel_slot, const char *text, uint32_t ts,
                          uint8_t *out, uint16_t max_out, uint16_t *out_len, bool *out_scoped)
{
    mc_channel_t ch;
    if (!mc_repo_find_channel(channel_slot, &ch)) return MC_PROTO_ERR_ARG;
    mc_identity_t id;
    memset(&id, 0, sizeof(id));
    if (!meshcore_storage_snapshot_identity(&id)) return MC_PROTO_ERR_ARG;

    uint8_t scope_key[16] = {0};
    bool scoped = meshcore_storage_resolve_channel_scope_key(&ch, scope_key);
    uint8_t path_hs = meshcore_storage_get_hash_size();
    int rc = mc_proto_build_grp(mc_crypto_esp_ops(), out, max_out, out_len, ch.hash, ch.psk, id.name, text,
                                ts, path_hs, scope_key, false);
    if (out_scoped) *out_scoped = scoped;
    memset(&id, 0, sizeof(id));
    return rc;
}

int mc_repo_build_advert_pkt(uint8_t *out, uint16_t max_out, uint16_t *out_len)
{
    mc_identity_t id;
    memset(&id, 0, sizeof(id));
    if (!meshcore_storage_snapshot_identity(&id)) return MC_PROTO_ERR_ARG;
    uint8_t scope_key[16] = {0};
    meshcore_storage_get_flood_scope_key(scope_key);
    uint32_t ts = mc_lp_gw_get_timestamp();
    uint8_t path_hs = meshcore_storage_get_hash_size();
    int rc = mc_proto_build_advert(mc_crypto_esp_ops(), out, max_out, out_len, id.pub_key, id.prv_key,
                                   id.name, ts, path_hs, scope_key);
    memset(&id, 0, sizeof(id));
    return rc;
}
