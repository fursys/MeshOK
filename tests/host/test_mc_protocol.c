#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/evp.h>

#include "mc_protocol.h"
#include "mc_host_crypto.h"
#include "mc_protocol_golden.h"
#include "ed_25519.h"

static const char *g_case = "";
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s (case=%s)\n", __FILE__, __LINE__, #c, g_case); exit(1); } } while (0)

static int g_suites = 0;

static const uint8_t *g_dm_secret_for_cb;
static uint8_t g_dm_pub_for_cb[32];

static int dm_key_cb(void *ud, const uint8_t *src_hash, uint8_t hash_size, uint32_t cand_idx,
                     uint8_t out_secret32[32], uint8_t out_pub32[32])
{
    (void)ud; (void)src_hash; (void)hash_size;
    if (cand_idx != 0) return 0;
    memcpy(out_secret32, g_dm_secret_for_cb, 32);
    memcpy(out_pub32, g_dm_pub_for_cb, 32);
    return 1;
}

static int grp_key_cb(void *ud, uint8_t chan_hash, uint32_t cand_idx,
                      uint8_t out_psk32[32], uint8_t *out_slot)
{
    (void)ud;
    if (cand_idx != 0 || chan_hash != 0x42) return 0;
    memset(out_psk32, 0, 32);
    memcpy(out_psk32, GV_PSK16, 16);
    *out_slot = 5;
    return 1;
}

static void test_fixture_identity(void)
{
    uint8_t pub[32], prv[64];
    ed25519_create_keypair(pub, prv, GV_SEED);
    CHECK(memcmp(pub, GV_PUB, 32) == 0);
    CHECK(memcmp(prv, GV_PRV, 64) == 0);
    g_suites++;
}

