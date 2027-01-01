/* Стендовый генератор валидных GRP_TXT пакетов для инъекции через FTDI в LP (store_packet).
 * Использует продакшен mc_proto_build_grp и тот же host crypto ops, что и host-тесты.
 * Канал s6gate: PSK16 = (0x3B + 5*i) & 0xFF — совпадает с s6_gate_psk16 в main/mc_s6_stage6_test.c.
 * Выходной файл: поток кадров [uint8_t len][len байт пакета].
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "mc_protocol.h"
#include "mc_host_crypto.h"

static void gate_psk16(uint8_t out[16])
{
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)(0x3B + i * 5);
}

int main(int argc, char **argv)
{
    if (argc < 7) {
        fprintf(stderr, "usage: gen_s6_packets <count> <seq_start> <prefix> <body_target_len> <out_bin> <ts_base>\n");
        return 2;
    }
    long count = atol(argv[1]);
    unsigned long seq_start = strtoul(argv[2], NULL, 10);
    const char *prefix = argv[3];
    int body_len = atoi(argv[4]);
    const char *out_path = argv[5];
    unsigned long ts_base = strtoul(argv[6], NULL, 10);

    FILE *f = fopen(out_path, "wb");
    if (!f) { perror("fopen"); return 3; }

    const mc_crypto_ops_t *ops = mc_host_crypto_ops();
    uint8_t psk16[16];
    gate_psk16(psk16);
    uint8_t psk32[32];
    memset(psk32, 0, sizeof(psk32));
    memcpy(psk32, psk16, 16);
    uint8_t sha[32];
    ops->sha256(psk16, 16, sha);
    uint8_t chan_hash = sha[0];
    uint8_t zero_scope[16] = {0};

    long written = 0;
    int min_plen = 10000, max_plen = 0;
    for (long i = 0; i < count; i++) {
        char text[256];
        unsigned long seq = seq_start + (unsigned long)i;
        int n = snprintf(text, sizeof(text), "%s%05lu ", prefix, seq);
        if (n < 0) { fclose(f); return 4; }
        while (n < body_len && n < (int)sizeof(text) - 1) {
            text[n] = (char)('a' + ((i + n) % 26)); n++;
        }
        text[n] = '\0';

        uint8_t pkt[256];
        uint16_t plen = 0;
        int rc = mc_proto_build_grp(ops, pkt, sizeof(pkt), &plen, chan_hash, psk32,
                                    "S6INJ", text, (uint32_t)(ts_base + (unsigned long)i),
                                    1, zero_scope, true);
        if (rc != MC_PROTO_OK || plen == 0 || plen > 200) {
            fprintf(stderr, "packet build failed i=%ld rc=%d plen=%u\n", i, rc, (unsigned)plen);
            fclose(f);
            return 5;
        }
        uint8_t lb = (uint8_t)plen;
        fwrite(&lb, 1, 1, f);
        fwrite(pkt, 1, plen, f);
        written++;
        if (plen < min_plen) min_plen = (int)plen;
        if ((int)plen > max_plen) max_plen = (int)plen;
    }
    fclose(f);
    printf("{\"count\":%ld,\"min_plen\":%d,\"max_plen\":%d,\"chan_hash\":%u}\n",
           written, min_plen, max_plen, (unsigned)chan_hash);
    return 0;
}
