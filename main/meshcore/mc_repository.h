#pragma once

/*
 * Этап 5: доменный фасад repository поверх снимков хранилища и ключей.
 * Единственный источник RAM-списков контактов/каналов остаётся meshcore_storage (под её короткими mutex);
 * repository не заводит второй расходящийся массив контактов в RAM, а предоставляет стабильный lookup по
 * chat_key/pub_key/slot, расчёт ключей DM/scope, честный лимит текста и сборку пакетов через mc_protocol.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "meshcore_client.h"
#include "meshcore_storage.h"
#include "mc_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

bool mc_repo_find_contact(const uint8_t pub32[32], mc_contact_t *out);
bool mc_repo_find_channel(uint8_t slot, mc_channel_t *out);

/* Максимальная длина пользовательского текста в байтах для реальной отправки (без учёта NUL):
 * DM: min(160, MC_STORE_MAX_MSG_TEXT-1); CH: min(mc_proto_grp_max_user_text(sender_name), MC_STORE_MAX_MSG_TEXT-1).
 * Возвращает <=0 при несуществующем чате/канале. */
int mc_repo_max_user_text_for_chat(const mc_chat_key_t *chat);

/* Проверяет UTF-8 и лимит без молчаливого усечения. */
bool mc_repo_validate_text_for_chat(const mc_chat_key_t *chat, const char *text, int *out_max_limit);

/* Общий секрет ECDH для DM через хранилище (приватный ключ не покидает storage). */
bool mc_repo_dm_shared_secret(const uint8_t peer_pub32[32], uint8_t out_secret32[32]);

/* Сборка пакетов через mc_protocol (scope/path_hash_size по текущим правилам проекта). */
int mc_repo_build_dm_pkt(const mc_chat_key_t *chat_key, const char *text, uint32_t ts, uint8_t attempt,
                         const uint8_t dm_shared32[32], uint8_t expected_ack4[4],
                         uint8_t *out, uint16_t max_out, uint16_t *out_len);
int mc_repo_build_grp_pkt(uint8_t channel_slot, const char *text, uint32_t ts,
                          uint8_t *out, uint16_t max_out, uint16_t *out_len, bool *out_scoped);
int mc_repo_build_advert_pkt(uint8_t *out, uint16_t max_out, uint16_t *out_len);

#ifdef __cplusplus
}
#endif