static void test_golden_build_and_decrypt(void)
{
    const mc_crypto_ops_t *ops = mc_host_crypto_ops();
    int n_grp = 0, n_dm = 0, n_adv = 0;

    for (int i = 0; i < GV_NUM_VECS; i++) {
        const mc_golden_vec_t *v = &GV_VECS[i];
        g_case = v->name;
        const uint8_t *scope = v->scoped ? GV_SCOPE_A : NULL;
        uint8_t out[256];
        uint16_t out_len = 0;

        if (v->kind == 1) {
            uint8_t psk32[32] = {0};
            memcpy(psk32, GV_PSK16, 16);
            CHECK(mc_proto_build_grp(ops, out, sizeof(out), &out_len, v->chan_hash, psk32, "MeshOK",
                                     v->text, v->ts, v->path_hash_size, scope, false) == MC_PROTO_OK);
            CHECK(out_len == v->len && memcmp(out, v->pkt, v->len) == 0);
            if (memcmp(out, v->pkt, v->len) != 0) {
                fprintf(stderr, "grp diff len %u/%u\n", out_len, v->len);
                for (int k=0;k<out_len;k++) { fprintf(stderr, "%02x", out[k]); } fprintf(stderr, "\n");
                for (int k=0;k<v->len;k++) { fprintf(stderr, "%02x", v->pkt[k]); } fprintf(stderr, "\n");
            }
            n_grp++;

            /* Расшифровка golden пакета обратно */
            mc_proto_hdr_t hdr;
            CHECK(mc_proto_parse_header(v->pkt, v->len, &hdr) == MC_PROTO_OK);
            CHECK(hdr.has_tc == v->scoped && hdr.payload_len > 0);
            if (v->scoped) {
                uint16_t expect_tc = mc_proto_transport_code(ops, GV_SCOPE_A, hdr.ptype, hdr.payload, hdr.payload_len);
                CHECK(hdr.tc1 == expect_tc && hdr.tc2 == 0);
            }
            mc_proto_grp_msg_t gm;
            CHECK(mc_proto_decrypt_grp(ops, &hdr, grp_key_cb, NULL, &gm) == MC_PROTO_OK);
            char exp_grp[200];
            snprintf(exp_grp, sizeof(exp_grp), "MeshOK: %s", v->text);
            CHECK(gm.text_len == strlen(exp_grp) && strcmp(gm.text, exp_grp) == 0 && gm.channel_slot == 5);
        } else if (v->kind == 2) {
            uint8_t exp_ack[4] = {0};
            CHECK(mc_proto_build_txt(ops, out, sizeof(out), &out_len, GV_PEER_PUB, GV_PUB, GV_DM_SHARED,
                                     v->text, v->ts, 0, scope, exp_ack) == MC_PROTO_OK);
            CHECK(out_len == v->len && memcmp(out, v->pkt, v->len) == 0);
            n_dm++;

            mc_proto_hdr_t hdr;
            CHECK(mc_proto_parse_header(v->pkt, v->len, &hdr) == MC_PROTO_OK);
            g_dm_secret_for_cb = GV_DM_SHARED;
            memcpy(g_dm_pub_for_cb, GV_PUB, 32);
            mc_proto_dm_msg_t dm;
            CHECK(mc_proto_decrypt_txt(ops, &hdr, dm_key_cb, NULL, &dm) == MC_PROTO_OK);
            CHECK(dm.text_len == strlen(v->text) && strcmp(dm.text, v->text) == 0 && dm.attempt == 0);
            CHECK(memcmp(dm.sender_pub_key, GV_PUB, 32) == 0);

            /* Независимая проверка формулы ACK: получатель считает SHA256(plain || pub отправителя) */
            uint8_t plain[5 + MC_PROTO_MAX_TEXT_LEN + 4];
            uint32_t ts_le = v->ts;
            memcpy(plain, &ts_le, 4);
            plain[4] = 0;
            size_t tl = strlen(v->text);
            memcpy(plain + 5, v->text, tl);
            uint8_t recv_ack[4];
            mc_proto_expected_ack_hash(ops, plain, (uint16_t)(5 + tl), GV_PUB, recv_ack);
            CHECK(memcmp(recv_ack, exp_ack, 4) == 0);
        } else if (v->kind == 3) {
            CHECK(mc_proto_build_advert(ops, out, sizeof(out), &out_len, GV_PUB, GV_PRV, "MeshOK",
                                        v->ts, v->path_hash_size, scope) == MC_PROTO_OK);
            CHECK(out_len == v->len && memcmp(out, v->pkt, v->len) == 0);
            n_adv++;

            mc_proto_hdr_t hdr;
            CHECK(mc_proto_parse_header(v->pkt, v->len, &hdr) == MC_PROTO_OK);
            mc_proto_advert_t ad;
            CHECK(mc_proto_parse_advert(&hdr, &ad) == MC_PROTO_OK);
            CHECK(ad.timestamp == v->ts && strcmp(ad.name, "MeshOK") == 0 && ad.type_code == MC_CONTACT_CHAT);
            /* Подпись эталонного ADVERT валидна по pub_key внутри пакета */
            uint8_t signed_msg[36 + 32];
            memcpy(signed_msg, ad.pub_key, 32);
            uint32_t ts_le = ad.timestamp;
            memcpy(signed_msg + 32, &ts_le, 4);
            memcpy(signed_msg + 36, ad.app_data, ad.app_data_len);
            CHECK(ed25519_verify(ad.signature, signed_msg, 36 + ad.app_data_len, ad.pub_key) == 1);
        }
    }
    CHECK(n_grp == 8 && n_dm == 5 && n_adv == 2);

    /* Попытки retry 1..3: другой expected ACK, но LP/приёмник ACK формула согласована */
    for (uint8_t att = 1; att <= MC_PROTO_DM_MAX_RETRIES; att++) {
        uint8_t out[256], ack1[4], ack0[4];
        uint16_t l0 = 0, l1 = 0;
        CHECK(mc_proto_build_txt(ops, out, sizeof(out), &l0, GV_PEER_PUB, GV_PUB, GV_DM_SHARED,
                                 "Retry text", 1700000000u, 0, NULL, ack0) == MC_PROTO_OK);
        CHECK(mc_proto_build_txt(ops, out, sizeof(out), &l1, GV_PEER_PUB, GV_PUB, GV_DM_SHARED,
                                 "Retry text", 1700000000u, att, NULL, ack1) == MC_PROTO_OK);
        CHECK(memcmp(ack0, ack1, 4) != 0);

        mc_proto_hdr_t hdr;
        CHECK(mc_proto_parse_header(out, l1, &hdr) == MC_PROTO_OK);
        g_dm_secret_for_cb = GV_DM_SHARED;
        memcpy(g_dm_pub_for_cb, GV_PUB, 32);
        mc_proto_dm_msg_t dm;
        CHECK(mc_proto_decrypt_txt(ops, &hdr, dm_key_cb, NULL, &dm) == MC_PROTO_OK);
        CHECK(dm.attempt == att && strcmp(dm.text, "Retry text") == 0);
    }

    /* Честный лимит длины: 160 принимается, 161 отклоняется с TOO_LONG без молчаливого усечения */
    char t160[161], t161[162];
    memset(t160, 'x', 160); t160[160] = 0;
    memset(t161, 'x', 161); t161[161] = 0;
    uint8_t o[256], a[4];
    uint16_t ol = 0;
    CHECK(mc_proto_build_txt(ops, o, sizeof(o), &ol, GV_PEER_PUB, GV_PUB, GV_DM_SHARED,
                             t160, 1700000001u, 0, NULL, a) == MC_PROTO_OK);
    CHECK(mc_proto_build_txt(ops, o, sizeof(o), &ol, GV_PEER_PUB, GV_PUB, GV_DM_SHARED,
                             t161, 1700000001u, 0, NULL, a) == MC_PROTO_ERR_TOO_LONG);

    /* GRP wire-limit зависит от длины имени */
    CHECK(mc_proto_grp_max_user_text("MeshOK") == 163); /* точный wire room для имени 6 символов */
    CHECK(mc_proto_grp_max_user_text("1234567890123456789012345678901") == 138);
    char t161g[162];
    memset(t161g, 'g', 161); t161g[161] = 0;
    uint8_t psk32b[32] = {0}; memcpy(psk32b, GV_PSK16, 16);
    CHECK(mc_proto_build_grp(ops, o, sizeof(o), &ol, 0x42, psk32b, "1234567890123456789012345678901",
                             t161g, 1700000000u, 1, NULL, false) == MC_PROTO_ERR_TOO_LONG);

    g_suites++;
    printf("PASS test_golden_build_and_decrypt (%d GRP, %d DM, %d ADVERT byte-exact)\n", n_grp, n_dm, n_adv);
}

