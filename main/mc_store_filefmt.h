#pragma once

/*
 * Чистый модуль файловых операций MeshCore хранилища (этап 1 шаг 6, R5, R3):
 *   - проверяемый append сообщения одной записью с откатом частичного хвоста через ftruncate;
 *   - атомарное сохранение метаданных через <file>.tmp -> swap с <file>.bak и восстановлением;
 *   - карантин повреждённого файла в <file>.corrupt.<n> вместо remove() и восстановление из .tmp/.bak;
 *   - чтение contacts по шагу rec_size из заголовка (совместимость старых размеров записи).
 * Модуль не зависит от FreeRTOS/ESP-IDF и линкуется в host-тесты напрямую.
 */

#include <stdint.h>
#include <stddef.h>

#include "mc_vfs_ops.h"
#include "meshcore_storage.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MC_CONTACTS_MIN_REC_SIZE    ((uint32_t)offsetof(mc_contact_t, last_read_msg_index))
#define MC_CONTACTS_MAX_REC_SIZE    256u

/* Записывает заголовок + текст в конец файла. 0 = успех (fflush + close без ошибок), -1 = ошибка
 * (с попыткой отката файла к размеру до append). Счётчики/метаданные вызывающий меняет только при 0. */
int mc_file_append_msg(const mc_vfs_ops_t *vfs, const char *path,
                       const mc_stored_msg_hdr_t *hdr, const char *text, uint8_t text_len);

/* Подменяет main_path уже записанным main_path.tmp с сохранением предыдущей версии в main_path.bak. */
int mc_file_swap_tmp_to_main(const mc_vfs_ops_t *vfs, const char *main_path);

/* Пишет header (header_len байт, может быть NULL при 0) и items (count * item_size) в .tmp и подменяет main. */
int mc_file_atomic_write_records(const mc_vfs_ops_t *vfs, const char *main_path,
                                 const void *header, uint32_t header_len,
                                 const void *items, uint32_t item_size, uint32_t count);

/* Парсер конкретного файла: при успехе (0) заполняет *out_count и возвращает 0, при ошибке — отрицательный код. */
typedef int (*mc_file_parse_fn)(const mc_vfs_ops_t *vfs, const char *path,
                                void *out, int max_count, int *out_count, void *ctx);

/* Загружает main_path; при битом main переносит его в .corrupt.<n> (никогда не удаляет) и пробует .tmp/.bak.
 * Возврат:
 *    0  — загружен валидный main;
 *    1  — main отсутствовал или был карантинирован, данные восстановлены из .tmp или .bak;
 *   -1  — main отсутствует и резервных копий нет (чистое первое включение; *out_count = 0);
 *   -2  — были битые данные, но ни одна копия не прошла проверку (*out_quarantined > 0, *out_count = 0). */
int mc_file_load_with_recovery(const mc_vfs_ops_t *vfs, const char *main_path,
                               void *out, int max_count, int *out_count,
                               mc_file_parse_fn parse, void *ctx,
                               int *out_recovered, int *out_quarantined);

int mc_file_quarantine(const mc_vfs_ops_t *vfs, const char *main_path);

int mc_file_parse_contacts(const mc_vfs_ops_t *vfs, const char *path,
                           void *out, int max_count, int *out_count, void *ctx);
int mc_file_parse_channels(const mc_vfs_ops_t *vfs, const char *path,
                           void *out, int max_count, int *out_count, void *ctx);

/* Размеры текущих структур для формирования заголовка файла контактов. */
uint32_t mc_file_contacts_rec_size(void);

#ifdef __cplusplus
}
#endif