static void test_header_edges_and_transport(void)
{
    uint8_t raw[256];
    /* Минимум */
    mc_proto_hdr_t h0;
    CHECK(mc_proto_parse_header(NULL, 10, &h0) == MC_PROTO_ERR_ARG);
    uint8_t tiny[2] = {0x14, 0};
    CHECK(mc_proto_parse_header(tiny, 2, &h0) == MC_PROTO_ERR_LEN);

    /* Версия пакета > 1 */
    raw[0] = (uint8_t)((MC_TYPE_ACK << MC_PH_TYPE_SHIFT) | MC_ROUTE_FLOOD | 0x80);
    raw[1] = 0x00;
    raw[2] = 0x11; raw[3] = 0x22; raw[4] = 0x33; raw[5] = 0x44;
    mc_proto_hdr_t h;
    CHECK(mc_proto_parse_header(raw, 6, &h) == MC_PROTO_ERR_HEADER);

    /* Невалидный код размера пути 0b11 (0xC0) */
    raw[0] = (uint8_t)((MC_TYPE_ACK << MC_PH_TYPE_SHIFT) | MC_ROUTE_FLOOD);
    raw[1] = 0xC0; /* hash size code 3 -> 0b11 запрещён */
    CHECK(mc_proto_parse_header(raw, 6, &h) == MC_PROTO_ERR_PATH);

    /* Многобайтный путь hash_size=2, 2 hop = 4 байта пути */
    uint8_t path_enc = mc_path_encode(2, 2);
    raw[0] = (uint8_t)((MC_TYPE_GRP_TXT << MC_PH_TYPE_SHIFT) | MC_ROUTE_DIRECT);
    raw[1] = path_enc;
    raw[2] = 0xAA; raw[3] = 0xBB; raw[4] = 0xCC; raw[5] = 0xDD;
    for (int i = 0; i < 10; i++) raw[6 + i] = (uint8_t)(i + 1);
    CHECK(mc_proto_parse_header(raw, 16, &h) == MC_PROTO_OK);
    CHECK(h.path_hash_size == 2 && h.path_bytes_len == 4 && h.payload_off == 6 && h.payload_len == 10);
    CHECK(h.path[0] == 0xAA && h.path[3] == 0xDD && h.payload[0] == 1);

    /* Урезанный путь выходит за файл */
    CHECK(mc_proto_parse_header(raw, 5, &h) == MC_PROTO_ERR_LEN);

    /* Payload больше 184 отвергается */
    uint8_t big[220];
    memset(big, 0x11, sizeof(big));
    big[0] = (uint8_t)((MC_TYPE_GRP_TXT << MC_PH_TYPE_SHIFT) | MC_ROUTE_FLOOD);
    big[1] = mc_path_encode(1, 0);
    CHECK(mc_proto_parse_header(big, (uint16_t)(2 + 200), &h) == MC_PROTO_ERR_PAYLOAD_BIG);

    /* Проверка transport code: 0 и 0xFFFF не выдаются */
    const mc_crypto_ops_t *ops = mc_host_crypto_ops();
    for (uint8_t i = 0; i < 32; i++) {
        uint8_t p[4] = {i, 1, 2, 3};
        uint16_t c = mc_proto_transport_code(ops, GV_SCOPE_A, MC_TYPE_GRP_TXT, p, 4);
        CHECK(c != 0 && c != 0xFFFF);
    }
    g_suites++;
    printf("PASS test_header_edges_and_transport\n");
}

static void test_advert_bounds_and_scope(void)
{
    mc_proto_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    uint8_t pl[140];
    hdr.payload = pl;
    /* Валидный с lat(8) + feat(2) + имя */
    memset(pl, 0, sizeof(pl));
    hdr.payload_len = 100 + 1 + 8 + 2 + 5;
    pl[100] = 0x91 | 0x80 | 0x20; /* flags: type 1 + lat + feat? 0x20 бит */
    pl[100] = 0xB1; /* 0x80 name + 0x20 (2B) + 0x10 (8B) + type 1 */
    memcpy(&pl[111], "NodeX", 5);
    mc_proto_advert_t ad;
    CHECK(mc_proto_parse_advert(&hdr, &ad) == MC_PROTO_OK);
    CHECK(strcmp(ad.name, "NodeX") == 0 && ad.name_len == 5);

    /* Обрезанное поле lat (8 Б) -> ERR_LEN без выхода за массив */
    hdr.payload_len = 100 + 1 + 4;
    pl[100] = 0x91;
    CHECK(mc_proto_parse_advert(&hdr, &ad) == MC_PROTO_ERR_LEN);

    /* Все флаги установлены, payload короткий */
    hdr.payload_len = 100 + 2;
    pl[100] = 0xFF;
    CHECK(mc_proto_parse_advert(&hdr, &ad) == MC_PROTO_ERR_LEN);

    /* Только flags=0x81 без символов имени — пустое имя валидно */
    hdr.payload_len = 101;
    pl[100] = 0x81;
    CHECK(mc_proto_parse_advert(&hdr, &ad) == MC_PROTO_OK && ad.name_len == 0);

    /* Scope ключи и выбор scope канала */
    const mc_crypto_ops_t *ops = mc_host_crypto_ops();
    uint8_t k1[16], k2[16];
    CHECK(mc_proto_scope_key_from_name(ops, "rdu", k1) == 1);
    CHECK(mc_proto_scope_key_from_name(ops, "#rdu", k2) == 1);
    CHECK(memcmp(k1, k2, 16) == 0);
    CHECK(mc_proto_scope_key_from_name(ops, "  #rdu \r\n", k2) == 1 && memcmp(k1, k2, 16) == 0);
    uint8_t expk[32];
    /* Сверка с SHA256("#rdu") напрямую через ops */
    ops->sha256((const uint8_t *)"#rdu", 4, expk);
    CHECK(memcmp(k1, expk, 16) == 0);

    uint8_t z16[16] = {0};
    CHECK(mc_proto_scope_key_from_name(ops, "*", k2) == 0 && memcmp(k2, z16, 16) == 0);
    CHECK(mc_proto_scope_key_from_name(ops, "", k2) == 0);
    CHECK(mc_proto_scope_key_from_name(ops, "bad name!", k2) == -1);

    uint8_t outk[16];
    CHECK(mc_proto_resolve_channel_scope(ops, "*", GV_SCOPE_A, outk) == false);
    CHECK(mc_proto_resolve_channel_scope(ops, "#rdu", NULL, outk) == true && memcmp(outk, k1, 16) == 0);
    CHECK(mc_proto_resolve_channel_scope(ops, "", GV_SCOPE_A, outk) == true && memcmp(outk, GV_SCOPE_A, 16) == 0);
    CHECK(mc_proto_resolve_channel_scope(ops, "", z16, outk) == false);

    g_suites++;
    printf("PASS test_advert_bounds_and_scope\n");
}

static void test_ack_and_multi_ack(void)
{
    const mc_crypto_ops_t *ops = mc_host_crypto_ops();
    uint8_t hash4[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    uint8_t pkt[64], *pay;
    uint16_t len = 0;

    /* Прямой ACK unscoped: header + path_len(0) + 4 байта хеша = 6 байт */
    CHECK(mc_proto_build_ack(ops, pkt, sizeof(pkt), &len, hash4, MC_ROUTE_FLOOD, NULL, 1) == MC_PROTO_OK);
    CHECK(len == 6 && pkt[0] == ((MC_TYPE_ACK << MC_PH_TYPE_SHIFT) | MC_ROUTE_FLOOD) && pkt[1] == 0x00);
    mc_proto_hdr_t hdr;
    CHECK(mc_proto_parse_header(pkt, len, &hdr) == MC_PROTO_OK);
    uint8_t out_h[MC_PROTO_MAX_ACKS_PER_PKT][4];
    CHECK(mc_proto_extract_ack_hashes(hdr.payload, hdr.payload_len, hdr.ptype, out_h, MC_PROTO_MAX_ACKS_PER_PKT) == 1);
    CHECK(memcmp(out_h[0], hash4, 4) == 0);

    /* Scoped FLOOD ACK -> автоматический TRANSPORT_FLOOD и валидный transport code */
    CHECK(mc_proto_build_ack(ops, pkt, sizeof(pkt), &len, hash4, MC_ROUTE_FLOOD, GV_SCOPE_A, 1) == MC_PROTO_OK);
    CHECK(mc_proto_parse_header(pkt, len, &hdr) == MC_PROTO_OK);
    CHECK(hdr.route == MC_ROUTE_TRANSPORT_FLOOD && hdr.has_tc && hdr.tc2 == 0);
    uint16_t etc = mc_proto_transport_code(ops, GV_SCOPE_A, MC_TYPE_ACK, hdr.payload, hdr.payload_len);
    CHECK(hdr.tc1 == etc);

    /* MULTIPART-ACK по формату референса: payload[0] = (remaining<<4)|ACK_TYPE */
    CHECK(mc_proto_build_multi_ack(pkt, sizeof(pkt), &len, hash4, 2, MC_ROUTE_DIRECT, NULL, ops, 1) == MC_PROTO_OK);
    CHECK(mc_proto_parse_header(pkt, len, &hdr) == MC_PROTO_OK);
    CHECK(hdr.ptype == MC_TYPE_MULTIPART && hdr.payload[0] == ((2u << 4) | MC_TYPE_ACK) && hdr.payload_len == 5);
    CHECK(mc_proto_extract_ack_hashes(hdr.payload, hdr.payload_len, hdr.ptype, out_h, MC_PROTO_MAX_ACKS_PER_PKT) == 1);
    CHECK(memcmp(out_h[0], hash4, 4) == 0);

    /* Чужой MULTIPART (не ACK) не извлекается */
    pkt[hdr.payload_off] = (uint8_t)((1u << 4) | MC_TYPE_TXT_MSG);
    CHECK(mc_proto_extract_ack_hashes(hdr.payload, hdr.payload_len, hdr.ptype, out_h, MC_PROTO_MAX_ACKS_PER_PKT) == 0);

    (void)pay;
    g_suites++;
    printf("PASS test_ack_and_multi_ack\n");
}

static void test_airtime_and_timeouts(void)
{
    CHECK(mc_proto_flood_timeout_ms(100) == 500u + 1600u);
    CHECK(mc_proto_direct_timeout_ms(50, 0) == 500u + 550u);
    CHECK(mc_proto_direct_timeout_ms(50, 3) == 500u + 4u * 550u);
    CHECK(mc_proto_timeout_for_route(MC_ROUTE_TRANSPORT_FLOOD, 20, 5) == mc_proto_flood_timeout_ms(20));
    CHECK(mc_proto_timeout_for_route(MC_ROUTE_DIRECT, 20, 2) == mc_proto_direct_timeout_ms(20, 2));

    uint32_t a50_sf7 = mc_proto_est_airtime_ms(7, 6, 1, 16, 50);
    uint32_t a100_sf7 = mc_proto_est_airtime_ms(7, 6, 1, 16, 100);
    uint32_t a50_sf11 = mc_proto_est_airtime_ms(11, 7, 2, 16, 50);
    CHECK(a50_sf7 > 0 && a100_sf7 > a50_sf7 && a50_sf11 > a50_sf7 * 5u);
    printf("airtime: 50B sf7/62.5k=%u ms, 50B sf11/125k=%u ms\n", a50_sf7, a50_sf11);
    g_suites++;
    printf("PASS test_airtime_and_timeouts\n");
}


static int dm_multi_cand_cb(void *ud, const uint8_t *src_hash, uint8_t hash_size, uint32_t cand_idx,
                            uint8_t out_secret32[32], uint8_t out_pub32[32])
{
    (void)src_hash; (void)hash_size; (void)ud;
    if (cand_idx >= 2) return 0;
    if (cand_idx == 0) {
        memset(out_secret32, 0x77, 32); /* неверный секрет первым */
        memset(out_pub32, 0x11, 32);
    } else {
        memcpy(out_secret32, GV_DM_SHARED, 32);
        memcpy(out_pub32, GV_PUB, 32);
    }
    return 1;
}

static int grp_two_same_hash_cb(void *ud, uint8_t chan_hash, uint32_t cand_idx,
                                uint8_t out_psk32[32], uint8_t *out_slot)
{
    (void)ud;
    if (cand_idx >= 2 || chan_hash != 0x42) return 0;
    memset(out_psk32, 0, 32);
    if (cand_idx == 0) {
        for (int i = 0; i < 16; i++) out_psk32[i] = 0x55; /* другой канал с тем же hash */
        *out_slot = 1;
    } else {
        memcpy(out_psk32, GV_PSK16, 16);
        *out_slot = 6;
    }
    return 1;
}

static void test_reference_extra_cases(void)
{
    const mc_crypto_ops_t *ops = mc_host_crypto_ops();

    /* 1) Fallback hash_size: path_len с кодированием hash_size=3, но payload хеши по 1 байту -> находит на hs=1 */
    uint8_t mod_pkt[128];
    memcpy(mod_pkt, GV_PKT_2, GV_VECS[2].len);
    uint16_t mlen = GV_VECS[2].len;
    mod_pkt[1] = mc_path_encode(3, 0); /* path hash size = 3 */
    mc_proto_hdr_t h;
    CHECK(mc_proto_parse_header(mod_pkt, mlen, &h) == MC_PROTO_OK && h.path_hash_size == 3);
    g_dm_secret_for_cb = GV_DM_SHARED;
    memcpy(g_dm_pub_for_cb, GV_PUB, 32);
    mc_proto_dm_msg_t dm;
    CHECK(mc_proto_decrypt_txt(ops, &h, dm_multi_cand_cb, NULL, &dm) == MC_PROTO_OK);
    CHECK(strcmp(dm.text, GV_VECS[2].text) == 0 && memcmp(dm.sender_pub_key, GV_PUB, 32) == 0);

    /* 2) Два канала с одним channel_hash: первый PSK не проходит MAC, второй расшифровывается */
    for (int i = 0; i < GV_NUM_VECS; i++) {
        if (GV_VECS[i].kind == 1 && strcmp(GV_VECS[i].name, "grp_unscoped_h1") == 0) {
            CHECK(mc_proto_parse_header(GV_VECS[i].pkt, GV_VECS[i].len, &h) == MC_PROTO_OK);
            mc_proto_grp_msg_t gm;
            CHECK(mc_proto_decrypt_grp(ops, &h, grp_two_same_hash_cb, NULL, &gm) == MC_PROTO_OK);
            CHECK(gm.channel_slot == 6 && strcmp(gm.text, "MeshOK: Privet, mesh!") == 0);
        }
    }

    /* 3) Независимо собранный через OpenSSL пакет по формуле reference createDatagram:
     *    plain [ts_le, attempt] + text, cipher AES-ECB zero-pad key=secret[0..16], MAC=HMAC(secret32, cipher)[0..2],
     *    payload = dest_hash(1) + src_hash(1) + MAC + cipher. */
    const uint8_t ts_arr[4] = {0x44, 0x33, 0x22, 0x11};
    const char *msg = "Reference direct OpenSSL";
    size_t tl = strlen(msg);
    uint8_t plain[64];
    memcpy(plain, ts_arr, 4); plain[4] = 0; memcpy(plain + 5, msg, tl);
    uint32_t pl_len = 5u + (uint32_t)tl;
    /* Используем свой OpenSSL вызов напрямую (не через mc_protocol) */
    (void)0;
    uint8_t cipher[128], key16[16];
    memcpy(key16, GV_DM_SHARED, 16);
    uint32_t clen = ((pl_len + 15u) / 16u) * 16u;
    {
        EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
        int ol = 0, fl = 0;
        CHECK(EVP_EncryptInit_ex(ctx, EVP_aes_128_ecb(), NULL, key16, NULL) == 1);
        EVP_CIPHER_CTX_set_padding(ctx, 0);
        uint8_t inpad[128] = {0};
        memcpy(inpad, plain, pl_len);
        EVP_EncryptUpdate(ctx, cipher, &ol, inpad, (int)clen);
        EVP_EncryptFinal_ex(ctx, cipher + ol, &fl);
        EVP_CIPHER_CTX_free(ctx);
    }
    uint8_t ref_raw[256];
    ref_raw[0] = (uint8_t)((MC_TYPE_TXT_MSG << MC_PH_TYPE_SHIFT) | MC_ROUTE_FLOOD);
    ref_raw[1] = mc_path_encode(1, 0);
    ref_raw[2] = GV_PUB[0];          /* dest_hash = наш pub[0] (пакет адресован нам) */
    ref_raw[3] = GV_PEER_PUB[0];     /* src_hash = отправитель */
    uint8_t hmac[32];
    ops->hmac_sha256(GV_DM_SHARED, 32, cipher, clen, hmac);
    memcpy(ref_raw + 4, hmac, 2);
    memcpy(ref_raw + 6, cipher, clen);
    uint16_t raw_len = (uint16_t)(6 + clen);

    CHECK(mc_proto_parse_header(ref_raw, raw_len, &h) == MC_PROTO_OK);
    g_dm_secret_for_cb = GV_DM_SHARED;
    memcpy(g_dm_pub_for_cb, GV_PEER_PUB, 32); /* отправитель пакета — peer */
    CHECK(mc_proto_decrypt_txt(ops, &h, dm_key_cb, NULL, &dm) == MC_PROTO_OK);
    CHECK(dm.timestamp == 0x11223344u && strcmp(dm.text, msg) == 0 && memcmp(dm.sender_pub_key, GV_PEER_PUB, 32) == 0);

    /* Порча MAC одним байтом -> MAC не проходит (никакого битого текста) */
    ref_raw[4] ^= 0xFF;
    CHECK(mc_proto_parse_header(ref_raw, raw_len, &h) == MC_PROTO_OK);
    CHECK(mc_proto_decrypt_txt(ops, &h, dm_key_cb, NULL, &dm) == MC_PROTO_ERR_MAC);

    g_suites++;
    printf("PASS test_reference_extra_cases\n");
}


static int test_path_key_cb(void *ud, const uint8_t *src_hash, uint8_t hash_size,
                            uint32_t cand_idx, uint8_t out_secret32[32], uint8_t out_pub32[32])
{
    (void)ud;
    if (cand_idx != 0 || hash_size < 1 || memcmp(src_hash, GV_PEER_PUB, hash_size) != 0) return 0;
    memcpy(out_secret32, GV_DM_SHARED, 32);
    memcpy(out_pub32, GV_PEER_PUB, 32);
    return 1;
}

static int build_path_return_test_pkt(uint8_t *out, uint16_t max_out, const uint8_t path_enc, const uint8_t *path_bytes,
                                      uint8_t extra_type)
{
    const mc_crypto_ops_t *ops = mc_host_crypto_ops();
    uint8_t inner[64];
    uint8_t ack4[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    int ii = 0;
    inner[ii++] = path_enc;
    int pb = (int)mc_path_get_byte_len(path_enc);
    if (pb > 0) { memcpy(inner + ii, path_bytes, (size_t)pb); ii += pb; }
    inner[ii++] = extra_type;
    memcpy(inner + ii, ack4, 4); ii += 4;
    inner[ii++] = 0;    /* extended attempt / pad */
    inner[ii++] = 0x55; /* random byte */
    int data_len = ii;
    while (data_len % 16) inner[data_len++] = 0; /* AES zero padding — data_len считаем до добавления? нет, в референсе encryptThenMAC паддит сам */

    /* В референсе encryptThenMAC принимает непаддинговый data_len и дополняет последний блок нулями */
    int plain_len = 1 + pb + 1 + 6;
    uint8_t cipher[64];
    int clen = (plain_len + 15) & ~15;
    uint8_t padded[64] = {0};
    memcpy(padded, inner, (size_t)plain_len);
    for (int off = 0; off < clen; off += 16) {
        ops->aes_enc_block(GV_DM_SHARED, padded + off, cipher + off);
    }
    uint8_t hmac[32];
    ops->hmac_sha256(GV_DM_SHARED, 32, cipher, (size_t)clen, hmac);

    int pi = 0;
    uint8_t pl[256];
    pl[pi++] = GV_PUB[0]; /* dest_hash (мы как получатель PATH_RETURN) */
    pl[pi++] = GV_PEER_PUB[0]; /* src_hash отправителя PATH_RETURN */
    pl[pi++] = hmac[0]; pl[pi++] = hmac[1];
    memcpy(pl + pi, cipher, (size_t)clen); pi += clen;

    out[0] = (uint8_t)((MC_TYPE_PATH << MC_PH_TYPE_SHIFT) | MC_ROUTE_FLOOD);
    out[1] = mc_path_encode(1, 0); /* outer path_len empty */
    memcpy(out + 2, pl, (size_t)pi);
    (void)max_out;
    return 2 + pi;
}

static void test_path_return_ack_decrypt(void)
{
    const mc_crypto_ops_t *ops = mc_host_crypto_ops();
    (void)ops;
    uint8_t pkt[128];

    /* 1. PATH_RETURN с ACK и пустым путём */
    int len = build_path_return_test_pkt(pkt, sizeof(pkt), mc_path_encode(1, 0), NULL, MC_TYPE_ACK);
    mc_proto_hdr_t hdr;
    CHECK(mc_proto_parse_header(pkt, (uint16_t)len, &hdr) == MC_PROTO_OK && hdr.ptype == MC_TYPE_PATH);
    uint8_t out_ack[4] = {0};
    CHECK(mc_proto_decrypt_path_ack(mc_host_crypto_ops(), &hdr, test_path_key_cb, NULL, out_ack) == MC_PROTO_OK);
    const uint8_t exp4[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    CHECK(memcmp(out_ack, exp4, 4) == 0);

    /* 2. PATH_RETURN с ACK и непустым обратным путём (2 хеша по 1 байту) */
    uint8_t pbytes[2] = {0x11, 0x22};
    len = build_path_return_test_pkt(pkt, sizeof(pkt), mc_path_encode(1, 2), pbytes, MC_TYPE_ACK);
    CHECK(mc_proto_parse_header(pkt, (uint16_t)len, &hdr) == MC_PROTO_OK);
    CHECK(mc_proto_decrypt_path_ack(mc_host_crypto_ops(), &hdr, test_path_key_cb, NULL, out_ack) == MC_PROTO_OK);
    CHECK(memcmp(out_ack, exp4, 4) == 0);

    /* 3. extra_type != ACK -> MC_PROTO_ERR_TYPE, а не ACK */
    len = build_path_return_test_pkt(pkt, sizeof(pkt), mc_path_encode(1, 0), NULL, MC_TYPE_RESPONSE);
    CHECK(mc_proto_parse_header(pkt, (uint16_t)len, &hdr) == MC_PROTO_OK);
    CHECK(mc_proto_decrypt_path_ack(mc_host_crypto_ops(), &hdr, test_path_key_cb, NULL, out_ack) == MC_PROTO_ERR_TYPE);

    /* 4. Повреждённый MAC -> ошибка MAC */
    pkt[len - 1] ^= 0x01;
    CHECK(mc_proto_decrypt_path_ack(mc_host_crypto_ops(), &hdr, test_path_key_cb, NULL, out_ack) == MC_PROTO_ERR_MAC);

    printf("PASS test_path_return_ack_decrypt\n");
}


int main(void)
{
    test_fixture_identity();
    test_golden_build_and_decrypt();
    test_header_edges_and_transport();
    test_advert_bounds_and_scope();
    test_ack_and_multi_ack();
    test_airtime_and_timeouts();
    test_path_return_ack_decrypt();
    test_reference_extra_cases();
    printf("ALL MC_PROTOCOL HOST TESTS PASSED (%d suites)\n", g_suites);
    return 0;
}
